/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 26: what the console counts against a process that reserves
   address space.

   Node on the console stops at 11 worker threads when each reserves
   512 MiB, starts 16 when each reserves 128 MiB, and next to a 1 GiB
   WebAssembly memory cannot start a sixth. A single total of reserved
   bytes does not explain all three, so this probe asks the kernel
   directly. Every phase maps chunks of one size on its own process until
   the console refuses or a cap is reached, notes how many it got and
   where they were placed, and unmaps them all before the next phase:

   A. no access, 512 MiB chunks       (what a V8 code range is)
   B. no access, 128 MiB chunks
   C. no access, 16 MiB chunks        (many small ones: is it a count?)
   D. read-write, 128 MiB chunks, never written, capped at 6 GiB
   E. hold 1 GiB made read-write inside a no-access reservation (what a
      WebAssembly memory is), then phase B again
   F. hold 4 GiB the same way, then phase B again
   G. read-write-execute, 64 MiB chunks, capped at 2 GiB

   No byte of the mapped memory is read or written, so nothing is used,
   only asked for. About two thousand mmap and munmap calls, one after
   the other, none repeated over time, all on this process. It exhausts
   what the process may reserve on purpose, so run it with the console
   owner's go-ahead, once. */

#include <sys/types.h>
#include <sys/mman.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int sceKernelAvailableFlexibleMemorySize(size_t *);

#define KIB ((size_t)1024)
#define MIB (KIB * 1024)
#define GIB (MIB * 1024)
#define MAX_CHUNKS 1024

static void *chunks[MAX_CHUNKS];

static double flexible_mib(void) {
  size_t sz = 0;
  if (sceKernelAvailableFlexibleMemorySize(&sz)) return -1;
  return (double)sz / MIB;
}

/* The SDK's stubs may return a positive error number instead of -1. */
static int failed(void *p) { return p == MAP_FAILED || (uintptr_t)p < 0x10000; }

static const char *prot_name(int prot) {
  if (prot == PROT_NONE) return "no access";
  if (prot == (PROT_READ | PROT_WRITE)) return "read-write";
  return "read-write-execute";
}

/* Maps chunks until refused or until `cap` chunks; unmaps them all.
   Returns how many it got. */
static size_t fill(const char *label, int prot, size_t chunk, size_t cap) {
  size_t n = 0, i, unmap_failures = 0;
  uintptr_t lowest = UINTPTR_MAX, highest = 0;
  int err = 0;
  double before = flexible_mib(), during;

  if (cap > MAX_CHUNKS) cap = MAX_CHUNKS;
  while (n < cap) {
    void *p = mmap(NULL, chunk, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (failed(p)) {
      err = errno;
      break;
    }
    chunks[n++] = p;
    if ((uintptr_t)p < lowest) lowest = (uintptr_t)p;
    if ((uintptr_t)p + chunk > highest) highest = (uintptr_t)p + chunk;
  }
  during = flexible_mib();
  for (i = 0; i < n; i++)
    if (munmap(chunks[i], chunk)) unmap_failures++;

  printf("%s: %s, %zu MiB chunks: got %zu (%zu MiB)", label, prot_name(prot), chunk / MIB, n,
         n * (chunk / MIB));
  if (n == cap)
    printf(", stopped at the cap");
  else
    printf(", then refused (%s, errno %d)", strerror(err), err);
  if (n) printf("; placed in [%#lx, %#lx)", (unsigned long)lowest, (unsigned long)highest);
  printf("; flexible memory %.0f MiB before, %.0f MiB at the end", before, during);
  if (unmap_failures) printf("; %zu munmap FAILED", unmap_failures);
  printf("\n");
  fflush(stdout);
  return n;
}

/* Holds `size` made read-write inside a no-access reservation of the same
   size, runs phase B, lets go. */
static void fill_while_holding(const char *label, size_t size) {
  char sub[64];
  void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);

  if (failed(p)) {
    printf("%s: reserving %zu MiB FAILED (%s, errno %d)\n", label, size / MIB, strerror(errno), errno);
    fflush(stdout);
    return;
  }
  if (mprotect(p, size, PROT_READ | PROT_WRITE)) {
    printf("%s: making %zu MiB read-write FAILED (%s, errno %d)\n", label, size / MIB, strerror(errno),
           errno);
    fflush(stdout);
    munmap(p, size);
    return;
  }
  snprintf(sub, sizeof sub, "%s (holding %zu MiB read-write at %p)", label, size / MIB, p);
  fill(sub, PROT_NONE, 128 * MIB, 512);
  if (munmap(p, size)) printf("%s: munmap of the held memory FAILED\n", label);
}

int main(void) {
  printf("== p26_vmlimit ==\n");
  printf("page size %ld, flexible memory available %.0f MiB\n", sysconf(_SC_PAGESIZE), flexible_mib());
  fflush(stdout);

  fill("A", PROT_NONE, 512 * MIB, 128);
  fill("B", PROT_NONE, 128 * MIB, 512);
  fill("C", PROT_NONE, 16 * MIB, 1024);
  fill("D", PROT_READ | PROT_WRITE, 128 * MIB, 48);
  fill_while_holding("E", 1 * GIB);
  fill_while_holding("F", 4 * GIB);
  fill("G", PROT_READ | PROT_WRITE | PROT_EXEC, 64 * MIB, 32);
  fill("B again", PROT_NONE, 128 * MIB, 512);

  printf("flexible memory available at the end %.0f MiB\n", flexible_mib());
  printf("== done ==\n");
  return 0;
}
