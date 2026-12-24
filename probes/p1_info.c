/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 1: read-only facts about the environment the loader gives us.
   No kernel writes, no risky syscalls. */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/sysctl.h>

#include <ps5/kernel.h>

long sceKernelGetCpuFrequency(void);
int  sceKernelGetCpuTemperature(int *);
int  sceKernelGetSocSensorTemperature(int, int *);

static void sysctl_str(const char *name) {
  char buf[256] = {0};
  size_t len = sizeof(buf) - 1;
  if (sysctlbyname(name, buf, &len, 0, 0)) {
    printf("%-22s <error>\n", name);
  } else {
    printf("%-22s %s\n", name, buf);
  }
}

static void sysctl_num(const char *name) {
  uint64_t v = 0;
  size_t len = sizeof(v);
  if (sysctlbyname(name, &v, &len, 0, 0)) {
    printf("%-22s <error>\n", name);
  } else {
    printf("%-22s %llu (len %zu)\n", name, (unsigned long long)v, len);
  }
}

int main(int argc, char **argv) {
  int temp = 0;
  uint8_t caps[16] = {0};

  printf("== p1_info ==\n");
  printf("pid=%d ppid=%d uid=%d euid=%d\n", getpid(), getppid(), getuid(),
         geteuid());
  fflush(stdout);

  sysctl_str("kern.ostype");
  sysctl_str("kern.osrelease");
  sysctl_str("kern.version");
  sysctl_str("hw.machine");
  sysctl_str("hw.model");
  sysctl_num("hw.ncpu");
  sysctl_num("hw.physmem");
  sysctl_num("hw.usermem");
  sysctl_num("hw.pagesize");
  fflush(stdout);

  printf("cpu freq: %ld MHz\n", sceKernelGetCpuFrequency() / (1000 * 1000));
  if (!sceKernelGetCpuTemperature(&temp)) printf("cpu temp: %d C\n", temp);
  if (!sceKernelGetSocSensorTemperature(0, &temp))
    printf("soc temp: %d C\n", temp);
  fflush(stdout);

  printf("-- kernel primitives (read only) --\n");
  printf("fw version:       0x%08x\n", kernel_get_fw_version());
  printf("ktext base known: %s\n", KERNEL_ADDRESS_TEXT_BASE ? "yes" : "no");
  printf("kdata base known: %s\n", KERNEL_ADDRESS_DATA_BASE ? "yes" : "no");
  printf("allproc known:    %s\n", KERNEL_ADDRESS_ALLPROC ? "yes" : "no");
  fflush(stdout);

  if (KERNEL_ADDRESS_ALLPROC) {
    intptr_t proc = kernel_get_proc(getpid());
    printf("own proc found:   %s\n", proc ? "yes" : "no");
    fflush(stdout);
    if (proc) {
      printf("authid:           0x%016llx\n",
             (unsigned long long)kernel_get_ucred_authid(getpid()));
      if (!kernel_get_ucred_caps(getpid(), caps)) {
        printf("caps:             ");
        for (int i = 0; i < 16; i++) printf("%02x", caps[i]);
        printf("\n");
      }
    }
  }

  printf("== done ==\n");
  return 0;
}
