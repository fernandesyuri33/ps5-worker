/* SPDX-License-Identifier: MIT
   Copyright (C) 2026 Yuri Fernandes */

/* Functions Node and libc++ call that no system module gives a title. The
   payload SDK's C library has them as direct system calls, which a title
   must not make. Those with a plain equivalent are built from it; the others
   answer as a system without that feature would. */

#include <dirent.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/link_elf.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/filio.h>
#include <sys/uio.h>
#include <sys/time.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int refuse(int code) {
  errno = code;
  return -1;
}

/* openat() and unlinkat(): libc++ walks directories with them, which is how
   fs.rmSync(dir, {recursive: true}) works. The path of each directory opened
   here is kept, and names are joined to it. */

enum { kDirs = 64, kPath = 1024 };
static pthread_mutex_t dirs_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
  int fd;
  unsigned long used;
  char path[kPath];
} dirs[kDirs];
static unsigned long dirs_clock;

static int join(int dirfd, const char *name, char *out) {
  int n = -1;

  if (dirfd == AT_FDCWD || name[0] == '/') {
    n = snprintf(out, kPath, "%s", name);
  } else {
    pthread_mutex_lock(&dirs_lock);
    for (int i = 0; i < kDirs; i++) {
      if (dirs[i].used == 0 || dirs[i].fd != dirfd) continue;
      dirs[i].used = ++dirs_clock;
      n = snprintf(out, kPath, "%s/%s", dirs[i].path, name);
      break;
    }
    pthread_mutex_unlock(&dirs_lock);
    if (n < 0) return refuse(EBADF);
  }
  return n < kPath ? 0 : refuse(ENAMETOOLONG);
}

static void remember(int fd, const char *path) {
  int at = 0;

  pthread_mutex_lock(&dirs_lock);
  for (int i = 0; i < kDirs; i++) {
    if (dirs[i].used != 0 && dirs[i].fd == fd) {
      at = i;
      break;
    }
    if (dirs[i].used < dirs[at].used) at = i;
  }
  dirs[at].fd = fd;
  dirs[at].used = ++dirs_clock;
  snprintf(dirs[at].path, kPath, "%s", path);
  pthread_mutex_unlock(&dirs_lock);
}

int openat(int dirfd, const char *name, int flags, ...) {
  char path[kPath];
  int mode = 0;

  if (flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, int);
    va_end(args);
  }
  if (join(dirfd, name, path) != 0) return -1;
  /* The kernel's answers to these two flags are not the usual ones. */
  struct stat info;
  if (flags & O_DIRECTORY) {
    if (stat(path, &info) != 0) return -1;
    if (!S_ISDIR(info.st_mode)) return refuse(ENOTDIR);
  }
  int fd = open(path, flags & ~O_NOFOLLOW, mode);
  if (fd >= 0 && (flags & O_DIRECTORY)) remember(fd, path);
  return fd;
}

int unlinkat(int dirfd, const char *name, int flags) {
  char path[kPath];

  if (join(dirfd, name, path) != 0) return -1;
  return flags & AT_REMOVEDIR ? rmdir(path) : unlink(path);
}

int fchmodat(int dirfd, const char *name, mode_t mode, int flags) {
  char path[kPath];

  (void)flags;
  if (join(dirfd, name, path) != 0) return -1;
  return chmod(path, mode);
}

int utimensat(int dirfd, const char *name, const struct timespec times[2],
              int flags) {
  char path[kPath];
  struct timeval tv[2];

  (void)flags;
  if (join(dirfd, name, path) != 0) return -1;
  if (times == NULL) return utimes(path, NULL);
  for (int i = 0; i < 2; i++) {
    if (times[i].tv_nsec < 0 || times[i].tv_nsec >= 1000000000) {
      return refuse(EINVAL); /* UTIME_NOW, UTIME_OMIT */
    }
    tv[i].tv_sec = times[i].tv_sec;
    tv[i].tv_usec = times[i].tv_nsec / 1000;
  }
  return utimes(path, tv);
}

