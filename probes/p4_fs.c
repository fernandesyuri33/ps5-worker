/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 4: filesystem — list /, read/write a temp file in /data/,
   measure basic I/O latency. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>

static double now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

static void list_dir(const char *path, int depth) {
  DIR *d = opendir(path);
  if (!d) {
    printf("  opendir(%s): %s\n", path, strerror(errno));
    return;
  }
  struct dirent *e;
  int count = 0;
  while ((e = readdir(d)) && count < 40) {
    if (e->d_name[0] == '.') continue;
    char type = '?';
    if (e->d_type == DT_DIR) type = 'd';
    else if (e->d_type == DT_REG) type = 'f';
    else if (e->d_type == DT_LNK) type = 'l';
    printf("  %c %s/%s\n", type, path, e->d_name);
    count++;
  }
  if (count >= 40) printf("  ... (truncated)\n");
  closedir(d);
}

int main() {
  printf("== p4_fs ==\n");

  /* 1. list root */
  printf("-- / --\n");
  list_dir("/", 0);
  fflush(stdout);

  /* 2. list /data */
  printf("-- /data --\n");
  list_dir("/data", 0);
  fflush(stdout);

  /* 3. write test */
  const char *testpath = "/data/ps5probe_test.tmp";
  const char *testdata = "ps5 probe write test 1234567890\n";
  size_t len = strlen(testdata);

  double t0 = now_ms();
  int fd = open(testpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    printf("open(%s) for write: %s\n", testpath, strerror(errno));
  } else {
    ssize_t w = write(fd, testdata, len);
    close(fd);
    double t1 = now_ms();
    printf("write %zd bytes: %.1f ms\n", w, t1 - t0);
  }
  fflush(stdout);

  /* 4. read back */
  t0 = now_ms();
  fd = open(testpath, O_RDONLY);
  if (fd < 0) {
    printf("open(%s) for read: %s\n", testpath, strerror(errno));
  } else {
    char buf[256] = {0};
    ssize_t r = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    double t1 = now_ms();
    int match = (r == (ssize_t)len && memcmp(buf, testdata, len) == 0);
    printf("read  %zd bytes: %.1f ms, match=%s\n", r, t1 - t0,
           match ? "yes" : "NO");
  }
  fflush(stdout);

  /* 5. cleanup */
  unlink(testpath);

  /* 6. stat /data for free space (struct statfs) */
  struct statfs {
    uint32_t f_version;
    uint32_t f_type;
    uint64_t f_flags;
    uint64_t f_bsize;
    uint64_t f_iosize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    int64_t f_bavail;
    uint64_t f_files;
    int64_t f_ffree;
    /* ... more fields but we only need these */
  };
  /* Use syscall directly since the SDK may not have statfs() */
  /* Actually let's just try the libc call */

  printf("== done ==\n");
  return 0;
}
