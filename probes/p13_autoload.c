/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 13: where do the payloads that start with the console come from?
   The loader and a few payloads are already running when the daemon is
   deployed, so something starts them. This probe looks for it: the payload
   processes with their start times, the top of /data/ and of the USB
   mount points, and any autoload list among them. Read-only. */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define MAX_LISTED 80

static int interesting(const char *name) {
  static const char *words[] = {"auto", "payload", "elf", "loader", "etahen", "hen", "kstuff",
                                "shadow", "ftp", "ps5-worker", "jb", "boot", "nino", NULL};
  for (int i = 0; words[i]; i++)
    if (strcasestr(name, words[i])) return 1;
  return 0;
}

static int is_text_name(const char *name) {
  const char *dot = strrchr(name, '.');
  return dot && (!strcasecmp(dot, ".txt") || !strcasecmp(dot, ".ini") || !strcasecmp(dot, ".cfg") ||
                 !strcasecmp(dot, ".conf") || !strcasecmp(dot, ".json") || !strcasecmp(dot, ".lua"));
}

static void show_text(const char *path, off_t size) {
  char buf[2048];
  FILE *f;
  size_t n;

  if (size > 16384 || !(f = fopen(path, "r"))) return;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = 0;
  printf("      ---- %s%s\n", path, (off_t)n < size ? " (start)" : "");
  for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) printf("      | %s\n", line);
}

static void list_dir(const char *path, int depth, int max_depth) {
  DIR *d = opendir(path);
  struct dirent *e;
  int shown = 0, total = 0;

  if (!d) {
    if (depth == 0) printf("%s: %s\n", path, strerror(errno));
    return;
  }
  if (depth == 0) printf("%s:\n", path);
  while ((e = readdir(d))) {
    char child[1024];
    struct stat st;
    int dir;

    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    total++;
    if (shown >= MAX_LISTED) continue;
    shown++;
    snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
    if (stat(child, &st)) memset(&st, 0, sizeof(st));
    dir = S_ISDIR(st.st_mode);
    printf("%*s%s%s", 2 + depth * 2, "", e->d_name, dir ? "/" : "");
    if (!dir) printf("  %lld bytes", (long long)st.st_size);
    printf("\n");
    if (dir && depth < max_depth && interesting(e->d_name)) list_dir(child, depth + 1, max_depth);
    if (!dir && is_text_name(e->d_name) && (depth > 0 || interesting(e->d_name)))
      show_text(child, st.st_size);
  }
  closedir(d);
  if (total > shown) printf("%*s... and %d more\n", 2 + depth * 2, "", total - shown);
}

int main(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  char *buf, *p;
  pid_t loader = getppid();
  struct timespec now;
  time_t boot = 0;
  struct timeval bt;
  size_t btlen = sizeof(bt);

  printf("== p13_autoload ==\n");
  clock_gettime(CLOCK_REALTIME, &now);
  if (!sysctlbyname("kern.boottime", &bt, &btlen, NULL, 0)) boot = bt.tv_sec;
  printf("console up for %lld s\n", boot ? (long long)(now.tv_sec - boot) : -1LL);

  /* The payload processes, and whoever started the loader. */
  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return 1;
  size += size / 4 + 4096;
  buf = malloc(size);
  if (sysctl(mib, 4, buf, &size, NULL, 0)) return 1;
  {
    pid_t loader_parent = -1;
    for (p = buf; p < buf + size;) {
      struct kinfo_proc *ki = (struct kinfo_proc *)p;
      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      if (ki->ki_pid == loader) loader_parent = ki->ki_ppid;
    }
    printf("processes (started N seconds after boot):\n");
    for (p = buf; p < buf + size;) {
      struct kinfo_proc *ki = (struct kinfo_proc *)p;
      char path[1024] = "";
      size_t plen = sizeof(path);
      int pm[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, 0};

      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      if (ki->ki_pid != loader && ki->ki_ppid != loader && ki->ki_pid != loader_parent) continue;
      pm[3] = ki->ki_pid;
      if (sysctl(pm, 4, path, &plen, NULL, 0)) snprintf(path, sizeof(path), "(path: %s)", strerror(errno));
      printf("  pid %-4d parent %-4d %-22s +%-6lld %s%s\n", ki->ki_pid, ki->ki_ppid, ki->ki_comm,
             boot ? (long long)(ki->ki_start.tv_sec - boot) : -1LL, path,
             ki->ki_pid == loader ? "  <- the ELF loader" : ki->ki_pid == loader_parent ? "  <- its parent" : "");
    }
  }

  list_dir("/data", 0, 2);
  for (int i = 0; i < 8; i++) {
    char usb[32];
    struct stat st;
    snprintf(usb, sizeof(usb), "/mnt/usb%d", i);
    if (!stat(usb, &st)) list_dir(usb, 0, 2);
  }
  printf("== done ==\n");
  return 0;
}
