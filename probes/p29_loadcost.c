// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
//
// p29: what does the console's ELF loader charge for the size of a program
// and for its relocations? The program does nothing; what is measured is the
// time from sending it to the loader until main runs, taken on the client.
// Built four ways (see the Makefile):
//
//   p29_loadcost.elf   as it is: the baseline
//   p29_big.elf        -DPAD_MIB=96: 96 MiB of initialised data, no relocation
//   p29_text.elf       -DPAD_MIB=36 -DPAD_EXEC: 36 MiB in the executable
//                      segment instead (Node's code is 36 MiB)
//   p29_rela.elf       -DRELOCS=100000: a table of 100,000 addresses, which
//                      the loader has to relocate one by one
//
// Node for the console is 126 MB with 101,260 relocations.
#include <stdio.h>
#include <stdint.h>

#ifdef PAD_MIB
#define STR2(x) #x
#define STR(x) STR2(x)
#ifdef PAD_EXEC
#define PAD_SECTION ".section .text.p29pad,\"ax\"\n"
#else
#define PAD_SECTION ".section .rodata.p29pad,\"a\"\n"
#endif
__asm__(PAD_SECTION
        ".globl p29_pad\n"
        "p29_pad:\n"
        ".fill " STR(PAD_MIB) "*1048576,1,0x5a\n"
        ".previous\n");
extern const unsigned char p29_pad[];
#endif

#ifdef RELOCS
static int anchor = 7;
static int *const table[RELOCS] = {[0 ... RELOCS - 1] = &anchor};
#endif

int main(void) {
  unsigned long sum = 0;
#ifdef PAD_MIB
  for (unsigned long i = 0; i < (unsigned long)PAD_MIB << 20; i += 1 << 20) sum += p29_pad[i];
  printf("pad: %d MiB, one byte per MiB sums to %lu (expected %lu)\n", PAD_MIB, sum,
         (unsigned long)PAD_MIB * 0x5a);
#endif
#ifdef RELOCS
  int *const volatile *t = table;
  for (int i = 0; i < RELOCS; i++) sum += (unsigned long)*t[i];
  printf("relocations: %d, sum of what they point to %lu (expected %lu)\n", RELOCS, sum,
         (unsigned long)RELOCS * 7);
#endif
  (void)sum;
  printf("p29 main ran\n");
  return 0;
}
