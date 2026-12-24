/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 5: which load and memory figures the console lets a payload read.
   Read-only sysctls and documented libkernel getters. */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/resource.h>

size_t sceKernelGetDirectMemorySize(void);
int sceKernelAvailableDirectMemorySize(off_t, off_t, size_t, off_t *, size_t *);
int sceKernelAvailableFlexibleMemorySize(size_t *);
int sceKernelConfiguredFlexibleMemorySize(size_t *);

static void try_sysctl(const char *name) {
  uint8_t buf[256] = {0};
  size_t len = sizeof(buf);
  if (sysctlbyname(name, buf, &len, 0, 0)) {
    printf("%-28s error: %s\n", name, strerror(errno));
    return;
  }
  printf("%-28s len %zu:", name, len);
  if (len == 4) printf(" %u", *(uint32_t *)buf);
  else if (len % 8 == 0 && len <= 80)
    for (size_t i = 0; i < len; i += 8) printf(" %llu", (unsigned long long)*(uint64_t *)(buf + i));
  else
    for (size_t i = 0; i < len && i < 32; i++) printf(" %02x", buf[i]);
  printf("\n");
}

int main(void) {
  static const char *names[] = {
      "vm.loadavg", "kern.cp_time", "kern.cp_times", "kern.boottime",
      "vm.stats.vm.v_free_count", "vm.stats.vm.v_page_count",
      "vm.stats.vm.v_active_count", "vm.stats.vm.v_inactive_count",
      "vm.stats.vm.v_wire_count", "hw.physmem", "hw.realmem", "hw.usermem",
      "hw.availpages", "vm.kmem_size", "vm.vmtotal", "kern.ccpu",
      "kern.openfiles", "kern.proc.pid.1", "hw.pagesize",
  };
  double la[3];
  size_t sz = 0;
  off_t start = 0;
  int rc;
  struct rusage ru;

  printf("== p5_sysinfo ==\n");
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) try_sysctl(names[i]);
  fflush(stdout);

  rc = getloadavg(la, 3);
  printf("getloadavg rc=%d errno=%s\n", rc, rc < 0 ? strerror(errno) : "-");

  printf("sceKernelGetDirectMemorySize: %zu\n", sceKernelGetDirectMemorySize());
  fflush(stdout);
  rc = sceKernelAvailableFlexibleMemorySize(&sz);
  printf("sceKernelAvailableFlexibleMemorySize rc=0x%x size=%zu\n", rc, sz);
  fflush(stdout);
  sz = 0;
  rc = sceKernelConfiguredFlexibleMemorySize(&sz);
  printf("sceKernelConfiguredFlexibleMemorySize rc=0x%x size=%zu\n", rc, sz);
  fflush(stdout);
  sz = 0;
  rc = sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 0, &start, &sz);
  printf("sceKernelAvailableDirectMemorySize rc=0x%x start=%lld size=%zu\n", rc, (long long)start, sz);
  fflush(stdout);

  if (!getrusage(RUSAGE_SELF, &ru))
    printf("getrusage: maxrss=%ld utime=%ld.%06ld\n", ru.ru_maxrss, (long)ru.ru_utime.tv_sec, (long)ru.ru_utime.tv_usec);
  else
    printf("getrusage error: %s\n", strerror(errno));

  /* how much can one job malloc? stop at 4 GiB */
  {
    size_t step = 256u << 20, total = 0;
    void *blocks[16];
    int n = 0;
    while (n < 16) {
      void *p = malloc(step);
      if (!p) break;
      memset(p, 1, step);
      blocks[n++] = p;
      total += step;
    }
    printf("malloc+touch: %zu MiB before failure/limit\n", total >> 20);
    while (n) free(blocks[--n]);
  }

  printf("== done ==\n");
  return 0;
}