int lutimes(const char *path, const struct timeval *times) {
  return utimes(path, times);
}

/* No file is a symbolic link here. */
ssize_t readlink(const char *restrict path, char *restrict out, size_t size) {
  struct stat st;

  (void)out;
  (void)size;
  return stat(path, &st) != 0 ? -1 : refuse(EINVAL);
}
int symlink(const char *to, const char *path) {
  (void)to;
  (void)path;
  return refuse(ENOSYS);
}
int link(const char *from, const char *to) {
  (void)from;
  (void)to;
  return refuse(ENOSYS);
}

int statfs(const char *path, struct statfs *out) {
  (void)path;
  (void)out;
  return refuse(ENOSYS);
}
long pathconf(const char *path, int name) {
  (void)path;
  (void)name;
  return refuse(EINVAL);
}
int posix_fadvise(int fd, off_t offset, off_t size, int advice) {
  (void)fd;
  (void)offset;
  (void)size;
  (void)advice;
  return 0;
}

/* One user, who owns everything. */
int chown(const char *path, uid_t uid, gid_t gid) {
  (void)path;
  (void)uid;
  (void)gid;
  return refuse(EPERM);
}
int lchown(const char *path, uid_t uid, gid_t gid) {
  return chown(path, uid, gid);
}
int fchown(int fd, uid_t uid, gid_t gid) {
  (void)fd;
  return chown("", uid, gid);
}
int setgid(gid_t gid) {
  (void)gid;
  return refuse(EPERM);
}
int initgroups(const char *name, gid_t gid) {
  (void)name;
  (void)gid;
  return refuse(EPERM);
}
mode_t umask(mode_t mask) {
  (void)mask;
  return 022;
}

int isatty(int fd) {
  (void)fd;
  errno = ENOTTY;
  return 0;
}

/* The signal mask is not applied. */
int ppoll(struct pollfd *fds, nfds_t count, const struct timespec *timeout,
          const sigset_t *mask) {
  int ms = -1;

  (void)mask;
  if (timeout != NULL) {
    ms = timeout->tv_sec > 1000000
             ? 1000000000
             : (int)(timeout->tv_sec * 1000 +
                     (timeout->tv_nsec + 999999) / 1000000);
  }
  return poll(fds, count, ms);
}

/* The program is one image with no symbol table to look in. */
int dladdr(const void *addr, Dl_info *out) {
  (void)addr;
  (void)out;
  return 0;
}
int dl_iterate_phdr(__dl_iterate_hdr_callback callback, void *data) {
  (void)callback;
  (void)data;
  return 0;
}

int syscall(int number, ...) {
  (void)number;
  return refuse(ENOSYS);
}

/* A title's fcntl() refuses everything about the close-on-exec mark with
   EINVAL. A title starts no other program, so the mark has no effect. */
int __real_fcntl(int fd, int command, ...);

/* Descriptors 0, 1 and 2 belong to the console: a title may not close them or
   copy another over them, and what is written there is lost. So the calls
   that Node makes with these numbers are sent to three descriptors of our
   own. */
static int standard[3] = {0, 1, 2};
static int own(int fd) { return fd >= 0 && fd <= 2 ? standard[fd] : fd; }

