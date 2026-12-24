/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 14: can a payload change the scheduling priority of another
   payload's threads? The daemon lowers the priority of its script jobs,
   which are its own threads. An ELF job is another process. This probe
   takes the pid that a running job_spin.elf left in its pid file (start
   one through the daemon first, with a run of 10 s or more) and tries
   each way of lowering its priority, showing the threads' priorities
   after each step. It touches no other process.

   It makes each change once. Do not turn this into a loop: a daemon build
   that changed a job's priority about a hundred times a second was the
   last thing running before the console crashed (see
   probes/RESULTS.md). */

#include <sys/types.h>
#include <sys/rtprio.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PIDFILE "/data/ps5-worker/test/spin.pid"

static pid_t find_target(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  char *buf, *p;
  pid_t found = 0, want = 0;
  FILE *f = fopen(PIDFILE, "r");

  if (!f) {
    printf("%s: %s\n", PIDFILE, strerror(errno));
    return 0;
  }
  if (fscanf(f, "%d", &want) != 1) want = 0;
  fclose(f);
  if (want <= 0) return 0;
  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return 0;
  size += size / 4 + 4096;
  buf = malloc(size);
  if (sysctl(mib, 4, buf, &size, NULL, 0)) return 0;
  for (p = buf; p < buf + size;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p;
    if (ki->ki_structsize <= 0) break;
    p += ki->ki_structsize;
    /* Only a payload started by the same loader as this probe. */
    if (ki->ki_pid == want && ki->ki_ppid == getppid()) found = ki->ki_pid;
  }
  free(buf);
  return found;
}

static const char *result(int failed) { return failed ? strerror(errno) : "ok"; }

static void look(pid_t pid, const char *when) {
  struct rtprio rtp = {0};
  struct sched_param sp = {0};
  int r = rtprio(RTP_LOOKUP, pid, &rtp);

  printf("%s: rtprio(LOOKUP, pid) %s", when, result(r));
  if (!r) printf(" (type %d prio %d)", rtp.type, rtp.prio);
  r = sched_getparam(pid, &sp);
  printf("; sched_getparam(pid) %s", result(r));
  if (!r) printf(" (priority %d)", sp.sched_priority);
  printf("; sched_getscheduler(pid) %d\n", sched_getscheduler(pid));
}

int main(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_INC_THREAD, 0};
  struct rtprio own = {0}, rtp;
  struct sched_param sp = {0};
  size_t size = 0;
  pid_t pid;
  int r;

  printf("== p14_otherprio ==\n");
  pid = find_target();
  if (!pid) {
    printf("no job_spin.elf is running: start one through the daemon first\n");
    return 1;
  }
  rtprio_thread(RTP_LOOKUP, 0, &own);
  printf("this probe's own thread: rtprio type %d prio %d\n", own.type, own.prio);
  mib[3] = pid;
  printf("list of the target's threads (kern.proc.pid with threads): %s\n",
         result(sysctl(mib, 4, NULL, &size, NULL, 0)));
  look(pid, "before");

  /* The job prints each thread's priority when it ends, which shows what
     these two calls reached: 749 from the first, 730 from the second. */
  rtp = own;
  rtp.prio = 749;
  r = rtprio(RTP_SET, pid, &rtp);
  printf("rtprio(SET, pid, type %d prio 749): %s\n", rtp.type, result(r));
  look(pid, "after");

  sp.sched_priority = 730;
  r = sched_setparam(pid, &sp);
  printf("sched_setparam(pid, 730): %s\n", result(r));
  look(pid, "after");
  printf("== done ==\n");
  return 0;
}
