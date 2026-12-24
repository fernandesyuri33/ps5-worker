/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Test job for measuring what a busy ELF job does to the rest (see
   probes/RESULTS.md) and target of probe 14: busy threads of native code. The
   number of threads and the seconds to run come from a file, "8 4" for 8
   threads and 4 seconds; without the file it is 5 threads, one for each
   CPU a payload starts on, for 4 seconds. Each thread reports its
   priority and how much work it got done. While it runs, its pid is in a
   second file, for probe 14. */

#include <sys/types.h>
#include <sys/rtprio.h>

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define CONFIG "/data/ps5-worker/test/spin.txt"
#define PIDFILE "/data/ps5-worker/test/spin.pid"
#define MAX_THREADS 64

static int g_seconds = 4;

struct spinner {
  pthread_t tid;
  int priority;
  unsigned long chunks;
};

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* The calling thread's priority, asked of the kernel: what libpthread
   answers is its own copy, which a change made from outside never
   reaches. */
static int my_priority(void) {
  struct rtprio rtp = {0};
  return rtprio_thread(RTP_LOOKUP, 0, &rtp) ? -1 : rtp.prio;
}

static void *spin(void *arg) {
  struct spinner *sp = arg;
  double end = now() + g_seconds;
  volatile double sink = 0;

  while (now() < end) {
    for (int i = 0; i < 20000; i++) sink += sqrt((double)i);
    sp->chunks++;
  }
  /* Read at the end, so that a change made from outside shows. */
  sp->priority = my_priority();
  return NULL;
}

int main(void) {
  static struct spinner sp[MAX_THREADS];
  unsigned long total = 0;
  int threads = 5;
  FILE *f = fopen(CONFIG, "r");

  if (f) {
    if (fscanf(f, "%d %d", &threads, &g_seconds) < 1) threads = 5;
    fclose(f);
  }
  if (threads < 1) threads = 1;
  if (threads > MAX_THREADS) threads = MAX_THREADS;
  if (g_seconds < 1) g_seconds = 1;
  printf("job_spin: pid %d, %d threads for %d s\n", getpid(), threads, g_seconds);
  fflush(stdout);
  if ((f = fopen(PIDFILE, "w"))) {
    fprintf(f, "%d\n", getpid());
    fclose(f);
  }
  for (int i = 0; i < threads; i++) pthread_create(&sp[i].tid, NULL, spin, &sp[i]);
  for (int i = 0; i < threads; i++) pthread_join(sp[i].tid, NULL);
  for (int i = 0; i < threads; i++) {
    printf("thread %d: priority %d, %lu chunks\n", i, sp[i].priority, sp[i].chunks);
    total += sp[i].chunks;
  }
  printf("main thread: priority %d\n", my_priority());
  printf("total %lu chunks\n", total);
  unlink(PIDFILE);
  return 0;
}