ssize_t __real_write(int, const void *, size_t);
ssize_t __real_writev(int, const struct iovec *, int);
ssize_t __real_read(int, void *, size_t);
int __real_fstat(int, struct stat *);
int __real_close(int);
int __real_isatty(int);
int __real_uv_guess_handle(int);
int __real_uv_pipe_open(void *, int);
int __real_uv_tcp_open(void *, int);
ssize_t __wrap_write(int fd, const void *data, size_t size) { return __real_write(own(fd), data, size); }
ssize_t __wrap_writev(int fd, const struct iovec *data, int n) { return __real_writev(own(fd), data, n); }
ssize_t __wrap_read(int fd, void *data, size_t size) { return __real_read(own(fd), data, size); }
int __wrap_fstat(int fd, struct stat *info) { return __real_fstat(own(fd), info); }
int __wrap_close(int fd) { return fd >= 0 && fd <= 2 ? 0 : __real_close(fd); }
int __wrap_isatty(int fd) { return fd >= 0 && fd <= 2 ? (errno = ENOTTY, 0) : __real_isatty(fd); }
int __wrap_uv_guess_handle(int fd) { return __real_uv_guess_handle(own(fd)); }
int __wrap_uv_pipe_open(void *pipe, int fd) { return __real_uv_pipe_open(pipe, own(fd)); }
int __wrap_uv_tcp_open(void *tcp, int fd) { return __real_uv_tcp_open(tcp, own(fd)); }

/* The kernel refuses FIONBIO and O_NONBLOCK on a title's sockets (EACCES);
   they have a socket option of their own for it. */
enum { kSocketNonBlocking = 0x1200 };
static int set_blocking_option(int fd, int on) {
  return setsockopt(fd, SOL_SOCKET, kSocketNonBlocking, &on, sizeof on);
}

int __real_ioctl(int fd, unsigned long request, ...);
int __wrap_ioctl(int fd, unsigned long request, ...) {
  va_list args;

  va_start(args, request);
  void *value = va_arg(args, void *);
  va_end(args);
  fd = own(fd);
  int rc = __real_ioctl(fd, request, value);
  if (rc != 0 && errno == EACCES && request == FIONBIO)
    return set_blocking_option(fd, *(int *)value);
  return rc;
}

int __wrap_fcntl(int fd, int command, ...) {
  va_list args;
  long value;

  va_start(args, command);
  value = va_arg(args, long);
  va_end(args);
  fd = own(fd);
  switch (command) {
    case F_SETFD:
    case F_GETFD:
      return __real_fcntl(fd, F_GETFL) < 0 ? -1 : 0;
    case F_DUPFD_CLOEXEC:
      return __real_fcntl(fd, F_DUPFD, value); /* EPERM: a title has no dup() */
    case F_SETFL: {
      int rc = __real_fcntl(fd, F_SETFL, value);
      if (rc != 0 && errno == EACCES)
        return set_blocking_option(fd, (value & O_NONBLOCK) != 0);
      return rc;
    }
    default:
      return __real_fcntl(fd, command, value);
  }
}

/* The console's stdout and stderr accept text and drop it. These are the
   program's own, which title_stdio() ties to the job's own output; the
   functions that print to stdout without naming it are sent here too. */
FILE *__stdoutp, *__stderrp;

int title_stdio(const int fds[3]) {
  memcpy(standard, fds, sizeof standard);
  __stdoutp = fdopen(standard[1], "w");
  __stderrp = fdopen(standard[2], "w");
  if (__stdoutp == NULL || __stderrp == NULL) return -1;
  setvbuf(__stdoutp, NULL, _IOLBF, 4096);
  setvbuf(__stderrp, NULL, _IONBF, 0);
  return 0;
}
int __wrap_vprintf(const char *format, va_list args) {
  return vfprintf(__stdoutp, format, args);
}
int __wrap_printf(const char *format, ...) {
  va_list args;

  va_start(args, format);
  int n = vfprintf(__stdoutp, format, args);
  va_end(args);
  return n;
}
int __wrap_puts(const char *text) {
  return fputs(text, __stdoutp) < 0 ? EOF : fputc('\n', __stdoutp);
}
int __wrap_putchar(int c) { return fputc(c, __stdoutp); }

/* The current folder. The console's library has no getcwd() in a title, and
   the kernel refuses chdir() and every relative path. So the name is kept
   here, and the functions below that take a path make it absolute first. */
static char cwd[1024] = "/app0";

