/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 12: can a payload see which sockets another process holds?
   The daemon takes "the one new child of the loader" for its ELF job. To
   be sure instead of assuming, it could check that the process holds the
   other end of the daemon's own connection to the loader. This probe lists
   the open sockets, with their addresses, of itself and of the other
   payloads. Read-only. */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int port_of(const struct sockaddr_storage *ss) {
  if (ss->ss_family == AF_INET) return ntohs(((const struct sockaddr_in *)ss)->sin_port);
  if (ss->ss_family == AF_INET6) return ntohs(((const struct sockaddr_in6 *)ss)->sin6_port);
  return -1;
}

static void list_sockets(pid_t pid, const char *who) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_FILEDESC, pid};
  size_t size = 0;
  char *buf, *p;
  int files = 0, sockets = 0;

  printf("%s (pid %d):\n", who, pid);
  if (sysctl(mib, 4, NULL, &size, NULL, 0)) {
    int old[4] = {CTL_KERN, KERN_PROC, KERN_PROC_OFILEDESC, pid};
    size_t old_size = 0;
    printf("  kern.proc.filedesc: %s\n", strerror(errno));
    if (sysctl(old, 4, NULL, &old_size, NULL, 0))
      printf("  kern.proc.ofiledesc (the old format): %s\n", strerror(errno));
    else
      printf("  kern.proc.ofiledesc (the old format): answers, %zu bytes\n", old_size);
    return;
  }
  size += size / 2 + 4096;
  buf = malloc(size);
  if (sysctl(mib, 4, buf, &size, NULL, 0)) {
    printf("  kern.proc.filedesc: %s\n", strerror(errno));
    free(buf);
    return;
  }
  for (p = buf; p < buf + size;) {
    struct kinfo_file *kf = (struct kinfo_file *)p;
    if (kf->kf_structsize <= 0) break;
    p += kf->kf_structsize;
    files++;
    if (kf->kf_type != KF_TYPE_SOCKET) continue;
    sockets++;
    if (kf->kf_sock_domain == AF_INET || kf->kf_sock_domain == AF_INET6)
      printf("  fd %-3d family %d type %d  local port %-5d peer port %d\n", kf->kf_fd,
             kf->kf_sock_domain, kf->kf_sock_type, port_of(&kf->kf_sa_local),
             port_of(&kf->kf_sa_peer));
  }
  printf("  %d descriptors, %d of them sockets (record size %d)\n", files, sockets,
         files ? ((struct kinfo_file *)buf)->kf_structsize : 0);
  free(buf);
}

int main(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  struct sockaddr_in a = {0};
  socklen_t alen = sizeof(a);
  size_t size = 0;
  char *buf, *p;
  pid_t parent = getppid();
  int l, c, s;

  printf("== p12_fds ==\n");

  /* A connection we know both ends of. */
  l = socket(AF_INET, SOCK_STREAM, 0);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind(l, (struct sockaddr *)&a, sizeof(a));
  listen(l, 1);
  getsockname(l, (struct sockaddr *)&a, &alen);
  c = socket(AF_INET, SOCK_STREAM, 0);
  connect(c, (struct sockaddr *)&a, sizeof(a));
  s = accept(l, NULL, NULL);
  printf("own test connection: listening fd %d on port %d, client fd %d, accepted fd %d\n", l,
         ntohs(a.sin_port), c, s);
  alen = sizeof(a);
  if (!getpeername(1, (struct sockaddr *)&a, &alen))
    printf("stdout (fd 1) is a socket whose peer, the sender of this ELF, has port %d\n",
           ntohs(a.sin_port));
  fflush(stdout);

  list_sockets(getpid(), "this probe");

  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return 1;
  size += size / 4 + 4096;
  buf = malloc(size);
  if (sysctl(mib, 4, buf, &size, NULL, 0)) return 1;
  for (p = buf; p < buf + size;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p;
    if (ki->ki_structsize <= 0) break;
    p += ki->ki_structsize;
    if (ki->ki_pid == getpid()) continue;
    if (ki->ki_ppid == parent || ki->ki_pid == parent) list_sockets(ki->ki_pid, ki->ki_comm);
  }
  printf("== done ==\n");
  return 0;
}
