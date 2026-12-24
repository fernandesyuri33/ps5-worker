/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 25: what are a job's standard descriptors?
   A payload gets no arguments and no environment. If its stdout is the
   very connection the daemon opened to the ELF loader, the port at the
   other end names the job, and the daemon knows that port before the job
   starts: a way to hand a job its arguments in a file. This looks at
   descriptors 0, 1 and 2 of this process and prints what they are. It
   reads nothing from them and changes nothing. */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *kind(mode_t m) {
  if (S_ISSOCK(m)) return "socket";
  if (S_ISFIFO(m)) return "pipe";
  if (S_ISCHR(m)) return "character device";
  if (S_ISREG(m)) return "regular file";
  if (S_ISDIR(m)) return "directory";
  return "something else";
}

/* The SDK's stubs may return the error number instead of -1, so anything
   but 0 is a failure here, and errno is printed next to the return value. */
static void addr(const char *what, int fd,
                 int (*fn)(int, struct sockaddr *, socklen_t *)) {
  struct sockaddr_storage ss;
  socklen_t len = sizeof(ss);
  char text[64] = "?";
  int r;

  memset(&ss, 0, sizeof(ss));
  errno = 0;
  r = fn(fd, (struct sockaddr *)&ss, &len);
  if (r) {
    printf("    %s: failed, returned %d, errno %d (%s)\n", what, r, errno, strerror(errno));
    return;
  }
  if (ss.ss_family == AF_INET) {
    struct sockaddr_in *in = (struct sockaddr_in *)&ss;
    int loopback = ntohl(in->sin_addr.s_addr) >> 24 == 127;

    inet_ntop(AF_INET, &in->sin_addr, text, sizeof(text));
    /* Only a loopback address is printed; any other is the console's. */
    printf("    %s: %s port %d\n", what, loopback ? text : "(not loopback)", ntohs(in->sin_port));
  } else {
    printf("    %s: family %d, length %d\n", what, (int)ss.ss_family, (int)len);
  }
}

int main(void) {
  struct stat st[3];
  int ok[3];
  int fd;

  printf("pid %d, parent %d\n", (int)getpid(), (int)getppid());
  for (fd = 0; fd < 3; fd++) {
    errno = 0;
    ok[fd] = fstat(fd, &st[fd]) == 0;
    if (!ok[fd]) {
      printf("fd %d: fstat failed, errno %d (%s)\n", fd, errno, strerror(errno));
      continue;
    }
    printf("fd %d: %s\n", fd, kind(st[fd].st_mode));
    if (S_ISSOCK(st[fd].st_mode)) {
      int type = 0;
      socklen_t tl = sizeof(type);

      if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl))
        printf("    type %s\n", type == SOCK_STREAM ? "stream" : "other");
      addr("this end", fd, getsockname);
      addr("other end", fd, getpeername);
    }
  }
  if (ok[0] && ok[1] && ok[2])
    printf("same object: 0 and 1 %s, 1 and 2 %s\n",
           st[0].st_dev == st[1].st_dev && st[0].st_ino == st[1].st_ino ? "yes" : "no",
           st[1].st_dev == st[2].st_dev && st[1].st_ino == st[2].st_ino ? "yes" : "no");
  return 0;
}
