/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 8: how fast is each CPU, and which CPU masks may a thread ask for?
   Joins the root CPU set, tries a list of thread affinity masks, then runs
   busy threads and attributes the work to the CPU each one was on.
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
#define MASK_SIZE sizeof(uint64_t) /* the only size the kernel accepts */

long sceKernelGetCpuFrequency(void);
int sceKernelGetCurrentCpu(void);

static int64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int set_thread_mask(uint64_t mask) {
  return cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, MASK_SIZE,
                            (cpuset_t *)&mask)
             ? errno
             : 0;
}

static uint64_t get_mask(cpuwhich_t which) {
  uint64_t mask = 0;
  if (cpuset_getaffinity(CPU_LEVEL_WHICH, which, -1, MASK_SIZE, (cpuset_t *)&mask))
    return 0;
  return mask;
}

static const char *bits(uint64_t mask) {
  static char buf[4][NCPU + 1];
  static int slot;
  char *s = buf[slot++ & 3];
  for (int i = 0; i < NCPU; i++) s[i] = (mask >> i) & 1 ? '1' : '.';
  s[NCPU] = 0;
  return s;
}

/* ---- which masks are allowed ---- */

static uint64_t g_loader_mask;

static void *try_masks(void *arg) {
  struct {
    const char *name;
    uint64_t mask;
  } tests[] = {
      {"the loader's cpus", g_loader_mask},
      {"all 16", 0xffff},
      {"cpu 9 only", 1u << 9},
      {"all 16 again", 0xffff},
      {"cpu 0 only", 1u << 0},
      {"cpus 0 and 9", (1u << 0) | (1u << 9)},
      {"cpus 0 to 7", 0x00ff},
      {"cpus 8 to 15", 0xff00},
      {"all but the loader's", 0xffff & ~g_loader_mask},
      {"all but cpu 9", 0xffff & ~(1u << 9)},
      {"the loader's plus cpu 0", g_loader_mask | 1},
      {"all 16 at the end", 0xffff},
  };

  (void)arg;
  printf("thread affinity masks (cpu 0 on the left):\n");
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
    int err = set_thread_mask(tests[i].mask);
    printf("  %-24s %s  %-24s now %s\n", tests[i].name, bits(tests[i].mask),
           err ? strerror(err) : "ok", bits(get_mask(CPU_WHICH_TID)));
  }
  fflush(stdout);
  return NULL;
}

/* ---- where the work gets done ---- */

struct worker {
  uint64_t mask; /* 0: leave the thread's mask alone */
  int64_t deadline;
  int pin_error;
  uint64_t chunks[NCPU];
  int64_t ns[NCPU];
};

static void *spin(void *arg) {
  struct worker *w = arg;
  volatile double x = 1.0;
  int64_t t0, t1;

  w->pin_error = w->mask ? set_thread_mask(w->mask) : 0;
  t0 = now_ns();
  while (t0 < w->deadline) {
    int cpu;
    for (int i = 0; i < 20000; i++) x = x * 1.0000001 + 0.5;
    cpu = sceKernelGetCurrentCpu() & (NCPU - 1);
    t1 = now_ns();
    w->chunks[cpu]++;
    w->ns[cpu] += t1 - t0;
    t0 = t1;
  }
  return NULL;
}

/* Runs n busy threads for ms milliseconds. masks[i] is thread i's mask, or
   masks is NULL to leave them all alone. */
static void run(const char *title, int n, const uint64_t *masks, int ms) {
  static struct worker w[NCPU];
  pthread_t tids[NCPU];
  uint64_t chunks[NCPU] = {0}, total = 0;
  int64_t ns[NCPU] = {0};
  int64_t deadline = now_ns() + (int64_t)ms * 1000000;
  int pin_errors = 0;

  memset(w, 0, sizeof(w));
  for (int i = 0; i < n; i++) {
    w[i].mask = masks ? masks[i] : 0;
    w[i].deadline = deadline;
    pthread_create(&tids[i], NULL, spin, &w[i]);
  }
  for (int i = 0; i < n; i++) {
    pthread_join(tids[i], NULL);
    if (w[i].pin_error) pin_errors++;
    for (int c = 0; c < NCPU; c++) {
      chunks[c] += w[i].chunks[c];
      ns[c] += w[i].ns[c];
      total += w[i].chunks[c];
    }
  }

  printf("%s: %llu units/s", title, (unsigned long long)(total * 1000 / ms));
  if (pin_errors) printf("  (%d threads could not set their mask)", pin_errors);
  printf("\n  units/s per busy thread on each cpu:");
  for (int c = 0; c < NCPU; c++) {
    if (ns[c] < 20 * 1000000)
      printf("     -");
    else
      printf(" %5llu", (unsigned long long)(chunks[c] * 1000000000ull / ns[c]));
  }
  printf("\n  busy threads on each cpu (avg):     ");
  for (int c = 0; c < NCPU; c++) printf(" %5.2f", (double)ns[c] / 1e6 / ms);
  printf("\n");
  fflush(stdout);
}

int main(void) {
  cpusetid_t root;
  uint64_t masks[NCPU];
  uint64_t rest;
  pthread_t tid;
  int nloader, i;

  printf("== p8_cpumap ==\n");
  g_loader_mask = get_mask(CPU_WHICH_PID);
  nloader = __builtin_popcountll(g_loader_mask);
  rest = 0xffff & ~g_loader_mask;
  printf("mask given by the loader: %s (%d cpus)\n", bits(g_loader_mask), nloader);
  printf("reported clock: %ld MHz\n", sceKernelGetCpuFrequency() / 1000000);

  run("before joining the root set, 1 thread", 1, NULL, 1500);
  for (i = 0; i < NCPU; i++) masks[i] = 0;
  run("before joining the root set, one thread per loader cpu", nloader, NULL, 1500);

  if (cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root) ||
      cpuset_setid(CPU_WHICH_PID, -1, root)) {
    printf("joining the root cpu set: %s\n", strerror(errno));
    printf("== done ==\n");
    return 1;
  }
  printf("joined the root set; process mask now %s\n", bits(get_mask(CPU_WHICH_PID)));

  pthread_create(&tid, NULL, try_masks, NULL);
  pthread_join(tid, NULL);

  run("root set, 1 thread, no mask", 1, NULL, 1500);
  run("root set, 2 threads, no mask", 2, NULL, 1500);
  run("root set, 4 threads, no mask", 4, NULL, 1500);
  run("root set, 8 threads, no mask", 8, NULL, 1500);
  run("root set, 16 threads, no mask", 16, NULL, 3000);
  run("root set, 16 threads, no mask, again", 16, NULL, 3000);

  for (i = 0; i < NCPU; i++) masks[i] = g_loader_mask;
  run("root set, 1 thread kept on the loader's cpus", 1, masks, 1500);
  run("root set, one thread per loader cpu, kept there", nloader, masks, 1500);

  for (i = 0; i < NCPU; i++) masks[i] = i < nloader ? g_loader_mask : rest;
  run("root set, 16 threads: loader's cpus full, the others on the rest", 16, masks, 3000);

  for (i = 0; i < NCPU; i++) masks[i] = rest;
  run("root set, 1 thread kept off the loader's cpus", 1, masks, 1500);
  run("root set, 11 threads kept off the loader's cpus", NCPU - nloader, masks, 3000);

  printf("reported clock at the end: %ld MHz\n", sceKernelGetCpuFrequency() / 1000000);
  printf("== done ==\n");
  return 0;
}
