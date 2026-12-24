/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 6: can the daemon find, watch and stop a job started by the ELF
   loader? Read-only: lists the loader's children, checks that a sibling
   process accepts a null signal and a kqueue exit watch. Nothing is killed.

   Background: ELF jobs run as children of the loader, not of the daemon,
   so today the daemon cannot report their exit code or stop them on
   timeout. If a job can be identified as "new child of the loader" and
   watched with EVFILT_PROC, both become possible. */

#include <sys/types.h>
#include <sys/event.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  pid_t me = getpid(), parent = getppid(), sibling = -1;
  size_t size = 0;
  char *buf, *p;
  int total = 0, kq;

  printf("== p6_jobctl ==\n");
  printf("pid=%d ppid=%d now=%ld\n", me, parent, (long)time(NULL));

  if (sysctl(mib, 4, NULL, &size, NULL, 0)) {
    printf("process list size: error: %s\n", strerror(errno));
    printf("== done ==\n");
    return 1;
  }
  size += size / 4;
  buf = malloc(size);
  if (!buf || sysctl(mib, 4, buf, &size, NULL, 0)) {
    printf("process list: error: %s\n", strerror(errno));
    printf("== done ==\n");
    return 1;
  }

  printf("loader and its children:\n");
  for (p = buf; p < buf + size;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p;
    if (ki->ki_structsize <= 0) break;
    p += ki->ki_structsize;
    total++;
    if (ki->ki_pid == parent || ki->ki_ppid == parent) {
      printf("  pid=%-6d ppid=%-6d started=%-11ld cpu=%8.1fs comm=%s%s\n",
             ki->ki_pid, ki->ki_ppid, (long)ki->ki_start.tv_sec,
             ki->ki_runtime / 1e6, ki->ki_comm,
             ki->ki_pid == me ? "  (this probe)" : "");
      if (ki->ki_ppid == parent && ki->ki_pid != me && sibling < 0)
        sibling = ki->ki_pid;
    }
  }
  printf("processes visible: %d\n", total);
  free(buf);

  if (sibling < 0) {
    printf("no sibling process to test against\n");
    printf("== done ==\n");
    return 0;
  }

  printf("sibling pid %d:\n", sibling);
  if (kill(sibling, 0))
    printf("  null signal: error: %s\n", strerror(errno));
  else
    printf("  null signal: ok (the daemon could signal a job)\n");

  kq = kqueue();
  if (kq < 0) {
    printf("  kqueue: error: %s\n", strerror(errno));
  } else {
    struct kevent ev;
    EV_SET(&ev, sibling, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &ev, 1, NULL, 0, NULL))
      printf("  exit watch (EVFILT_PROC): error: %s\n", strerror(errno));
    else
      printf("  exit watch (EVFILT_PROC): ok (the daemon could learn a job's exit status)\n");
    close(kq);
  }

  printf("== done ==\n");
  return 0;
}
