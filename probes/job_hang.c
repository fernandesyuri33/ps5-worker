/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for daemon/test_console.py: never exits. It appends a byte to a
   file ten times a second, so the test can see whether it is still alive
   after the daemon was supposed to stop it. */

#include <sys/stat.h>

#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#define HEARTBEAT "/data/ps5-worker/test/hang.txt"

int main(void) {
  printf("job_hang: pid %d\n", getpid());
  fflush(stdout);
  mkdir("/data/ps5-worker", 0777);
  mkdir("/data/ps5-worker/test", 0777);
  for (;;) {
    int fd = open(HEARTBEAT, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
      write(fd, ".", 1);
      close(fd);
    }
    usleep(100 * 1000);
  }
}
