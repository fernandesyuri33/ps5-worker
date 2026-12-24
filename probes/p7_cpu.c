/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 7: how many cores does a payload process really get?
   Prints the process's CPU affinity, measures how throughput scales with
   1 to 16 busy threads, then asks for all 16 CPUs and measures again.
   Changes only this probe's own affinity. */

#include <sys/param.h>
#include <sys/cpuset.h>

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SPIN_MS 400
#define MAX_THREADS 16

int sceKernelGetCurrentCpu(void);

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct worker {
  int64_t deadline;
  uint64_t iterations;
  int cpu_seen;
};

static void *spin(void *arg) {
  struct worker *w = arg;
  volatile double x = 1.0;
  uint64_t n = 0;

  while (now_ms() < w->deadline) {
    for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    n++;
  }
  w->iterations = n;
  w->cpu_seen = sceKernelGetCurrentCpu();
  return NULL;
}

static uint64_t measure(int nthreads, char *cpus, size_t cpus_len) {
  pthread_t tids[MAX_THREADS];
  struct worker w[MAX_THREADS];
  uint64_t total = 0;
  int64_t deadline = now_ms() + SPIN_MS;
  size_t off = 0;

  for (int i = 0; i < nthreads; i++) {
    w[i].deadline = deadline;
    w[i].iterations = 0;
    pthread_create(&tids[i], NULL, spin, &w[i]);
  }
  for (int i = 0; i < nthreads; i++) {
    pthread_join(tids[i], NULL);
    total += w[i].iterations;
    if (off < cpus_len)
      off += snprintf(cpus + off, cpus_len - off, "%s%d", i ? "," : "", w[i].cpu_seen);
  }
  return total;
}

/* The console's kernel accepts only one size for the CPU mask, and it is
   not the one in the SDK's headers, so try the plausible ones. */
static size_t g_mask_size;

static int get_mask(cpulevel_t level, cpuwhich_t which, uint64_t *mask) {
  static const size_t sizes[] = {8, 16, 32, 64};
  uint64_t buf[8];

  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
    memset(buf, 0, sizeof(buf));
    if (!cpuset_getaffinity(level, which, -1, sizes[i], (cpuset_t *)buf)) {
      g_mask_size = sizes[i];
      *mask = buf[0];
      return 0;
    }
  }
  return -1;
}

static void print_set(const char *label, cpulevel_t level, cpuwhich_t which) {
  uint64_t mask = 0;

  if (get_mask(level, which, &mask)) {
    printf("%-22s error: %s\n", label, strerror(errno));
    return;
  }
  printf("%-22s", label);
  for (int i = 0; i < 16; i++) printf("%c", (mask >> i) & 1 ? '1' : '.');
  printf("  (cpu 0 on the left; mask size %zu bytes)\n", g_mask_size);
}

static void scaling(const char *title) {
  static const int counts[] = {1, 2, 4, 8, 16};
  uint64_t base = 0;

  printf("%s\n", title);
  measure(1, (char[8]){0}, 8); /* warm-up: the CPU idles at a low clock */
  for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
    char cpus[128] = "";
    uint64_t total = measure(counts[i], cpus, sizeof(cpus));
    if (!base) base = total ? total : 1;
    printf("  %2d threads: %7llu units (%5.2fx)   last cpu of each: %s\n",
           counts[i], (unsigned long long)total, (double)total / base, cpus);
    fflush(stdout);
  }
}

int main(void) {
  uint64_t all[8] = {0xffff};
  int rc;

  printf("== p7_cpu ==\n");
  print_set("process affinity:", CPU_LEVEL_WHICH, CPU_WHICH_PID);
  print_set("process cpuset:", CPU_LEVEL_CPUSET, CPU_WHICH_PID);
  print_set("root cpuset:", CPU_LEVEL_ROOT, CPU_WHICH_PID);
  fflush(stdout);

  scaling("throughput with the affinity the loader gave us:");

  rc = g_mask_size ? cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1,
                                        g_mask_size, (cpuset_t *)all)
                   : -1;
  printf("asking for all 16 cpus: %s\n", rc ? strerror(errno) : "ok");

  if (rc) {
    /* The process sits in a restricted cpuset. Ask to join the root one. */
    cpusetid_t root_id = -1, own_id = -1;
    int r1 = cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root_id);
    int r2 = cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &own_id);
    printf("cpuset ids: root=%d (%s), own=%d (%s)\n", root_id,
           r1 ? strerror(errno) : "ok", own_id, r2 ? strerror(errno) : "ok");
    if (!r1) {
      rc = cpuset_setid(CPU_WHICH_PID, -1, root_id);
      printf("joining the root cpuset: %s\n", rc ? strerror(errno) : "ok");
      /* Joining is enough: the process then inherits the root set's mask. */
    }
  }
  print_set("process affinity now:", CPU_LEVEL_WHICH, CPU_WHICH_PID);
  fflush(stdout);
  if (!rc) scaling("throughput after widening:");

  printf("== done ==\n");
  return 0;
}
