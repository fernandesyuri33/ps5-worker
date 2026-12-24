/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 10: how does the console share one CPU between threads?
   The daemon was seen to stop accepting connections for seconds while
   script jobs were busy on the loader's CPUs. This probe prints the
   scheduling class of a payload thread, then pins a busy thread and a
   mostly-sleeping thread to the same CPU and measures how late the sleeper
   wakes, first as things are and then with the busy thread's priority
   lowered in each way the console might accept.
   Changes only this probe's own threads. */

#include <sys/param.h>
#include <sys/cpuset.h>
#include <sys/resource.h>
#include <sys/rtprio.h>

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MASK_SIZE sizeof(uint64_t)
#define RUN_MS 1500

static uint64_t g_cpu_mask; /* the one CPU both threads are pinned to */

static int64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void pin(void) {
  if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASK_SIZE,
                         (cpuset_t *)&g_cpu_mask))
    printf("    pin failed: %s\n", strerror(errno));
}

static void describe(const char *who) {
  struct sched_param sp = {0};
  struct rtprio rtp = {0};
  int policy = -1;
  int r1 = pthread_getschedparam(pthread_self(), &policy, &sp);
  int r2 = rtprio_thread(RTP_LOOKUP, 0, &rtp);

  printf("  %s: policy %d (%s), sched_priority %d%s; rtprio type %d prio %d%s\n", who,
         policy,
         policy == SCHED_FIFO ? "FIFO" : policy == SCHED_RR ? "RR" : policy == SCHED_OTHER ? "OTHER" : "?",
         sp.sched_priority, r1 ? " [getschedparam failed]" : "", rtp.type, rtp.prio,
         r2 ? " [rtprio failed]" : "");
}

/* Ways of lowering the calling thread's priority. Returns 0 if accepted. */
enum { M_NONE, M_POSIX_DOWN, M_POSIX_UP, M_RTPRIO_DOWN, M_TIMESHARE, M_IDLE, M_OTHER, M_COUNT };
static const char *const mode_names[] = {
    "unchanged",
    "pthread_setschedparam, sched_priority - 1",
    "pthread_setschedparam, sched_priority + 1",
    "rtprio_thread, same class, prio + 1",
    "rtprio_thread, class NORMAL (time sharing)",
    "rtprio_thread, class IDLE",
    "pthread_setschedparam, policy SCHED_OTHER",
};

static int lower(int mode) {
  struct sched_param sp = {0};
  struct rtprio rtp = {0};
  int policy = 0, r = 0;

  pthread_getschedparam(pthread_self(), &policy, &sp);
  rtprio_thread(RTP_LOOKUP, 0, &rtp);
  switch (mode) {
    case M_NONE:
      return 0;
    case M_POSIX_DOWN:
      sp.sched_priority -= 1;
      r = pthread_setschedparam(pthread_self(), policy, &sp);
      break;
    case M_POSIX_UP:
      sp.sched_priority += 1;
      r = pthread_setschedparam(pthread_self(), policy, &sp);
      break;
    case M_RTPRIO_DOWN:
      rtp.prio += 1;
      r = rtprio_thread(RTP_SET, 0, &rtp) ? errno : 0;
      break;
    case M_TIMESHARE:
      rtp.type = RTP_PRIO_NORMAL;
      rtp.prio = 0;
      r = rtprio_thread(RTP_SET, 0, &rtp) ? errno : 0;
      break;
    case M_IDLE:
      rtp.type = RTP_PRIO_IDLE;
      rtp.prio = 0;
      r = rtprio_thread(RTP_SET, 0, &rtp) ? errno : 0;
      break;
    case M_OTHER:
      sp.sched_priority = 0;
      r = pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);
      break;
  }
  return r;
}

struct spinner {
  int yield_ms; /* call sched_yield() this often; 0: never */
  int64_t longest_gap_us; /* longest time between two steps of work */
  int mode;
  int set_error;
  int64_t deadline;
  uint64_t chunks;
  uint64_t per_window[RUN_MS / 100 + 1];
  int64_t start;
};

