/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for daemon/test_console.py: ends itself with SIGTERM, to check
   that the daemon reports a job ended by a signal. */

#include <signal.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
  printf("job_sigterm: pid %d\n", getpid());
  fflush(stdout);
  kill(getpid(), SIGTERM);
  sleep(5);
  printf("job_sigterm: still here\n");
  return 0;
}
