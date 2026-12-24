/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 9: can a payload choose which CPUs its threads use?
   Probe 8 showed that CPUs 0 to 7 run at a quarter of the speed of CPUs 8
   to 15 and that a thread may only narrow its own mask to the loader's
   CPUs. This probe tries the process-wide ways (process mask, own CPU set)
   and measures throughput on CPUs 8 to 15 against all 16 if it can. Then
   it measures the mix that is always possible: the first few threads
   narrowed to the loader's CPUs, the others left on all 16.
   Changes only this probe's own scheduling. */

#include <sys/param.h>
#include <sys/cpuset.h>

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NCPU 16
#define MASK_SIZE sizeof(uint64_t)
#define UPPER 0xff00ull
#define ALL 0xffffull

int sceKernelGetCurrentCpu(void);

static int64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static const char *bits(uint64_t mask) {
  static char buf[4][NCPU + 1];
  static int slot;
  char *s = buf[slot++ & 3];
  for (int i = 0; i < NCPU; i++) s[i] = (mask >> i) & 1 ? '1' : '.';
  s[NCPU] = 0;
  return s;
}

static uint64_t get_mask(cpulevel_t level, cpuwhich_t which) {
  uint64_t mask = 0;
  if (cpuset_getaffinity(level, which, -1, MASK_SIZE, (cpuset_t *)&mask)) return 0;
  return mask;
}

static int set_mask(cpulevel_t level, cpuwhich_t which, uint64_t mask) {
  return cpuset_setaffinity(level, which, -1, MASK_SIZE, (cpuset_t *)&mask) ? errno : 0;
}

static void state(void) {
  cpusetid_t id = -1;
  cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &id);
  printf("    set id %d, set mask %s, process mask %s\n", id,
         bits(get_mask(CPU_LEVEL_CPUSET, CPU_WHICH_PID)),
         bits(get_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID)));
}

static int step(const char *what, int err) {
  printf("  %-44s %s\n", what, err ? strerror(err) : "ok");
  state();
  fflush(stdout);
  return err;
}

struct worker {
  uint64_t mask; /* 0: leave the thread's mask alone */
  int64_t deadline;
  uint64_t chunks;
  uint64_t on_lower; /* chunks done on cpus 0 to 7 */
};

static void *spin(void *arg) {
  struct worker *w = arg;
  volatile double x = 1.0;

  if (w->mask) set_mask(CPU_LEVEL_WHICH, CPU_WHICH_TID, w->mask);
  while (now_ns() < w->deadline) {
    for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    w->chunks++;
    if ((sceKernelGetCurrentCpu() & (NCPU - 1)) < 8) w->on_lower++;
  }
  return NULL;
}

/* Returns units/s for n busy threads, the first `narrowed` of them kept on
   `mask`; *slowest gets the slowest thread's rate. */
static uint64_t run_mixed(int n, int narrowed, uint64_t mask, int ms,
                          uint64_t *slowest, int *lower_pct) {
  static struct worker w[32];
  pthread_t tids[32];
  uint64_t total = 0, lower = 0, min = ~0ull;
  int64_t deadline = now_ns() + (int64_t)ms * 1000000;

  memset(w, 0, sizeof(w));
  for (int i = 0; i < n; i++) {
    w[i].mask = i < narrowed ? mask : 0;
    w[i].deadline = deadline;
    pthread_create(&tids[i], NULL, spin, &w[i]);
  }
  for (int i = 0; i < n; i++) {
    pthread_join(tids[i], NULL);
    total += w[i].chunks;
    lower += w[i].on_lower;
    if (w[i].chunks < min) min = w[i].chunks;
  }
  *slowest = min * 1000 / ms;
  *lower_pct = total ? (int)(lower * 100 / total) : 0;
  return total * 1000 / ms;
}

static uint64_t run(int n, int ms, uint64_t *slowest, int *lower_pct) {
  return run_mixed(n, 0, 0, ms, slowest, lower_pct);
}

