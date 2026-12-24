/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 22: do the file functions report failure the usual way?
   In libuv's tests, symlink() and utimensat() came back with a positive
   number instead of -1, which a caller reads as success. This calls each
   file function a runtime uses on a path that does not exist, where the
   usual answer is -1 with errno ENOENT, and prints what came back. It
   creates nothing: every path is under a directory that is not there. */

#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MISSING "/data/ps5-worker/p22-not-there/x"
#define MISSING2 "/data/ps5-worker/p22-not-there/y"

static int odd;

static void show(const char *name, long ret) {
  int usual = ret == -1 && errno == ENOENT;
  if (!usual) odd++;
  printf("  %-12s returned %ld, errno %d (%s)%s\n", name, ret, errno, errno ? strerror(errno) : "unset",
         usual ? "" : "   <-- not the usual -1 / ENOENT");
}

#define TRY(name, call) \
  do {                  \
    errno = 0;          \
    show(name, (long)(call)); \
  } while (0)

int main(void) {
  struct stat st;
  struct statfs sf;
  struct timeval tv[2] = {{1000000000, 0}, {1000000000, 0}};
  struct timespec ts[2] = {{1000000000, 0}, {1000000000, 0}};
  char buf[256];
  char tmpl[] = "/data/ps5-worker/p22-not-there/tXXXXXX";
  char tmpl2[] = "/data/ps5-worker/p22-not-there/dXXXXXX";

  setvbuf(stdout, NULL, _IONBF, 0);
  puts("each call on a path whose directory does not exist:");
  TRY("open", open(MISSING, O_RDONLY));
  TRY("open O_CREAT", open(MISSING, O_RDWR | O_CREAT, 0644));
  TRY("stat", stat(MISSING, &st));
  TRY("lstat", lstat(MISSING, &st));
  TRY("access", access(MISSING, R_OK));
  TRY("chmod", chmod(MISSING, 0644));
  TRY("chown", chown(MISSING, (uid_t)-1, (gid_t)-1));
  TRY("lchown", lchown(MISSING, (uid_t)-1, (gid_t)-1));
  TRY("mkdir", mkdir(MISSING, 0755));
  TRY("rmdir", rmdir(MISSING));
  TRY("unlink", unlink(MISSING));
  TRY("rename", rename(MISSING, MISSING2));
  TRY("link", link(MISSING, MISSING2));
  TRY("symlink", symlink("target", MISSING));
  TRY("readlink", readlink(MISSING, buf, sizeof(buf)));
  TRY("realpath", realpath(MISSING, buf) ? 0 : -1);
  TRY("truncate", truncate(MISSING, 0));
  TRY("utimes", utimes(MISSING, tv));
  TRY("lutimes", lutimes(MISSING, tv));
  TRY("utimensat", utimensat(AT_FDCWD, MISSING, ts, 0));
  TRY("statfs", statfs(MISSING, &sf));
  TRY("mkfifo", mkfifo(MISSING, 0644));
  TRY("mkstemp", mkstemp(tmpl));
  TRY("mkdtemp", mkdtemp(tmpl2) ? 0 : -1);
  TRY("opendir", opendir(MISSING) ? 0 : -1);
  TRY("chdir", chdir(MISSING));
  TRY("openat", openat(AT_FDCWD, MISSING, O_RDONLY));
  TRY("fstatat", fstatat(AT_FDCWD, MISSING, &st, 0));
  TRY("unlinkat", unlinkat(AT_FDCWD, MISSING, 0));
  TRY("mkdirat", mkdirat(AT_FDCWD, MISSING, 0755));
  TRY("renameat", renameat(AT_FDCWD, MISSING, AT_FDCWD, MISSING2));

  puts("each call on a descriptor that is not open (usual: -1 / EBADF):");
#define TRYB(name, call)                                                              \
  do {                                                                                \
    long r_;                                                                          \
    errno = 0;                                                                        \
    r_ = (long)(call);                                                                \
    if (!(r_ == -1 && errno == EBADF)) odd++;                                         \
    printf("  %-12s returned %ld, errno %d (%s)%s\n", name, r_, errno, errno ? strerror(errno) : "unset", \
           r_ == -1 && errno == EBADF ? "" : "   <-- not the usual -1 / EBADF");       \
  } while (0)
  TRYB("fstat", fstat(999, &st));
  TRYB("fsync", fsync(999));
  TRYB("fdatasync", fdatasync(999));
  TRYB("ftruncate", ftruncate(999, 0));
  TRYB("fchmod", fchmod(999, 0644));
  TRYB("fchown", fchown(999, (uid_t)-1, (gid_t)-1));
  TRYB("futimes", futimes(999, tv));
  TRYB("futimens", futimens(999, ts));
  TRYB("read", read(999, buf, 1));
  TRYB("write", write(999, buf, 1));
  TRYB("pread", pread(999, buf, 1, 0));
  TRYB("pwrite", pwrite(999, buf, 1, 0));
  TRYB("lseek", lseek(999, 0, SEEK_SET));
  TRYB("close", close(999));
  TRYB("dup", dup(999));
  TRYB("fcntl", fcntl(999, F_GETFD));

  printf("%d of the calls did not answer the usual way\ndone\n", odd);
  return 0;
}