static void *spin(void *arg) {
  struct spinner *s = arg;
  volatile double x = 1.0;
  int64_t last, next_yield;

  pin();
  s->set_error = lower(s->mode);
  if (s->mode != M_NONE && !s->set_error) describe("    busy thread now");
  s->start = now_us();
  last = next_yield = s->start;
  for (;;) {
    int64_t t = now_us();
    size_t w;
    if (t >= s->deadline) break;
    if (t - last > s->longest_gap_us) s->longest_gap_us = t - last;
    last = t;
    if (s->yield_ms && t >= next_yield) {
      next_yield = t + s->yield_ms * 1000;
      sched_yield();
    }
    for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    s->chunks++;
    w = (size_t)((t - s->start) / 100000);
    if (w < sizeof(s->per_window) / sizeof(s->per_window[0])) s->per_window[w]++;
  }
  return NULL;
}

struct sleeper {
  int64_t deadline;
  int wakes;
  int64_t worst_us, total_us;
};

/* Sleeps 20 ms at a time and notes how late each wake-up was. */
static void *nap(void *arg) {
  struct sleeper *s = arg;

  pin();
  for (;;) {
    int64_t t0 = now_us(), late;
    if (t0 >= s->deadline) break;
    usleep(20000);
    late = now_us() - t0 - 20000;
    if (late < 0) late = 0;
    s->wakes++;
    s->total_us += late;
    if (late > s->worst_us) s->worst_us = late;
  }
  return NULL;
}

static void two_spinners(int yield_ms) {
  struct spinner a = {.yield_ms = yield_ms}, b = {.yield_ms = yield_ms};
  pthread_t ta, tb;
  int64_t deadline = now_us() + RUN_MS * 1000;

  a.deadline = b.deadline = deadline;
  pthread_create(&ta, NULL, spin, &a);
  pthread_create(&tb, NULL, spin, &b);
  pthread_join(ta, NULL);
  pthread_join(tb, NULL);
  if (yield_ms)
    printf("two busy threads of equal priority on one cpu, each calling sched_yield every %d ms,\n"
           "work per 100 ms:\n  A:", yield_ms);
  else
    printf("two busy threads of equal priority on one cpu, work per 100 ms:\n  A:");
  for (int i = 0; i < RUN_MS / 100; i++) printf(" %4llu", (unsigned long long)a.per_window[i]);
  printf("\n  B:");
  for (int i = 0; i < RUN_MS / 100; i++) printf(" %4llu", (unsigned long long)b.per_window[i]);
  printf("\n  longest time kept off the cpu: A %lld ms, B %lld ms\n",
         (long long)(a.longest_gap_us / 1000), (long long)(b.longest_gap_us / 1000));
  fflush(stdout);
}

static void sleeper_against(int mode) {
  struct spinner sp = {.mode = mode};
  struct sleeper sl = {0};
  pthread_t ts, tn;
  int64_t deadline = now_us() + RUN_MS * 1000;

  printf("busy thread: %s\n", mode_names[mode]);
  sp.deadline = sl.deadline = deadline;
  pthread_create(&ts, NULL, spin, &sp);
  usleep(100000); /* let the busy thread settle on the cpu first */
  pthread_create(&tn, NULL, nap, &sl);
  pthread_join(ts, NULL);
  pthread_join(tn, NULL);
  if (sp.set_error) {
    printf("    not accepted: %s\n", strerror(sp.set_error));
  } else {
    printf("    sleeper woke %d times in %d ms; latest wake-up %lld ms, average %.1f ms; "
           "busy thread did %llu units\n",
           sl.wakes, RUN_MS - 100, (long long)(sl.worst_us / 1000),
           sl.wakes ? sl.total_us / 1000.0 / sl.wakes : 0.0,
           (unsigned long long)sp.chunks);
  }
  fflush(stdout);
}

int main(void) {
  uint64_t loader_mask = 0;
  cpusetid_t root;

  printf("== p10_sched ==\n");
  cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, MASK_SIZE, (cpuset_t *)&loader_mask);
  g_cpu_mask = loader_mask & -loader_mask; /* the lowest of the loader's CPUs */
  printf("pinning to cpu %d\n", __builtin_ctzll(g_cpu_mask));
  describe("main thread");
  printf("  nice %d; priority range of this policy: %d to %d\n",
         getpriority(PRIO_PROCESS, 0), sched_get_priority_min(SCHED_FIFO),
         sched_get_priority_max(SCHED_FIFO));

  /* Like the daemon: leave the loader's CPU set. */
  if (!cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root))
    cpuset_setid(CPU_WHICH_PID, -1, root);

  two_spinners(0);
  two_spinners(0);
  two_spinners(5);
  two_spinners(5);
  for (int mode = 0; mode < M_COUNT; mode++) sleeper_against(mode);

  printf("== done ==\n");
  return 0;
}
