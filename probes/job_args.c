/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for daemon/test_console.py, and the example of how a job finds
   its arguments (PS5D_EXEC_FILE in daemon/protocol.h): its standard output
   is the daemon's connection to the loader, and the port at the other end
   names the file the daemon left for it. Prints the file as it is, or
   "job_args: no file". */

#include <sys/types.h>
#include <sys/socket.h>

#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
  struct sockaddr_in peer;
  socklen_t len = sizeof(peer);
  char path[64];
  char buf[4096];
  size_t n;
  FILE *f;

  memset(&peer, 0, sizeof(peer));
  /* Anything but 0 is a failure: the SDK's stubs may return the error
     number instead of -1. */
  if (getpeername(STDOUT_FILENO, (struct sockaddr *)&peer, &len) || peer.sin_family != AF_INET) {
    printf("job_args: standard output is not a TCP connection\n");
    return 2;
  }
  snprintf(path, sizeof(path), "/data/ps5-worker/jobs/%d.args", ntohs(peer.sin_port));
  f = fopen(path, "rb");
  if (!f) {
    printf("job_args: no file\n");
    return errno == ENOENT ? 0 : 3;
  }
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) fwrite(buf, 1, n, stdout);
  fclose(f);
  return 0;
}
