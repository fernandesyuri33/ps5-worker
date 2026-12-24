/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 24: the three things V8's page allocator does that probe 20 did
   not: ask for memory at a suggested address (a hint, without MAP_FIXED),
   hand back the start and the end of a mapping while keeping the middle,
   and change protection on a mapping trimmed that way. V8 13.6 stopped on
   the console with "MemoryChunk allocation failed during deserialization",
   and this shows which call it was.

   About thirty system calls on the probe's own process, each made once,
   on at most 1 MiB. Build it with the port's ps5-cc so that a failure
   comes back as -1 with errno. */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define KIB ((size_t)1024)

static void try_hint(uintptr_t hint, int prot) {
  errno = 0;
  void *p = mmap((void *)hint, 512 * KIB, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) {
    printf("hint %#14lx prot %d  -> failed, errno %d (%s)\n",
           (unsigned long)hint, prot, errno, strerror(errno));
    return;
  }
  printf("hint %#14lx prot %d  -> %p%s\n", (unsigned long)hint, prot, p,
         (uintptr_t)p == hint ? " (as asked)" : "");
  errno = 0;
  int r = munmap(p, 512 * KIB);
  if (r) printf("  munmap -> %d errno %d\n", r, errno);
}

int main(void) {
  long ps = sysconf(_SC_PAGESIZE);
  printf("page size %ld\n", ps);

  /* 1. V8's aligned allocation: map size + alignment - page, trim both ends. */
  size_t size = 256 * KIB, align = 256 * KIB;
  size_t req = size + align - (size_t)ps;
  errno = 0;
  uint8_t *base = mmap(NULL, req, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  printf("reserve %zu KiB no access -> %p errno %d\n", req / KIB, (void *)base,
         errno);
  if (base != MAP_FAILED) {
    uint8_t *al = (uint8_t *)(((uintptr_t)base + align - 1) & ~(align - 1));
    size_t prefix = (size_t)(al - base);
    size_t suffix = req - prefix - size;
    printf("prefix %zu KiB, suffix %zu KiB\n", prefix / KIB, suffix / KIB);
    if (prefix) {
      errno = 0;
      int r = munmap(base, prefix);
      printf("munmap prefix -> %d errno %d (%s)\n", r, errno, strerror(errno));
    }
    if (suffix) {
      errno = 0;
      int r = munmap(al + size, suffix);
      printf("munmap suffix -> %d errno %d (%s)\n", r, errno, strerror(errno));
    }
    errno = 0;
    int r = mprotect(al, 64 * KIB, PROT_READ | PROT_WRITE);
    printf("mprotect 64 KiB read-write -> %d errno %d (%s)\n", r, errno,
           strerror(errno));
    if (r == 0) {
      memset(al, 0x5a, 64 * KIB);
      printf("wrote 64 KiB, byte %#x\n", al[64 * KIB - 1]);
    }
    errno = 0;
    r = mprotect(al, 64 * KIB, PROT_READ);
    printf("mprotect 64 KiB read-only -> %d errno %d\n", r, errno);
    errno = 0;
    r = mprotect(al, 64 * KIB, PROT_NONE);
    printf("mprotect 64 KiB no access -> %d errno %d\n", r, errno);
    errno = 0;
    r = munmap(al, size);
    printf("munmap middle -> %d errno %d\n", r, errno);
  }

  /* 2. Hints, from the top of V8's range (46 bits on x64) downward. */
  static const uintptr_t hints[] = {
      0x3ffff0000000, 0x200000000000, 0x100000000000, 0x80000000000,
      0x10000000000,  0x1000000000,   0x800000000,    0x100000000,
      0x40000000,
  };
  for (size_t i = 0; i < sizeof hints / sizeof hints[0]; i++)
    try_hint(hints[i], PROT_NONE);
  try_hint(0x200000000000, PROT_READ | PROT_WRITE);
  try_hint(0, PROT_NONE);

  printf("done\n");
  return 0;
}
