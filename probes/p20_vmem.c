/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 20: what a JavaScript engine with a JIT asks of memory.
   V8 reserves large ranges of address space without using them (4 GiB
   for its heap "cage", aligned to 4 GiB, and more with its sandbox on),
   then turns small parts of a range usable, executable, and unused again.
   The probe makes each of those calls once, on its own process:

   1. reserve 1, 4, 16, 64, 256 and 1024 GiB with no access, smallest
      first, stopping at the first size the console refuses, and note
      whether a reservation is charged to the 8 GiB memory budget;
   2. reserve 4 GiB aligned to 4 GiB;
   3. inside a reservation: make 1 MiB writable and use it, make a page
      executable and call code in it, go back and forth between writable
      and executable, give the memory back.

   About thirty system calls in all, none in a loop over time. It acts on
   memory in ways no earlier probe did, so run it with the console owner's
   go-ahead, once. */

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

static double budget_mib(void) {
  size_t sz = 0;
  if (sceKernelAvailableFlexibleMemorySize(&sz)) return -1;
  return (double)sz / MIB;
}

static void report(const char *what, int ok) {
  if (ok)
    printf("  %s: ok\n", what);
  else
    printf("  %s: FAILED (%s, errno %d)\n", what, strerror(errno), errno);
}

/* mov eax, imm32; ret */
static void emit_return(uint8_t *at, uint32_t value) {
  at[0] = 0xb8;
  memcpy(at + 1, &value, 4);
  at[5] = 0xc3;
}

static size_t reservations(void) {
  static const size_t sizes_gib[] = {1, 4, 16, 64, 256, 1024};
  size_t largest = 0;
  size_t i;

  printf("Reserving address space with no access (PROT_NONE), then releasing it:\n");
  for (i = 0; i < sizeof(sizes_gib) / sizeof(sizes_gib[0]); i++) {
    size_t size = sizes_gib[i] * GIB;
    double before = budget_mib();
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
      printf("  %4zu GiB: refused (%s, errno %d); not trying larger\n", sizes_gib[i], strerror(errno),
             errno);
      break;
    }
    printf("  %4zu GiB: at %p; memory budget %.0f MiB before, %.0f MiB while reserved\n", sizes_gib[i],
           p, before, budget_mib());
    if (munmap(p, size)) {
      printf("  %4zu GiB: munmap FAILED (%s, errno %d); stopping\n", sizes_gib[i], strerror(errno),
             errno);
      break;
    }
    largest = sizes_gib[i];
  }
  return largest;
}

static void aligned_reservation(void) {
  void *p;

  printf("Reserving 4 GiB aligned to 4 GiB:\n");
  p = mmap(NULL, 4 * GIB, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_ALIGNED(32), -1, 0);
  if (p == MAP_FAILED) {
    report("mmap with MAP_ALIGNED(32)", 0);
    return;
  }
  printf("  mmap with MAP_ALIGNED(32): at %p, %s\n", p,
         ((uintptr_t)p & (4 * GIB - 1)) == 0 ? "aligned" : "NOT aligned");
  report("munmap", munmap(p, 4 * GIB) == 0);
}

static void inside_a_reservation(size_t size) {
  long page = sysconf(_SC_PAGESIZE);
  uint8_t *base, *part;
  int (*fn)(void);
  double before;
  void *again;
  int ok;

  printf("Inside a reservation of %zu GiB (page size %ld):\n", size / GIB, page);
  base = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  if (base == MAP_FAILED) {
    report("reserve", 0);
    return;
  }
  part = base + size / 2;
  before = budget_mib();

  ok = mprotect(part, MIB, PROT_READ | PROT_WRITE) == 0;
  report("make 1 MiB in the middle readable and writable", ok);
  if (!ok) goto out;
  memset(part, 0x5a, MIB);
  printf("  write to all of it: ok; memory budget %.0f MiB before, %.0f MiB after\n", before,
         budget_mib());

  emit_return(part, 42);
  ok = mprotect(part, page, PROT_READ | PROT_EXEC) == 0;
  report("writable page to executable", ok);
  if (ok) {
    fn = (int (*)(void))(uintptr_t)part;
    printf("  call the code in it: returned %d, expected 42\n", fn());
  }
  ok = mprotect(part, page, PROT_READ | PROT_WRITE) == 0;
  report("executable page back to writable", ok);
  if (ok) {
    emit_return(part, 43);
    ok = mprotect(part, page, PROT_READ | PROT_EXEC) == 0;
    report("and to executable again", ok);
    if (ok) {
      fn = (int (*)(void))(uintptr_t)part;
      printf("  call the changed code: returned %d, expected 43\n", fn());
    }
  }
  ok = mprotect(part, page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
  report("page writable and executable at once", ok);

  ok = mprotect(part + 2 * page, 4096, PROT_READ) == 0;
  report("change 4 KiB, less than a page (the kernel may round or refuse)", ok);

  ok = madvise(part, MIB, MADV_FREE) == 0;
  report("madvise(MADV_FREE) on the 1 MiB", ok);
  printf("  memory budget after it: %.0f MiB\n", budget_mib());

  ok = mprotect(part, MIB, PROT_NONE) == 0;
  report("the 1 MiB back to no access", ok);
  printf("  memory budget after it: %.0f MiB\n", budget_mib());

  again = mmap(part, MIB, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
  report("map fresh no-access pages over the 1 MiB (MAP_FIXED)", again == (void *)part);
  printf("  memory budget after it: %.0f MiB\n", budget_mib());

out:
  report("release the reservation", munmap(base, size) == 0);
  printf("  memory budget at the end: %.0f MiB\n", budget_mib());
}

int main(void) {
  size_t largest;

  setvbuf(stdout, NULL, _IONBF, 0);
  printf("memory budget at the start: %.0f MiB\n", budget_mib());
  largest = reservations();
  if (largest >= 4) aligned_reservation();
  if (largest >= 1) inside_a_reservation((largest >= 4 ? 4 : 1) * GIB);
  printf("done\n");
  return 0;
}
