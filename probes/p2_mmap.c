/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 2: Can we map executable+writable memory?
   This determines whether JIT-based runtimes (V8, LuaJIT) can work.
   Read-only test: maps a page, writes a tiny function, calls it, unmaps. */

#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>

static int test_mmap(int prot, const char *label) {
  size_t pgsz = getpagesize();
  void *p = mmap(NULL, pgsz, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  if (p == MAP_FAILED) {
    printf("%-20s FAIL (mmap: %s)\n", label, strerror(errno));
    return -1;
  }
  printf("%-20s OK   addr=%p\n", label, p);
  munmap(p, pgsz);
  return 0;
}

int main() {
  printf("== p2_mmap ==\n");
  printf("pagesize: %d\n", getpagesize());

  /* 1. RW only */
  test_mmap(PROT_READ | PROT_WRITE, "RW");

  /* 2. RX only */
  test_mmap(PROT_READ | PROT_EXEC, "RX");

  /* 3. RWX — the JIT case */
  int rwx = test_mmap(PROT_READ | PROT_WRITE | PROT_EXEC, "RWX");

  /* 4. If RWX failed, try W->X upgrade (map RW, mprotect to RX) */
  if (rwx != 0) {
    size_t pgsz = getpagesize();
    void *p = mmap(NULL, pgsz, PROT_READ | PROT_WRITE,
                   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) {
      printf("%-20s FAIL (mmap RW: %s)\n", "W->X upgrade", strerror(errno));
    } else {
      if (mprotect(p, pgsz, PROT_READ | PROT_EXEC) == 0) {
        printf("%-20s OK   (RW then mprotect RX)\n", "W->X upgrade");
      } else {
        printf("%-20s FAIL (mprotect: %s)\n", "W->X upgrade", strerror(errno));
      }
      munmap(p, pgsz);
    }
  }

  /* 5. Actually call code in executable memory */
  {
    size_t pgsz = getpagesize();
    int prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    void *p = mmap(NULL, pgsz, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) {
      /* try the two-step */
      p = mmap(NULL, pgsz, PROT_READ | PROT_WRITE,
               MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
      if (p != MAP_FAILED) {
        /* write first, then flip to RX */
        /* x86-64: mov eax, 42; ret */
        unsigned char code[] = {0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3};
        memcpy(p, code, sizeof(code));
        if (mprotect(p, pgsz, PROT_READ | PROT_EXEC) != 0) {
          printf("%-20s FAIL (mprotect for call: %s)\n", "call JIT code",
                 strerror(errno));
          munmap(p, pgsz);
          p = MAP_FAILED;
        }
      }
    } else {
      /* RWX worked, write directly */
      unsigned char code[] = {0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3};
      memcpy(p, code, sizeof(code));
    }

    if (p != MAP_FAILED) {
      int (*fn)(void) = (int (*)(void))p;
      int result = fn();
      printf("%-20s %s (returned %d, expected 42)\n", "call JIT code",
             result == 42 ? "OK" : "WRONG", result);
      munmap(p, pgsz);
    }
  }

  printf("== done ==\n");
  return 0;
}
