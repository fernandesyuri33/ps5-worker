/* SPDX-License-Identifier: MIT
   Copyright (C) 2026 Yuri Fernandes */

/* mmap() and friends for a native title, on top of "direct memory".

   Why: a title gets about 12 GB of direct memory, but only a few hundred
   MiB of the ordinary kind that the console's own mmap() hands out. Direct
   memory has its own calls: a program takes a piece of physical memory and
   then maps it somewhere. This file turns that into the mmap(), munmap(),
   mprotect() and madvise() that V8 and mimalloc expect.

   How: at the first call it reserves one large range of addresses (the
   arena). Every anonymous mapping is a run of 16 KiB pages inside it,
   found first fit in a table. Physical memory is put behind the arena in
   2 MiB blocks, when the first page of a block is used, and stays there
   until some other block needs it. So most calls only change the table and
   never enter the kernel.

   What differs from a real mmap():
   - PROT_NONE and PROT_READ are remembered or ignored, never enforced: the
     pages stay readable and writable once they have memory. A stray access
     to an unused page of a used block is not caught.
   - PROT_EXEC is asked from the kernel, once per page, as read + write +
     execute, which this kernel grants on direct memory.
   - madvise() does nothing.
   A page is always handed out filled with zeros.

   Mappings of files, and calls about addresses outside the arena, go to the
   console's own functions. The linker sends the calls here with --wrap. */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

#include "title-mem.h"

void *__real_mmap(void *, size_t, int, int, int, off_t);
int __real_munmap(void *, size_t);
int __real_mprotect(void *, size_t, int);
int __real_madvise(void *, size_t, int);

int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int,
                                  int64_t *);
int sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
int sceKernelReserveVirtualRange(void **, size_t, int, size_t);
int sceKernelReleaseDirectMemory(int64_t, size_t);
int sceKernelMprotect(const void *, size_t, int);
size_t sceKernelGetDirectMemorySize(void);

#define PAGE ((size_t)16384)
#define BLOCK ((size_t)2 << 20)
#define PAGES_PER_BLOCK (BLOCK / PAGE)
#define MAX_ARENA ((size_t)32 << 30)
#define MAX_PAGES (MAX_ARENA / PAGE)
#define MAX_BLOCKS (MAX_ARENA / BLOCK)

enum { kFixed = 0x10, kReadWrite = 3, kReadWriteExec = 7, kCached = 12 };

