/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 19: where could a program be executed from?
   Probe 18's execve was refused with EACCES. Two ordinary causes come
   before any console-specific one: the file had no execute permission,
   or its filesystem is mounted noexec. This probe lists the mount points
   with their read-only, noexec and nosuid flags, and the permission bits
   of the file probe 18 used. Read-only. */

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TARGET "/data/ps5-worker/job_exit7.elf"

int main(void) {
  struct statfs *buf = NULL;
  struct stat st;
  int n, i, sandbox = 0, sandbox_noexec = 0;

  setvbuf(stdout, NULL, _IONBF, 0);
  if (stat(TARGET, &st))
    printf("%s: %s\n", TARGET, strerror(errno));
  else
    printf("%s: mode %o, uid %d, gid %d\n", TARGET, (unsigned)(st.st_mode & 07777), (int)st.st_uid,
           (int)st.st_gid);

  n = getmntinfo(&buf, MNT_NOWAIT);
  if (n < 0) {
    printf("getmntinfo: %s\n", strerror(errno));
    return 1;
  }
  printf("%d mount points; those under /mnt/sandbox/ (one set per running app) are counted, not listed:\n",
         n);
  for (i = 0; i < n; i++) {
    if (!strncmp(buf[i].f_mntonname, "/mnt/sandbox/", 13)) {
      sandbox++;
      if (buf[i].f_flags & MNT_NOEXEC) sandbox_noexec++;
      continue;
    }
    printf("  %-28s %-10s%s%s%s  flags=0x%llx  from %s\n", buf[i].f_mntonname, buf[i].f_fstypename,
           buf[i].f_flags & MNT_RDONLY ? " read-only" : "", buf[i].f_flags & MNT_NOEXEC ? " noexec" : "",
           buf[i].f_flags & MNT_NOSUID ? " nosuid" : "", (unsigned long long)buf[i].f_flags,
           buf[i].f_mntfromname);
  }
  printf("  under /mnt/sandbox/: %d, of which %d noexec\n", sandbox, sandbox_noexec);
  printf("done\n");
  return 0;
}
