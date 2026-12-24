// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Yuri Fernandes
//
// p27_malloc: how fast is the console's C allocator, alone and when
// several threads use it at once?
//
// Node on the console spent 8 s on work that takes 0.4 s on the PC, and
// 58 s with four threads (ps5-node-port, tests/node/thread-scaling.js).
// That work was buffers of 8 KiB from malloc(). This probe takes Node out
// of the picture: the same allocations from plain C, timed.
//
// Each line is one pattern at one size, run by 1, 2 and 4 threads at the
// same time. The number is microseconds per allocation in the slowest
// thread.
//   pair   malloc, write one byte, free, repeated
//   batch  malloc 500 blocks, then free the 500, repeated (what Node did)
//   fill   as pair, but writes the whole block
// The last lines time mmap + one write + munmap from one thread, to see
// what a trip to the kernel for fresh memory costs here.
//
// Plain allocation only: nothing here touches other processes, signals or
// priorities, and no thread holds more than 32 MiB.

#include <sys/mman.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { kMaxThreads = 4, kBatch = 500 };

typedef enum { kPair, kBatchPattern, kFill } Pattern;

typedef struct {
  Pattern pattern;
  size_t size;
  int count;
  double micros_each;
  int failed;
} Job;

static pthread_barrier_t gate;

/* Every block is shown to the compiler as used, so that it cannot drop a
   malloc and free that it sees side by side. */
static void *volatile seen;

static double now_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void *run(void *arg) {
  Job *job = arg;
  void *held[kBatch];

  pthread_barrier_wait(&gate);
  double start = now_us();
  if (job->pattern == kBatchPattern) {
    for (int done = 0; done < job->count; done += kBatch) {
      for (int i = 0; i < kBatch; i++) {
        held[i] = malloc(job->size);
        if (held[i] == NULL) {
          job->failed++;
        } else {
          *(char *)held[i] = 1;
          seen = held[i];
        }
      }
      for (int i = 0; i < kBatch; i++) free(held[i]);
    }
  } else {
    for (int i = 0; i < job->count; i++) {
      char *p = malloc(job->size);
      if (p == NULL) {
        job->failed++;
        continue;
      }
      if (job->pattern == kFill) {
        memset(p, 1, job->size);
      } else {
        p[0] = 1;
      }
      seen = p;
      free(p);
    }
  }
  job->micros_each = (now_us() - start) / job->count;
  return NULL;
}

static void measure(const char *name, Pattern pattern, size_t size, int count) {
  static const int kThreads[] = {1, 2, 4};

  printf("%-5s %8zu bytes x %6d:", name, size, count);
  for (int t = 0; t < 3; t++) {
    int threads = kThreads[t];
    pthread_t ids[kMaxThreads];
    Job jobs[kMaxThreads];
    double worst = 0;
    int failed = 0;

    pthread_barrier_init(&gate, NULL, threads);
    for (int i = 0; i < threads; i++) {
      jobs[i] = (Job){pattern, size, count, 0, 0};
      pthread_create(&ids[i], NULL, run, &jobs[i]);
    }
    for (int i = 0; i < threads; i++) {
      pthread_join(ids[i], NULL);
      if (jobs[i].micros_each > worst) worst = jobs[i].micros_each;
      failed += jobs[i].failed;
    }
    pthread_barrier_destroy(&gate);
    printf("  %d thr %8.2f us", threads, worst);
    if (failed) printf(" (%d failed)", failed);
  }
  printf("\n");
  fflush(stdout);
}

static void measure_mmap(size_t size, int count) {
  int failed = 0;
  double start = now_us();

  for (int i = 0; i < count; i++) {
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                   -1, 0);
    if (p == MAP_FAILED) {
      failed++;
      continue;
    }
    p[0] = 1;
    munmap(p, size);
  }
  printf("mmap  %8zu bytes x %6d:  1 thr %8.2f us%s\n", size, count,
         (now_us() - start) / count, failed ? " (some failed)" : "");
}

int main(void) {
  measure("pair", kPair, 64, 50000);
  measure("pair", kPair, 1024, 50000);
  measure("pair", kPair, 8192, 20000);
  measure("pair", kPair, 65536, 5000);
  measure("pair", kPair, 1 << 20, 1000);
  measure("batch", kBatchPattern, 64, 50000);
  measure("batch", kBatchPattern, 8192, 20000);
  measure("batch", kBatchPattern, 65536, 5000);
  measure("fill", kFill, 8192, 20000);
  measure("fill", kFill, 65536, 5000);
  measure_mmap(8192, 1000);
  measure_mmap(65536, 1000);
  measure_mmap(1 << 20, 1000);
  printf("done\n");
  return 0;
}