/* One byte per page. */
enum {
  kUsed = 1,      /* belongs to a mapping */
  kCommitted = 2, /* the program may use it */
  kDirty = 4,     /* may hold something other than zeros */
  kExec = 8       /* the kernel has been asked for execution */
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char *base;
static size_t arena_pages;
static size_t lowest_free; /* no free page below this one */
static int ready;          /* 0 not tried, 1 in use, -1 refused */
static unsigned char page[MAX_PAGES];
static struct {
  int64_t physical; /* where its memory is, when backed */
  uint16_t used, committed;
  uint8_t backed;
} block[MAX_BLOCKS];
static struct title_mem_stats stats;

static void arena_init(void) {
  static const unsigned char gib[] = {32, 24, 16, 12, 8, 6, 4};

  ready = -1;
  for (unsigned i = 0; i < sizeof gib; i++) {
    void *at = NULL;
    size_t size = (size_t)gib[i] << 30;
    int rc = sceKernelReserveVirtualRange(&at, size, 0, BLOCK);
    if (rc != 0) {
      stats.reserve_error = rc;
      continue;
    }
    base = at;
    arena_pages = size / PAGE;
    stats.arena = size;
    ready = 1;
    return;
  }
}

static int inside(const void *addr) {
  return ready == 1 && (const unsigned char *)addr >= base &&
         (const unsigned char *)addr < base + arena_pages * PAGE;
}

/* Puts physical memory behind `count` blocks that have none. */
static int back(size_t first, size_t count) {
  int64_t physical = 0;
  void *at = base + first * BLOCK;
  int rc = sceKernelAllocateDirectMemory(
      0, (int64_t)sceKernelGetDirectMemorySize(), count * BLOCK, BLOCK, kCached,
      &physical);

  if (rc != 0) {
    stats.last_error = rc;
    return -1;
  }
  rc = sceKernelMapDirectMemory(&at, count * BLOCK, kReadWrite, kFixed,
                                physical, BLOCK);
  if (rc != 0 || at != base + first * BLOCK) {
    stats.last_error = rc;
    sceKernelReleaseDirectMemory(physical, count * BLOCK);
    return -1;
  }
  for (size_t b = first; b < first + count; b++) {
    block[b].backed = 1;
    block[b].physical = physical + (int64_t)((b - first) * BLOCK);
    for (size_t p = b * PAGES_PER_BLOCK; p < (b + 1) * PAGES_PER_BLOCK; p++) {
      page[p] = (unsigned char)((page[p] & ~kExec) | kDirty);
    }
  }
  stats.backed += count * BLOCK;
  if (stats.backed > stats.peak_backed) stats.peak_backed = stats.backed;
  return 0;
}

/* Gives back the memory of blocks nobody uses, other than the blocks from
   `keep_first` to `keep_last`, which are about to be used. Returns how many. */
static size_t reclaim(size_t keep_first, size_t keep_last) {
  size_t freed = 0;

  for (size_t b = 0; b < arena_pages / PAGES_PER_BLOCK; b++) {
    if (!block[b].backed || block[b].committed != 0) continue;
    if (b >= keep_first && b <= keep_last) continue;
    void *at = base + b * BLOCK;
    int rc = sceKernelReserveVirtualRange(&at, BLOCK, kFixed, BLOCK);
    if (rc != 0) {
      stats.last_error = rc;
      continue;
    }
    sceKernelReleaseDirectMemory(block[b].physical, BLOCK);
    block[b].backed = 0;
    stats.backed -= BLOCK;
    freed++;
  }
  stats.reclaimed += freed;
  return freed;
}

static int back_range(size_t first, size_t last) {
  for (size_t b = first; b <= last;) {
    size_t n = 0;

    if (block[b].backed) {
      b++;
      continue;
    }
    while (b + n <= last && !block[b + n].backed) n++;
    /* In one piece if the console has one, else in halves. */
    for (size_t part = n;;) {
      if (back(b, part) == 0) {
        b += part;
        break;
      }
      if (part > 1) {
        part /= 2;
        continue;
      }
      if (reclaim(first, last) == 0) return -1;
    }
  }
  return 0;
}

static void zero(size_t from, size_t to) {
  if (from < to) memset(base + from * PAGE, 0, (to - from) * PAGE);
}

/* Makes pages usable, filled with zeros where they were not in use. */
static int commit(size_t from, size_t to) {
  size_t run = from; /* start of the pages waiting to be cleared */

  if (from == to) return 0;
  if (back_range(from / PAGES_PER_BLOCK, (to - 1) / PAGES_PER_BLOCK) != 0) {
    return -1;
  }
  for (size_t p = from; p < to; p++) {
    if (page[p] & kCommitted) {
      zero(run, p);
      run = p + 1;
      continue;
    }
    if (!(page[p] & kDirty)) {
      zero(run, p);
      run = p + 1;
    }
    page[p] |= kCommitted | kDirty;
    block[p / PAGES_PER_BLOCK].committed++;
    stats.committed += PAGE;
  }
  zero(run, to);
  if (stats.committed > stats.peak_committed) {
    stats.peak_committed = stats.committed;
  }
  return 0;
}

static void decommit(size_t from, size_t to) {
  for (size_t p = from; p < to; p++) {
    if (!(page[p] & kCommitted)) continue;
    page[p] &= (unsigned char)~kCommitted;
    block[p / PAGES_PER_BLOCK].committed--;
    stats.committed -= PAGE;
  }
}

static int allow_exec(size_t from, size_t to) {
  for (size_t p = from; p < to;) {
    size_t q = p;

    while (q < to && !(page[q] & kExec)) q++;
    if (q == p) {
      p++;
      continue;
    }
    int rc = sceKernelMprotect(base + p * PAGE, (q - p) * PAGE, kReadWriteExec);
    if (rc != 0) {
      stats.last_error = rc;
      return -1;
    }
    stats.exec_calls++;
    for (; p < q; p++) page[p] |= kExec;
  }
  return 0;
}

static void release(size_t from, size_t to) {
  decommit(from, to);
  for (size_t p = from; p < to; p++) {
    if (!(page[p] & kUsed)) continue;
    page[p] &= (unsigned char)~kUsed;
    block[p / PAGES_PER_BLOCK].used--;
  }
  if (from < lowest_free) lowest_free = from;
}

/* First fit. `align` is in pages. Returns the first page or -1. */
static long find(size_t count, size_t align) {
  size_t p = lowest_free;
  int first = 1;

  while (p + count <= arena_pages) {
    if (block[p / PAGES_PER_BLOCK].used == PAGES_PER_BLOCK) {
      p = (p / PAGES_PER_BLOCK + 1) * PAGES_PER_BLOCK;
      continue;
    }
    if (page[p] & kUsed) {
      p++;
      continue;
    }
    if (first) {
      lowest_free = p;
      first = 0;
    }
    p = (p + align - 1) / align * align;
    if (p + count > arena_pages) break;
    size_t q = p;
    while (q < p + count) {
      if (q % PAGES_PER_BLOCK == 0 && block[q / PAGES_PER_BLOCK].used == 0) {
        q += PAGES_PER_BLOCK;
        continue;
      }
      if (page[q] & kUsed) break;
      q++;
    }
    if (q >= p + count) return (long)p;
    p = q + 1;
  }
  return -1;
}

static void take(size_t from, size_t to) {
  for (size_t p = from; p < to; p++) {
    page[p] |= kUsed;
    block[p / PAGES_PER_BLOCK].used++;
  }
}

void *title_mem_allocate(size_t size, size_t align, int prot) {
  size_t count = (size + PAGE - 1) / PAGE;
  void *result = NULL;

  if (count == 0 || size > MAX_ARENA) return NULL;
  align = align < PAGE ? 1 : align / PAGE;
  pthread_mutex_lock(&lock);
  if (ready == 0) arena_init();
  stats.map_calls++;
  long at = ready == 1 ? find(count, align) : -1;
  if (at >= 0) {
    size_t from = (size_t)at, to = from + count;

    take(from, to);
    if (prot != PROT_NONE &&
        (commit(from, to) != 0 ||
         ((prot & PROT_EXEC) && allow_exec(from, to) != 0))) {
      release(from, to);
    } else {
      result = base + from * PAGE;
    }
  }
  if (result == NULL) stats.refused++;
  pthread_mutex_unlock(&lock);
  return result;
}

/* The pages an address range touches; 0 when it leaves the arena. */
static int range(const void *addr, size_t size, size_t *from, size_t *to) {
  size_t offset = (size_t)((const unsigned char *)addr - base);

  *from = offset / PAGE;
  *to = (offset + size + PAGE - 1) / PAGE;
  return *to <= arena_pages;
}

void *__wrap_mmap(void *addr, size_t size, int prot, int flags, int fd,
                  off_t offset) {
  size_t from, to;

  if (!(flags & MAP_ANON) && fd != -1) {
    return __real_mmap(addr, size, prot, flags, fd, offset);
  }
  if (!(flags & MAP_FIXED)) {
    void *result = title_mem_allocate(size, PAGE, prot);

    if (result != NULL) return result;
    errno = ENOMEM;
    return MAP_FAILED;
  }
  if (!inside(addr)) return __real_mmap(addr, size, prot, flags, fd, offset);

  /* New, empty pages in place of whatever was there. */
  int failed = 1;
  pthread_mutex_lock(&lock);
  if (range(addr, size, &from, &to)) {
    release(from, to);
    take(from, to);
    failed = prot != PROT_NONE &&
             (commit(from, to) != 0 ||
              ((prot & PROT_EXEC) && allow_exec(from, to) != 0));
  }
  pthread_mutex_unlock(&lock);
  if (!failed) return addr;
  errno = ENOMEM;
  return MAP_FAILED;
}

int __wrap_munmap(void *addr, size_t size) {
  size_t from, to;
  int ok;

  if (!inside(addr)) return __real_munmap(addr, size);
  pthread_mutex_lock(&lock);
  stats.unmap_calls++;
  ok = range(addr, size, &from, &to);
  if (ok) release(from, to);
  pthread_mutex_unlock(&lock);
  if (ok) return 0;
  errno = EINVAL;
  return -1;
}

int __wrap_mprotect(void *addr, size_t size, int prot) {
  size_t from, to;
  int failed = 1;

  if (!inside(addr)) return __real_mprotect(addr, size, prot);
  if (prot == PROT_NONE) return 0;
  pthread_mutex_lock(&lock);
  stats.protect_calls++;
  if (range(addr, size, &from, &to)) {
    failed = commit(from, to) != 0 ||
             ((prot & PROT_EXEC) && allow_exec(from, to) != 0);
  }
  pthread_mutex_unlock(&lock);
  if (!failed) return 0;
  errno = ENOMEM;
  return -1;
}

int __wrap_madvise(void *addr, size_t size, int advice) {
  return inside(addr) ? 0 : __real_madvise(addr, size, advice);
}

void title_mem_get_stats(struct title_mem_stats *out) {
  pthread_mutex_lock(&lock);
  *out = stats;
  pthread_mutex_unlock(&lock);
}
