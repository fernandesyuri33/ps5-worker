// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
//
// p30: which of its two speeds is the console running at? (See p29 in
// RESULTS.md: the same binaries ran at two speeds on one day.)
//
// Three single-threaded measurements, in this process only:
//
//   chain   a chain of additions, each needing the one before it. One
//           addition takes one clock cycle, so additions per second is
//           the clock the core really runs at.
//   chase   random reads through a 64 MiB table, each address read from
//           the one before: time per read is memory latency.
//   sweep   reading the same table in order: memory throughput.
//
// Built two ways (see the Makefile):
//
//   p30_speedstate.elf   the three measurements, no system call beyond
//                        mmap and clock_gettime
//   p30_clock.elf        -DREAD_CLOCK: first asks the console, once
//                        each, for the clock of each core
//                        (sceKernelGetCpuCoreClock, MHz in eight ints)
//                        and for the SoC's clock domains
//                        (sceKernelGetSocClock, MHz in 26 uint32_t; the
//                        memory and fabric clocks are among them).
//                        Declarations from the public ps5-hwinfo tool;
//                        the SDK has none. Read-only.
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <sys/mman.h>

#ifdef READ_CLOCK
int sceKernelGetCpuCoreClock(int *mhz_per_core);
int sceKernelGetSocClock(uint32_t *mhz_per_domain);
#endif

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

#define ADD8 "add $1, %[x]\n add $1, %[x]\n add $1, %[x]\n add $1, %[x]\n" \
             "add $1, %[x]\n add $1, %[x]\n add $1, %[x]\n add $1, %[x]\n"

static uint64_t chain(uint64_t n) {
  uint64_t x = 0;
  __asm__ volatile("1:\n" ADD8 "dec %[n]\n jnz 1b\n"
                   : [x] "+r"(x), [n] "+r"(n) : : "cc");
  return x;
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rng(void) {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 7;
  rng_state ^= rng_state << 17;
  return rng_state;
}

int main(void) {
#ifdef READ_CLOCK
  {
    int mhz[64];
    memset(mhz, 0xff, sizeof(mhz)); /* -1: shows how many the call writes */
    errno = 0;
    int rc = sceKernelGetCpuCoreClock(mhz);
    printf("sceKernelGetCpuCoreClock: rc %d (0x%x), errno %d\n", rc, rc, errno);
    int written = 0;
    for (int i = 0; i < 64; i++) if (mhz[i] != -1) written = i + 1;
    printf("  entries written: %d\n ", written);
    for (int i = 0; i < written; i++) printf(" %d", mhz[i]);
    printf("\n");
    fflush(stdout);

    uint32_t soc[128];
    memset(soc, 0xff, sizeof(soc));
    errno = 0;
    rc = sceKernelGetSocClock(soc);
    printf("sceKernelGetSocClock: rc %d (0x%x), errno %d\n", rc, rc, errno);
    written = 0;
    for (int i = 0; i < 128; i++) if (soc[i] != 0xffffffffu) written = i + 1;
    printf("  entries written: %d\n ", written);
    for (int i = 0; i < written; i++) printf(" %u", soc[i]);
    printf("\n");
    fflush(stdout);
  }
#endif

  for (int round = 0; round < 3; round++) {
    const uint64_t n = 50u * 1000 * 1000;
    double t = now();
    uint64_t x = chain(n);
    t = now() - t;
    printf("chain: %llu additions in %.3f s = %.2f GHz\n",
           (unsigned long long)x, t, x / t / 1e9);
  }
  fflush(stdout);

  const size_t entries = (64u << 20) / sizeof(uint64_t);
  uint64_t *tab = mmap(0, entries * sizeof(uint64_t), PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (tab == MAP_FAILED) { perror("mmap"); return 1; }
  /* Sattolo's shuffle: one cycle through every entry. */
  for (size_t i = 0; i < entries; i++) tab[i] = i;
  for (size_t i = entries - 1; i > 0; i--) {
    size_t j = rng() % i;
    uint64_t v = tab[i]; tab[i] = tab[j]; tab[j] = v;
  }

  for (int round = 0; round < 3; round++) {
    const size_t steps = 4u * 1000 * 1000;
    uint64_t p = 0;
    double t = now();
    for (size_t i = 0; i < steps; i++) p = tab[p];
    t = now() - t;
    printf("chase: %.1f ns per read (ended at %llu)\n", t / steps * 1e9,
           (unsigned long long)p);
  }
  for (int round = 0; round < 3; round++) {
    uint64_t sum = 0;
    double t = now();
    for (int k = 0; k < 4; k++)
      for (size_t i = 0; i < entries; i++) sum += tab[i];
    t = now() - t;
    printf("sweep: %.2f GiB/s (sum %llu)\n", 4 * 64.0 / 1024 / t,
           (unsigned long long)sum);
  }
  return 0;
}
