/* SPDX-License-Identifier: MIT
   Copyright (C) 2026 Yuri Fernandes */

/* Runs title-mem.c on the PC over a pretend console: random maps, commits
   and frees by several threads, each page checked for zeros and for its
   own contents. */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include "../src/title-mem.h"
#define PAGE 16384ul
#define BLOCK (2ul << 20)
#ifndef PHYS_BLOCKS
#define PHYS_BLOCKS 512ul /* 1 GiB */
#endif
void *__wrap_mmap(void *, size_t, int, int, int, off_t);
int __wrap_munmap(void *, size_t);
int __wrap_mprotect(void *, size_t, int);
void *__real_mmap(void *a, size_t n, int p, int f, int d, off_t o) { return mmap(a, n, p, f, d, o); }
int __real_munmap(void *a, size_t n) { return munmap(a, n); }
int __real_mprotect(void *a, size_t n, int p) { return mprotect(a, n, p); }
int __real_madvise(void *a, size_t n, int p) { return madvise(a, n, p); }
static unsigned char phys_used[PHYS_BLOCKS];
static int phys_fd;
int memfd_create(const char *, unsigned);
int ftruncate(int, off_t);
size_t sceKernelGetDirectMemorySize(void) { return PHYS_BLOCKS * BLOCK; }
int sceKernelAllocateDirectMemory(int64_t s, int64_t e, size_t n, size_t a, int t, int64_t *out) {
  (void)s; (void)e; (void)a; (void)t; n /= BLOCK;
  for (size_t i = 0, run = 0; i < PHYS_BLOCKS; i++) {
    run = phys_used[i] ? 0 : run + 1;
    if (run == n) { memset(phys_used + i + 1 - n, 1, n); *out = (int64_t)((i + 1 - n) * BLOCK); return 0; }
  }
  return (int)0x8002000c;
}
int sceKernelReleaseDirectMemory(int64_t p, size_t n) { assert(phys_used[(size_t)p / BLOCK]); memset(phys_used + (size_t)p / BLOCK, 0, n / BLOCK); return 0; }
int sceKernelMapDirectMemory(void **at, size_t n, int prot, int flags, int64_t p, size_t a) {
  (void)a; assert(flags == 0x10);
  return mmap(*at, n, prot, MAP_SHARED | MAP_FIXED, phys_fd, p) == *at ? 0 : -1;
}
int sceKernelReserveVirtualRange(void **at, size_t n, int flags, size_t a) {
  if (flags) return mmap(*at, n, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE | MAP_FIXED, -1, 0) == *at ? 0 : -1;
  if (n > (8ul << 30)) return (int)0x8002000c;
  char *p = mmap(0, n + a, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  *at = (void *)(((uintptr_t)p + a - 1) / a * a);
  return 0;
}
int sceKernelMprotect(const void *a, size_t n, int p) { return mprotect((void *)a, n, p); }

#define SLOTS 60
struct slot { char *at; size_t pages; unsigned char *on; unsigned tag; };
static int refused_total;
static void check_zero(char *p) { for (size_t i = 0; i < PAGE; i += 8) assert(*(uint64_t *)(p + i) == 0); }
static void fill(char *p, uint64_t v) { for (size_t i = 0; i < PAGE; i += 8) *(uint64_t *)(p + i) = v; }
static void check(char *p, uint64_t v) { for (size_t i = 0; i < PAGE; i += 512) assert(*(uint64_t *)(p + i) == v); }
static void *work(void *arg) {
  unsigned seed = (unsigned)(uintptr_t)arg, tag = seed << 20;
  struct slot s[SLOTS]; memset(s, 0, sizeof s);
  for (int step = 0; step < 30000; step++) {
    struct slot *x = &s[rand_r(&seed) % SLOTS];
    int what = rand_r(&seed) % 10;
    if (!x->at) {
      size_t pages = rand_r(&seed) % 40 ? 1 + rand_r(&seed) % 48 : 1 + rand_r(&seed) % 2000;
      int commit = rand_r(&seed) % 3;
      int prot = commit ? (commit == 2 ? 7 : 3) : 0;
      char *p = __wrap_mmap((void *)0x1234000, pages * PAGE, prot, MAP_ANON | MAP_PRIVATE, -1, 0);
      if (p == MAP_FAILED) { assert(errno == ENOMEM); __sync_fetch_and_add(&refused_total, 1); continue; }
      x->at = p; x->pages = pages; x->tag = ++tag; x->on = calloc(pages, 1);
      if (prot) for (size_t i = 0; i < pages; i++) { check_zero(p + i * PAGE); fill(p + i * PAGE, x->tag + i); x->on[i] = 1; }
    } else {
      size_t a = rand_r(&seed) % x->pages, n = 1 + rand_r(&seed) % (x->pages - a);
      for (size_t i = 0; i < x->pages; i++) if (x->on[i]) check(x->at + i * PAGE, x->tag + i);
      if (what < 3) { assert(!__wrap_munmap(x->at, x->pages * PAGE)); free(x->on); memset(x, 0, sizeof *x); }
      else if (what < 5) { /* trim both ends, as V8 does */
        size_t end = a + n;
        if (a) assert(!__wrap_munmap(x->at, a * PAGE));
        if (end < x->pages) assert(!__wrap_munmap(x->at + end * PAGE, (x->pages - end) * PAGE));
        memmove(x->on, x->on + a, n); x->at += a * PAGE; x->pages = n; x->tag += a;
      } else if (what < 7) {
        assert(__wrap_mmap(x->at + a * PAGE, n * PAGE, 0, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == x->at + a * PAGE);
        memset(x->on + a, 0, n);
      } else {
        if (__wrap_mprotect(x->at + a * PAGE, n * PAGE, what == 9 ? 7 : 3)) { __sync_fetch_and_add(&refused_total, 1); continue; }
        for (size_t i = a; i < a + n; i++) if (!x->on[i]) { check_zero(x->at + i * PAGE); fill(x->at + i * PAGE, x->tag + i); x->on[i] = 1; }
      }
    }
  }
  for (int i = 0; i < SLOTS; i++) if (s[i].at) assert(!__wrap_munmap(s[i].at, s[i].pages * PAGE));
  return 0;
}
int main(void) {
  phys_fd = memfd_create("phys", 0); assert(!ftruncate(phys_fd, (off_t)(PHYS_BLOCKS * BLOCK)));
  pthread_t t[4];
  for (uintptr_t i = 0; i < 4; i++) pthread_create(&t[i], 0, work, (void *)(i + 1));
  for (int i = 0; i < 4; i++) pthread_join(t[i], 0);
  struct title_mem_stats m; title_mem_get_stats(&m);
  printf("maps %lu unmaps %lu protects %lu exec %lu refused %lu (seen %d) reclaimed %lu, committed now %zu, peak %zu MiB, backed peak %zu MiB\n", m.map_calls, m.unmap_calls, m.protect_calls, m.exec_calls, m.refused, refused_total, m.reclaimed, m.committed, m.peak_committed >> 20, m.peak_backed >> 20);
  assert(m.committed == 0);
  char *all = __wrap_mmap(0, (PHYS_BLOCKS - 8) * BLOCK, 3, MAP_ANON | MAP_PRIVATE, -1, 0); assert(all != MAP_FAILED);
  assert(!((uintptr_t)title_mem_allocate(256 << 10, 256 << 10, 3) & ((256 << 10) - 1)));
  puts("ok");
}