/* Makes an absolute path without "." and "..". */
static int plain_path(const char *path, char *out, size_t size) {
  char joined[2048];
  size_t n = 0;
  int length = path[0] == '/' ? snprintf(joined, sizeof joined, "%s", path)
                              : snprintf(joined, sizeof joined, "%s/%s", cwd, path);

  if (length < 0 || (size_t)length >= sizeof joined) return errno = ENAMETOOLONG, -1;
  for (char *part = joined; *part;) {
    while (*part == '/') part++;
    size_t len = strcspn(part, "/");
    if (len == 0) break;
    if (len == 2 && part[0] == '.' && part[1] == '.') {
      while (n > 0 && out[--n] != '/') {}
    } else if (!(len == 1 && part[0] == '.')) {
      if (n + len + 2 > size) return errno = ENAMETOOLONG, -1;
      out[n++] = '/';
      memcpy(out + n, part, len);
      n += len;
    }
    part += len;
  }
  if (n == 0) out[n++] = '/';
  out[n] = 0;
  return 0;
}

int __wrap_chdir(const char *path) {
  char next[1024];
  struct stat info;

  if (plain_path(path, next, sizeof next) != 0 || stat(next, &info) != 0) return -1;
  if (!S_ISDIR(info.st_mode)) return errno = ENOTDIR, -1;
  memcpy(cwd, next, sizeof cwd);
  return 0;
}

/* `path` itself when it is absolute or empty, else the absolute form of it. */
static const char *absolute(const char *path, char *space) {
  if (path == NULL || path[0] == '/' || path[0] == 0) return path;
  return plain_path(path, space, 1024) == 0 ? space : NULL;
}

#define WITH_PATH(type, failed, name, more, pass)          \
  type __real_##name(const char *path PASTE more);         \
  type __wrap_##name(const char *path PASTE more) {        \
    char space[1024];                                      \
    const char *full = absolute(path, space);              \
    if (full == NULL && path != NULL) return failed;       \
    return __real_##name(full PASTE pass);                 \
  }
#define PASTE(...) , ##__VA_ARGS__
#define ONLY_PATH(type, failed, name)                      \
  type __real_##name(const char *path);                    \
  type __wrap_##name(const char *path) {                   \
    char space[1024];                                      \
    const char *full = absolute(path, space);              \
    if (full == NULL && path != NULL) return failed;       \
    return __real_##name(full);                            \
  }
/* access() is refused to a title too. What is in /data can be read and
   written; only the right to execute is looked up. */
int __wrap_access(const char *path, int mode) {
  struct stat info;

  if (stat(path, &info) != 0) return -1;
  if ((mode & X_OK) && !S_ISDIR(info.st_mode) && !(info.st_mode & 0111)) return refuse(EACCES);
  return 0;
}
WITH_PATH(int, -1, chmod, (mode_t mode), (mode))
WITH_PATH(int, -1, mkdir, (mode_t mode), (mode))
WITH_PATH(int, -1, utimes, (const struct timeval *times), (times))
WITH_PATH(FILE *, NULL, fopen, (const char *mode), (mode))
ONLY_PATH(int, -1, remove)
ONLY_PATH(int, -1, rmdir)
ONLY_PATH(int, -1, unlink)

/* A title can use what is in /data, but may not ask about /data itself, nor
   about the root. Programs that walk down a path do ask, so they are told
   what is true of both: a folder. */
static int hidden_folder(const char *path, struct stat *info) {
  if (errno != EPERM && errno != EACCES) return -1;
  if (strcmp(path, "/") != 0 && strcmp(path, "/data") != 0) return -1;
  memset(info, 0, sizeof *info);
  info->st_mode = S_IFDIR | 0755;
  info->st_nlink = 2;
  info->st_ino = path[1] ? 3 : 2;
  info->st_blksize = 16384;
  errno = 0;
  return 0;
}
#define STAT(name)                                                        \
  int __real_##name(const char *path, struct stat *info);                 \
  int __wrap_##name(const char *path, struct stat *info) {                \
    char space[1024];                                                     \
    const char *full = absolute(path, space);                             \
    if (full == NULL) return path == NULL ? (errno = EFAULT, -1) : -1;    \
    return __real_##name(full, info) == 0 ? 0 : hidden_folder(full, info); \
  }
