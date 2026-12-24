/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for daemon/test_console.py: prints to stdout and stderr, then
   exits with code 7. */

#include <stdio.h>

int main(void) {
  printf("job_exit7: stdout\n");
  fflush(stdout);
  fprintf(stderr, "job_exit7: stderr\n");
  return 7;
}