/* Total units/s when the first k threads are narrowed to the loader's cpus. */
static void mixed_table(uint64_t loader_mask) {
  static const int counts[] = {1, 2, 3, 4, 5, 6, 8, 12, 16};
  static const int ks[] = {0, 2, 3, 4, 5};

  printf("first k threads narrowed to the loader's cpus, the others left alone\n");
  printf("(total units/s, and the slowest thread's in brackets):\n  threads");
  for (size_t j = 0; j < sizeof(ks) / sizeof(ks[0]); j++) printf("            k=%d", ks[j]);
  printf("\n");
  for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
    printf("  %7d", counts[i]);
    for (size_t j = 0; j < sizeof(ks) / sizeof(ks[0]); j++) {
      uint64_t slowest;
      int lower_pct;
      uint64_t total = run_mixed(counts[i], ks[j], loader_mask, 1000, &slowest, &lower_pct);
      printf("  %6llu [%5llu]", (unsigned long long)total, (unsigned long long)slowest);
      fflush(stdout);
    }
    printf("\n");
  }
}

static void table(const char *title) {
  static const int counts[] = {1, 2, 4, 6, 8, 10, 12, 16};

  printf("%s\n", title);
  printf("  threads   total units/s   slowest thread   work done on cpus 0-7\n");
  for (size_t i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) {
    uint64_t slowest;
    int lower_pct;
    uint64_t total = run(counts[i], 1200, &slowest, &lower_pct);
    printf("  %7d   %13llu   %14llu   %20d%%\n", counts[i],
           (unsigned long long)total, (unsigned long long)slowest, lower_pct);
    fflush(stdout);
  }
}

int main(void) {
  cpusetid_t root = -1, own = -1, loader_set = -1;
  uint64_t loader_mask;
  int upper_ok = 0, all_ok = 0;
  cpulevel_t level = CPU_LEVEL_WHICH;

  printf("== p9_cpuset ==\n");
  loader_mask = get_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID);
  cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &loader_set);
  printf("as started by the loader:\n");
  state();

  if (cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root) ||
      cpuset_setid(CPU_WHICH_PID, -1, root)) {
    printf("joining the root cpu set: %s\n== done ==\n", strerror(errno));
    return 1;
  }
  printf("after joining the root set:\n");
  state();

  printf("A. process mask, inside the root set:\n");
  upper_ok = !step("process mask = cpus 8-15", set_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID, UPPER));
  all_ok = !step("process mask = all 16", set_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID, ALL));
  if (upper_ok && all_ok)
    step("process mask = cpus 8-15, a second time",
         set_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID, UPPER));

  if (!(upper_ok && all_ok)) {
    printf("B. a CPU set of our own:\n");
    if (!step("create a set (cpuset)", cpuset(&own) ? errno : 0)) {
      level = CPU_LEVEL_CPUSET;
      upper_ok = !step("set mask = cpus 8-15", set_mask(level, CPU_WHICH_PID, UPPER));
      all_ok = !step("set mask = all 16", set_mask(level, CPU_WHICH_PID, ALL));
      if (upper_ok && all_ok)
        step("set mask = cpus 8-15, a second time", set_mask(level, CPU_WHICH_PID, UPPER));
    }
  }

  if (!upper_ok) {
    cpusetid_t now = -1;

    printf("no way found to keep the process on cpus 8-15\n");
    table("throughput as things stand:");
    mixed_table(loader_mask);

    /* Is joining the root set reversible? */
    cpuset_getid(CPU_LEVEL_CPUSET, CPU_WHICH_PID, -1, &now);
    printf("going back to the loader's set:\n");
    step("join the set the loader gave us", cpuset_setid(CPU_WHICH_PID, -1, loader_set) ? errno : 0);
    printf("== done ==\n");
    return 0;
  }

  if (get_mask(CPU_LEVEL_WHICH, CPU_WHICH_PID) != UPPER) set_mask(level, CPU_WHICH_PID, UPPER);
  table("throughput on cpus 8-15:");

  if (all_ok) {
    step("back to all 16", set_mask(level, CPU_WHICH_PID, ALL));
    table("throughput on all 16:");
    step("and to cpus 8-15 again", set_mask(level, CPU_WHICH_PID, UPPER));
  }

  printf("for reference, the loader's own cpus: %s\n", bits(loader_mask));
  printf("== done ==\n");
  return 0;
}