STAT(stat)
/* lstat() is refused to a title. There are no symbolic links in /data, so
   stat() gives the same answer. */
int __wrap_lstat(const char *path, struct stat *info) { return __wrap_stat(path, info); }

int __real_rename(const char *, const char *);
int __wrap_rename(const char *from, const char *to) {
  char space[2][1024];

  from = absolute(from, space[0]);
  to = absolute(to, space[1]);
  return from != NULL && to != NULL ? __real_rename(from, to) : -1;
}

int __real_open(const char *, int, ...);
int __wrap_open(const char *path, int flags, ...) {
  char space[1024];
  const char *full = absolute(path, space);
  va_list args;
  int mode = 0;

  if (flags & O_CREAT) {
    va_start(args, flags);
    mode = va_arg(args, int);
    va_end(args);
  }
  return full != NULL ? __real_open(full, flags, mode) : -1;
}

char *__wrap_getcwd(char *out, size_t size) {
  size_t need = strlen(cwd) + 1;

  if (out == NULL) {
    if (size < need) size = need;
    out = malloc(size);
    if (out == NULL) return NULL;
  }
  if (size < need) return errno = ERANGE, NULL;
  return memcpy(out, cwd, need);
}

/* There are no symbolic links where a title can write, so a path that
   exists is real once it is absolute and plain. */
char *__wrap_realpath(const char *path, char *out) {
  char full[1024];
  struct stat info;

  if (path == NULL) return errno = EINVAL, NULL;
  if (path[0] == 0) return errno = ENOENT, NULL;
  if (plain_path(path, full, sizeof full) != 0 || stat(full, &info) != 0) return NULL;
  if (out == NULL && (out = malloc(sizeof full)) == NULL) return NULL;
  return strcpy(out, full);
}

/* Reading folders. The console library's opendir() and fdopendir() fail in a
   title, but the kernel's own call for it, getdents, works. */
int sceKernelGetdents(int, char *, int);
struct folder {
  int fd;
  int size, at; /* of what is in `entries` */
  char entries[65536] __attribute__((aligned(16)));
};

DIR *__wrap_fdopendir(int fd) {
  struct stat info;

  if (fstat(fd, &info) != 0) return NULL;
  if (!S_ISDIR(info.st_mode)) return errno = ENOTDIR, NULL;
  struct folder *folder = malloc(sizeof *folder);
  if (folder == NULL) return NULL;
  folder->fd = fd;
  folder->size = folder->at = 0;
  return (DIR *)folder;
}

DIR *__wrap_opendir(const char *path) {
  struct stat info;

  if (stat(path, &info) != 0) return NULL;
  if (!S_ISDIR(info.st_mode)) return errno = ENOTDIR, NULL;
  int fd = open(path, O_RDONLY);
  if (fd < 0) return NULL;
  DIR *dir = __wrap_fdopendir(fd);
  if (dir == NULL) close(fd);
  return dir;
}

struct dirent *__wrap_readdir(DIR *dir) {
  struct folder *folder = (struct folder *)dir;

  for (;;) {
    if (folder->at >= folder->size) {
      int size = sceKernelGetdents(folder->fd, folder->entries, sizeof folder->entries);
      if (size <= 0) return NULL;
      folder->size = size;
      folder->at = 0;
    }
    struct dirent *entry = (struct dirent *)(folder->entries + folder->at);
    if (entry->d_reclen == 0) { /* the rest of the block is empty */
      folder->at = folder->size;
      continue;
    }
    folder->at += entry->d_reclen;
    if (entry->d_fileno != 0 && entry->d_name[0] != 0) return entry;
  }
}

int __wrap_closedir(DIR *dir) {
  int fd = ((struct folder *)dir)->fd;

  free(dir);
  return close(fd);
}
