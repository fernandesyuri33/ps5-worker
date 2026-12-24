/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 23: what a process can learn about itself.
   libuv's tests showed four gaps: the memory a process uses, the load
   average, the host name and the user database. This reads each of them for
   this process only and prints what comes back. It changes nothing. */

#include <sys/param.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/user.h>

#include <errno.h>
#include <pwd.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
  size_t need = 0;
  size_t got;
  char *buf;
  struct kinfo_proc *ki;
  struct rusage ru;
  struct loadavg la;
  size_t la_size = sizeof(la);
  int la_mib[2] = {CTL_VM, VM_LOADAVG};
  double avg[3] = {-1, -1, -1};
  char host[256];
  struct passwd *pw;
  char *big;

  printf("process record (kern.proc.pid):\n");
  printf("  the kit's struct is %zu bytes; ki_rssize sits at byte %zu\n",
         sizeof(struct kinfo_proc), offsetof(struct kinfo_proc, ki_rssize));
  if (sysctl(mib, 4, NULL, &need, NULL, 0)) {
    printf("  size query failed: errno %d (%s)\n", errno, strerror(errno));
  } else {
    printf("  the kernel says it needs %zu bytes\n", need);
    got = need + need / 4 + 4096;
    buf = calloc(1, got);
    if (buf && sysctl(mib, 4, buf, &got, NULL, 0) == 0) {
      ki = (struct kinfo_proc *)buf;
      printf("  read %zu bytes; ki_structsize %d\n", got, ki->ki_structsize);
      printf("  ki_pid %d (getpid %d), ki_ppid %d (getppid %d)\n",
             (int)ki->ki_pid, (int)getpid(), (int)ki->ki_ppid, (int)getppid());
      printf("  ki_comm \"%.19s\"\n", ki->ki_comm);
      printf("  ki_rssize %ld pages = %ld KiB\n", (long)ki->ki_rssize,
             (long)ki->ki_rssize * getpagesize() / 1024);
      printf("  ki_size %lu KiB (virtual)\n",
             (unsigned long)ki->ki_size / 1024);
      printf("  ki_numthreads %d\n", (int)ki->ki_numthreads);

      /* Touch 64 MiB and read again: a field that is the memory in use
         grows by about that much. */
      big = malloc(64u << 20);
      if (big) {
        memset(big, 1, 64u << 20);
        got = need + need / 4 + 4096;
        if (sysctl(mib, 4, buf, &got, NULL, 0) == 0)
          printf("  after touching 64 MiB: ki_rssize %ld KiB, ki_size %lu KiB\n",
                 (long)ki->ki_rssize * getpagesize() / 1024,
                 (unsigned long)ki->ki_size / 1024);
        if (getrusage(RUSAGE_SELF, &ru) == 0)
          printf("  after touching 64 MiB: getrusage ru_maxrss %ld KiB\n",
                 (long)ru.ru_maxrss);
        free(big);
      }
    } else {
      printf("  read failed: errno %d (%s)\n", errno, strerror(errno));
    }
    free(buf);
  }

  printf("load average:\n");
  if (sysctl(la_mib, 2, &la, &la_size, NULL, 0))
    printf("  sysctl vm.loadavg failed: errno %d (%s)\n", errno,
           strerror(errno));
  else
    printf("  sysctl vm.loadavg: %u %u %u, scale %ld\n", la.ldavg[0],
           la.ldavg[1], la.ldavg[2], (long)la.fscale);
  printf("  getloadavg returned %d (%.2f %.2f %.2f)\n", getloadavg(avg, 3),
         avg[0], avg[1], avg[2]);

  printf("host name:\n");
  memset(host, 0, sizeof(host));
  if (gethostname(host, sizeof(host) - 1))
    printf("  gethostname failed: errno %d (%s)\n", errno, strerror(errno));
  else
    printf("  gethostname gave %zu characters\n", strlen(host));

  printf("user database:\n");
  errno = 0;
  pw = getpwuid(getuid());
  if (pw)
    printf("  getpwuid(%d): found, home \"%s\", shell \"%s\"\n", (int)getuid(),
           pw->pw_dir, pw->pw_shell);
  else
    printf("  getpwuid(%d): nothing, errno %d (%s)\n", (int)getuid(), errno,
           strerror(errno));

  printf("done\n");
  return 0;
}
