/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for daemon/test_console.py: prints four lines, 300 ms apart,
   and exits with code 5. A test that asks for streamed output can then
   see whether the lines arrive as they are printed. */

#include <stdio.h>
#include <unistd.h>

int main(void) {
  for (int i = 1; i <= 4; i++) {
    printf("tick %d\n", i);
    fflush(stdout);
    usleep(300 * 1000);
  }
  return 5;
}
