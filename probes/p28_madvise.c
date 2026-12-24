/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 28: what giving memory back costs on the console, and whether it
   gives anything back.

   An allocator returns memory it no longer needs with madvise(). On
   FreeBSD, which the console's kernel descends from, MADV_DONTNEED only
   lowers the priority of the pages and MADV_FREE lets the kernel take
   them. Node on the console spent 264 ms in a thousand such calls, one of
   them 132 ms long, with every other thread's mapping call waiting behind
   it. This probe measures, on 256 MiB of its own memory:

   1. how long the first write to every page takes
   2. MADV_DONTNEED: how long, what the free-memory counter does, whether
      the contents survive, how long writing every page again takes
   3. the same for MADV_FREE
   4. the same for mapping no-access memory over it and making it
      read-write again (what V8 does to give pages back)
   5. munmap

   One process, its own memory, each call made once. */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int sceKernelAvailableFlexibleMemorySize(size_t *);

#define MIB ((size_t)1024 * 1024)
#define SIZE (256 * MIB)
#define STEP ((size_t)4096)

static double flexible_mib(void) {
  size_t sz = 0;
  if (sceKernelAvailableFlexibleMemorySize(&sz)) return -1;
  return (double)sz / MIB;
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* Writes one byte in every 4 KiB and returns the milliseconds it took. */
static double touch(unsigned char *p, unsigned char value) {
  double start = now_ms();
  for (size_t i = 0; i < SIZE; i += STEP) p[i] = value;
  return now_ms() - start;
}

/* How many of the bytes written by touch() still hold `value`. */
static size_t kept(const unsigned char *p, unsigned char value) {
  size_t n = 0;
  for (size_t i = 0; i < SIZE; i += STEP) n += p[i] == value;
  return n;
}

static void line(const char *what, double ms, int rc) {
  printf("%-34s rc %d errno %d  %8.2f ms  free %.0f MiB\n", what, rc,
         rc ? errno : 0, ms, flexible_mib());
  fflush(stdout);
}

int main(void) {
  const size_t pages = SIZE / STEP;
  double start;
  int rc;

  printf("page size %ld, free %.0f MiB\n", sysconf(_SC_PAGESIZE),
         flexible_mib());

  start = now_ms();
  unsigned char *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED || (uintptr_t)p < 0x10000) {
    printf("mmap failed, errno %d\n", errno);
    return 1;
  }
  line("mmap 256 MiB read-write", now_ms() - start, 0);
  line("first write to every page", touch(p, 1), 0);
  line("second write to every page", touch(p, 2), 0);

  start = now_ms();
  rc = madvise(p, SIZE, MADV_DONTNEED);
  line("madvise MADV_DONTNEED", now_ms() - start, rc);
  printf("  contents kept: %zu of %zu\n", kept(p, 2), pages);
  line("write to every page again", touch(p, 3), 0);

  start = now_ms();
  rc = madvise(p, SIZE, MADV_FREE);
  line("madvise MADV_FREE", now_ms() - start, rc);
  printf("  contents kept: %zu of %zu\n", kept(p, 3), pages);
  line("write to every page again", touch(p, 4), 0);

  start = now_ms();
  void *q = mmap(p, SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
                 -1, 0);
  line("map no-access memory over it", now_ms() - start, q != (void *)p);
  start = now_ms();
  rc = mprotect(p, SIZE, PROT_READ | PROT_WRITE);
  line("make it read-write again", now_ms() - start, rc);
  printf("  contents kept: %zu of %zu\n", kept(p, 4), pages);
  line("write to every page again", touch(p, 5), 0);

  /* One megabyte, to see what a small return costs. */
  start = now_ms();
  rc = madvise(p, MIB, MADV_DONTNEED);
  line("madvise MADV_DONTNEED, 1 MiB", now_ms() - start, rc);
  start = now_ms();
  rc = madvise(p + 16 * MIB, MIB, MADV_FREE);
  line("madvise MADV_FREE, 1 MiB", now_ms() - start, rc);

  start = now_ms();
  rc = munmap(p, SIZE);
  line("munmap", now_ms() - start, rc);
  printf("done\n");
  return 0;
}
