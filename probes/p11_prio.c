/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 11: how much CPU does a busy thread get at each priority?
   Probe 10 showed that payload threads are SCHED_FIFO at priority 700 and
   that a larger number gives way. This one pins a busy thread to each of
   the loader's CPUs in turn, at a range of priorities, with and without
   sched_yield, and prints the work it got done. A drop at some priority
   means something else on that CPU runs at or above it.
   Changes only this probe's own threads. */

#include <sys/param.h>
#include <sys/cpuset.h>

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MASK_SIZE sizeof(uint64_t)
#define RUN_MS 300

static int64_t now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

struct run {
  uint64_t mask;
  int priority;
  int yield_ms;
  int pause_ms; /* sleep 1 ms this often; 0: never */
  int64_t slept_us;
  int pauses;
  int error;
  uint64_t chunks;
};

static void *spin(void *arg) {
  struct run *r = arg;
  struct sched_param sp;
  volatile double x = 1.0;
  int64_t deadline, next_yield, next_pause;
  int policy;

  if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASK_SIZE, (cpuset_t *)&r->mask)) {
    r->error = errno;
    return NULL;
  }
  pthread_getschedparam(pthread_self(), &policy, &sp);
  sp.sched_priority = r->priority;
  if ((r->error = pthread_setschedparam(pthread_self(), policy, &sp))) return NULL;

  deadline = now_us() + RUN_MS * 1000;
  next_yield = 0;
  next_pause = now_us() + r->pause_ms * 1000;
  for (;;) {
    int64_t t = now_us();
    if (t >= deadline) break;
    if (r->pause_ms && t >= next_pause) {
      usleep(1000);
      next_pause = now_us();
      r->slept_us += next_pause - t;
      r->pauses++;
      next_pause += r->pause_ms * 1000;
    }
    if (r->yield_ms && t >= next_yield) {
      next_yield = t + r->yield_ms * 1000;
      sched_yield();
    }
    for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    r->chunks++;
  }
  return NULL;
}

int main(void) {
  static const int prios[] = {700, 701, 710, 730, 750, 760, 765, 766, 767};
  uint64_t loader_mask = 0;

  printf("== p11_prio ==\n");
  cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, MASK_SIZE, (cpuset_t *)&loader_mask);

  for (int yield_ms = 0; yield_ms <= 5; yield_ms += 5) {
    printf("work in %d ms by one busy thread pinned to a cpu, %s:\n  priority", RUN_MS,
           yield_ms ? "calling sched_yield every 5 ms" : "never yielding");
    for (size_t i = 0; i < sizeof(prios) / sizeof(prios[0]); i++) printf(" %5d", prios[i]);
    printf("\n");
    for (int cpu = 0; cpu < 16; cpu++) {
      if (!((loader_mask >> cpu) & 1)) continue;
      printf("  cpu %-5d", cpu);
      for (size_t i = 0; i < sizeof(prios) / sizeof(prios[0]); i++) {
        struct run r = {.mask = 1ull << cpu, .priority = prios[i], .yield_ms = yield_ms};
        pthread_t tid;
        pthread_create(&tid, NULL, spin, &r);
        pthread_join(tid, NULL);
        if (r.error)
          printf("   err");
        else
          printf(" %5llu", (unsigned long long)r.chunks);
        fflush(stdout);
      }
      printf("\n");
    }
  }
  /* What does it cost a thread just above the step to pause now and then,
     so that what runs below it gets a turn? */
  {
    static const int pauses[] = {0, 100, 50, 20, 10};
    printf("priority 749, sleeping 1 ms every N ms (work, and how long a sleep really took):\n");
    printf("  N        ");
    for (size_t i = 0; i < sizeof(pauses) / sizeof(pauses[0]); i++) printf("  %12d", pauses[i]);
    printf("\n");
    for (int cpu = 0; cpu < 16; cpu++) {
      if (!((loader_mask >> cpu) & 1)) continue;
      printf("  cpu %-5d", cpu);
      for (size_t i = 0; i < sizeof(pauses) / sizeof(pauses[0]); i++) {
        struct run r = {.mask = 1ull << cpu, .priority = 749, .pause_ms = pauses[i]};
        pthread_t tid;
        pthread_create(&tid, NULL, spin, &r);
        pthread_join(tid, NULL);
        printf("  %5llu %4.1fms", (unsigned long long)r.chunks,
               r.pauses ? r.slept_us / 1000.0 / r.pauses : 0.0);
        fflush(stdout);
      }
      printf("\n");
    }
  }

  /* Where exactly is the step? */
  {
    int cpu = __builtin_ctzll(loader_mask);
    printf("the same on cpu %d, priority by priority (never yielding):\n ", cpu);
    for (int prio = 728; prio <= 752; prio++) {
      struct run r = {.mask = 1ull << cpu, .priority = prio};
      pthread_t tid;
      pthread_create(&tid, NULL, spin, &r);
      pthread_join(tid, NULL);
      printf(" %d:%llu", prio, (unsigned long long)r.chunks);
      fflush(stdout);
    }
    printf("\n");
  }

  printf("== done ==\n");
  return 0;
}
