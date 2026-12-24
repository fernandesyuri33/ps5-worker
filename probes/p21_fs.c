/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 21: what the writable file systems allow, and the process limits.
   libuv's own tests showed that symbolic links, hard links and setting a
   file's times are refused in /data/. A Node.js project tree depends on
   the first two (pnpm lays node_modules out with them), so this asks each
   writable file system in turn. It works only inside a directory it
   creates and removes, with files of a few kilobytes. */

#include <sys/param.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Some of the SDK's functions hand back the error number itself instead of
   -1 with errno set (probe 22), so a positive value is read as that. */
static void say(const char *what, int failed) {
  if (failed > 0)
    printf("    %-34s FAILED %s (returned %d)\n", what, strerror(failed), failed);
  else if (failed)
    printf("    %-34s FAILED %s (errno %d)\n", what, strerror(errno), errno);
  else
    printf("    %-34s ok\n", what);
}

static void limit(const char *name, int which) {
  struct rlimit rl;
  if (getrlimit(which, &rl)) {
    printf("  %-14s FAILED %s\n", name, strerror(errno));
    return;
  }
  printf("  %-14s soft %lld, hard %lld\n", name, (long long)rl.rlim_cur, (long long)rl.rlim_max);
}

static void probe_dir(const char *base) {
  char dir[256], a[512], b[512], buf[4096];
  struct statfs sf;
  struct stat st;
  struct timeval tv[2];
  struct sockaddr_un sun;
  struct flock fl;
  void *map;
  int fd, s, n;

  printf("%s\n", base);
  if (statfs(base, &sf)) {
    printf("    statfs FAILED %s (errno %d)\n", strerror(errno), errno);
    return;
  }
  printf("    file system %s, block %lu, free %llu MiB\n", sf.f_fstypename, (unsigned long)sf.f_bsize,
         (unsigned long long)sf.f_bavail * sf.f_bsize >> 20);

  snprintf(dir, sizeof(dir), "%s/p21.tmp", base);
  if (mkdir(dir, 0755) && errno != EEXIST) {
    say("mkdir", 1);
    return;
  }
  say("mkdir", 0);

  snprintf(a, sizeof(a), "%s/file", dir);
  fd = open(a, O_RDWR | O_CREAT | O_TRUNC, 0644);
  say("create a file", fd < 0);
  if (fd < 0) {
    rmdir(dir);
    return;
  }
  memset(buf, 'x', sizeof(buf));
  say("write 4 KiB", write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf));
  say("fsync", fsync(fd));

  snprintf(b, sizeof(b), "%s/symlink", dir);
  n = symlink("file", b);
  say("symbolic link", n);
  if (!n) {
    n = (int)readlink(b, buf, sizeof(buf));
    say("  read it back", n != 4);
    say("  open through it", access(b, R_OK));
    unlink(b);
  }

  snprintf(b, sizeof(b), "%s/hardlink", dir);
  n = link(a, b);
  say("hard link", n);
  if (!n) unlink(b);

  tv[0].tv_sec = 1000000000; /* access time */
  tv[1].tv_sec = 1100000000; /* modification time */
  tv[0].tv_usec = tv[1].tv_usec = 0;
  n = utimes(a, tv);
  say("set file times by path", n);
  if (!n && !stat(a, &st))
    printf("      asked for access %lld, modification %lld; got %lld, %lld\n",
           (long long)tv[0].tv_sec, (long long)tv[1].tv_sec,
           (long long)st.st_atime, (long long)st.st_mtime);
  tv[0].tv_sec = 1200000000;
  tv[1].tv_sec = 1300000000;
  n = futimes(fd, tv);
  say("set file times by descriptor", n);
  if (!n && !fstat(fd, &st))
    printf("      asked for access %lld, modification %lld; got %lld, %lld\n",
           (long long)tv[0].tv_sec, (long long)tv[1].tv_sec,
           (long long)st.st_atime, (long long)st.st_mtime);

  n = chmod(a, 0755);
  say("chmod 755", n);
  if (!stat(a, &st)) printf("      mode now %o, uid %d, gid %d\n", st.st_mode & 0777, (int)st.st_uid, (int)st.st_gid);
  say("chown to the same owner", chown(a, (uid_t)-1, (gid_t)-1));

  memset(&fl, 0, sizeof(fl));
  fl.l_type = F_WRLCK;
  fl.l_whence = SEEK_SET;
  say("flock", flock(fd, LOCK_EX | LOCK_NB));
  flock(fd, LOCK_UN); /* the two kinds of lock exclude each other */
  say("fcntl record lock", fcntl(fd, F_SETLK, &fl));

  map = mmap(NULL, sizeof(buf), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  say("map the file shared", map == MAP_FAILED);
  if (map != MAP_FAILED) {
    ((char *)map)[0] = 'y';
    say("  msync", msync(map, sizeof(buf), MS_SYNC));
    munmap(map, sizeof(buf));
  }
  say("ftruncate to 1 MiB", ftruncate(fd, 1 << 20));
  close(fd);

  snprintf(b, sizeof(b), "%s/renamed", dir);
  say("rename", rename(a, b));

  snprintf(a, sizeof(a), "%s/RENAMED", dir);
  printf("    %-34s %s\n", "file names", stat(a, &st) ? "case-sensitive" : "NOT case-sensitive");
  unlink(b);

  snprintf(a, sizeof(a), "%s/%0200d.txt", dir, 7);
  fd = open(a, O_RDWR | O_CREAT, 0644);
  say("file name of 204 characters", fd < 0);
  if (fd >= 0) {
    close(fd);
    unlink(a);
  }

  snprintf(a, sizeof(a), "%s/fifo", dir);
  n = mkfifo(a, 0644);
  say("named pipe (mkfifo)", n);
  if (!n) unlink(a);

  s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s >= 0) {
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/sock", dir);
    n = bind(s, (struct sockaddr *)&sun, sizeof(sun));
    say("Unix socket bound to a path", n);
    close(s);
    if (!n) unlink(sun.sun_path);
  }

  snprintf(a, sizeof(a), "%s/sub", dir);
  n = mkdir(a, 0755);
  say("directory inside", n);
  if (!n) say("  remove it", rmdir(a));

  say("remove the probe directory", rmdir(dir));
}

int main(void) {
  static const char *dirs[] = {"/data/ps5-worker", "/system_tmp", "/mnt"};
  struct rlimit rl;
  int i, open_fds = 0;

  setvbuf(stdout, NULL, _IONBF, 0);
  puts("process limits");
  limit("open files", RLIMIT_NOFILE);
  limit("processes", RLIMIT_NPROC);
  limit("stack bytes", RLIMIT_STACK);
  limit("data bytes", RLIMIT_DATA);
  limit("address space", RLIMIT_AS);
  if (!getrlimit(RLIMIT_NOFILE, &rl)) {
    for (i = 0; i < 4096 && i < (long long)rl.rlim_cur; i++)
      if (fcntl(i, F_GETFD) != -1) open_fds++;
    printf("  descriptors open at start: %d (looked at the first %d)\n", open_fds, i);
  }
  printf("  uid %d, euid %d, HOME %s, cwd ", (int)getuid(), (int)geteuid(), getenv("HOME") ? getenv("HOME") : "(unset)");
  {
    char cwd[256];
    puts(getcwd(cwd, sizeof(cwd)) ? cwd : "(unknown)");
  }

  for (i = 0; i < (int)(sizeof(dirs) / sizeof(dirs[0])); i++) probe_dir(dirs[i]);
  puts("done");
  return 0;
}
