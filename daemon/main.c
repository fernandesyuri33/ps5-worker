/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* PS5 job daemon: a TCP server that runs jobs sent from the PC.
   The wire protocol is described in protocol.h.

   ELF jobs are handed to the ELF loader that already runs on the console
   (127.0.0.1:9021); the daemon relays the job's output back to the client.
   Script jobs run inside the daemon (script.c).

   The same source builds natively on the PC (`make host`) so the protocol
   can be tested without a console. */

#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#ifdef __PROSPERO__
#include <sys/syscall.h>
#include <sys/sysctl.h>

long sceKernelGetCpuFrequency(void);
int sceKernelGetCpuTemperature(int *);
int sceKernelGetSocSensorTemperature(int, int *);
int sceKernelAvailableFlexibleMemorySize(size_t *);
int sceKernelConfiguredFlexibleMemorySize(size_t *);
#endif

#include "daemon.h"
#include "protocol.h"

#define IO_CHUNK (64 * 1024)
/* Room for QuickJS's own 1 MiB stack limit plus the handlers' buffers. */
#define CONN_STACK_SIZE (4 * 1024 * 1024)
#define LOG_DIR "/data/ps5-worker"
#define LOG_FILE LOG_DIR "/daemon.log"

static const char *g_root = "/data/"; /* uploads must land under this */
static int g_port = PS5D_PORT;
static int g_loader_port = PS5D_LOADER_PORT;

static volatile int g_stop;
static time_t g_started;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_conns;
static int g_jobs_active;
static unsigned long g_jobs_total;
static unsigned long g_tmp_seq;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---------------------------------------------------------------- util */

static void logmsg(const char *fmt, ...) {
  char ts[32];
  time_t now = time(NULL);
  struct tm tm;
  va_list ap;

  localtime_r(&now, &tm);
  strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

  pthread_mutex_lock(&g_log_lock);
  printf("[%s] ", ts);
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  putchar('\n');
  fflush(stdout);
  pthread_mutex_unlock(&g_log_lock);
}

int64_t ps5d_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

const char *ps5d_root(void) { return g_root; }

void outbuf_append(struct outbuf *ob, const void *data, size_t n) {
  if (n > PS5D_MAX_OUTPUT - ob->len) {
    n = PS5D_MAX_OUTPUT - ob->len;
    ob->truncated = 1;
  }
  if (!n) return;
  if (ob->len + n > ob->cap) {
    size_t cap = ob->cap ? ob->cap * 2 : IO_CHUNK;
    uint8_t *p;
    while (cap < ob->len + n) cap *= 2;
    p = realloc(ob->data, cap);
    if (!p) {
      ob->truncated = 1;
      return;
    }
    ob->data = p;
    ob->cap = cap;
  }
  memcpy(ob->data + ob->len, data, n);
  ob->len += n;
}

void outbuf_printf(struct outbuf *ob, const char *fmt, ...) {
  char msg[1024];
  va_list ap;
  int n;

  va_start(ap, fmt);
  n = vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  if (n < 0) return;
  outbuf_append(ob, msg, (size_t)n < sizeof(msg) ? (size_t)n : sizeof(msg) - 1);
}

static uint32_t get_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = v >> 24;
  p[1] = v >> 16;
  p[2] = v >> 8;
  p[3] = v;
}

static int env_int(const char *name, int fallback) {
  const char *s = getenv(name);
  return (s && *s) ? atoi(s) : fallback;
}

/* Read exactly n bytes. Returns 0 on success, 1 if the peer closed before
   the first byte, -1 on error, timeout or a close part-way through. */
static int read_full(int fd, void *buf, size_t n) {
  uint8_t *p = buf;
  size_t got = 0;

  while (got < n) {
    ssize_t r = recv(fd, p + got, n - got, 0);
    if (r == 0) return got ? -1 : 1;
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    got += r;
  }
  return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
  const uint8_t *p = buf;

  while (n) {
    ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    p += r;
    n -= r;
  }
  return 0;
}

/* Consume n payload bytes so the connection stays in sync after a request
   is rejected. */
static int discard(int fd, uint32_t n) {
  uint8_t buf[4096];

  while (n) {
    size_t want = n < sizeof(buf) ? n : sizeof(buf);
    if (read_full(fd, buf, want)) return -1;
    n -= want;
  }
  return 0;
}

static int send_msg(int fd, uint8_t type, const void *head, size_t head_len,
                    const void *body, size_t body_len) {
  uint8_t hdr[5];

  put_be32(hdr, (uint32_t)(1 + head_len + body_len));
  hdr[4] = type;
  if (write_full(fd, hdr, sizeof(hdr))) return -1;
  if (head_len && write_full(fd, head, head_len)) return -1;
  if (body_len && write_full(fd, body, body_len)) return -1;
  return 0;
}

static int send_error(int fd, const char *fmt, ...) {
  char msg[512];
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  logmsg("error: %s", msg);
  return send_msg(fd, PS5D_ERROR, NULL, 0, msg, strlen(msg));
}

static int send_result(int fd, uint8_t flags, int32_t exit_code,
                       const void *out, size_t out_len) {
  uint8_t head[5];

  head[0] = flags;
  put_be32(head + 1, (uint32_t)exit_code);
  return send_msg(fd, PS5D_RESULT, head, sizeof(head), out, out_len);
}

static void no_sigpipe(int fd) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
  (void)fd;
#endif
}

static int connect_local(int port) {
  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(port),
      .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
  };
  int fd = socket(AF_INET, SOCK_STREAM, 0);

  if (fd < 0) return -1;
  no_sigpipe(fd);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
  }
  return fd;
}

/* True once the client has closed its end. Data it has already queued (a
   pipelined request) does not count. */
static int client_gone(int fd) {
  char c;
  ssize_t k = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);

  return k == 0 || (k < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                    errno != EINTR);
}

static void job_begin(void) {
  pthread_mutex_lock(&g_lock);
  g_jobs_active++;
  g_jobs_total++;
  pthread_mutex_unlock(&g_lock);
}

static void job_end(void) {
  pthread_mutex_lock(&g_lock);
  g_jobs_active--;
  pthread_mutex_unlock(&g_lock);
}

/* ---------------------------------------------------------------- exec */

/* Returns 0 to keep the connection, -1 to drop it. */
static int handle_exec(int cfd, uint32_t len) {
  uint8_t buf[IO_CHUNK];
  uint8_t tmo[4];
  uint32_t timeout_ms, left, elf_len;
  size_t n;
  int lfd;
  struct outbuf out = {0};
  uint8_t flags = 0;
  int64_t started, deadline;
  struct pollfd pf[2];
  int rc;

  if (len < 4 + 4) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "exec: payload too short");
  }
  if (read_full(cfd, tmo, 4)) return -1;
  timeout_ms = get_be32(tmo);
  elf_len = left = len - 4;

  n = left < sizeof(buf) ? left : sizeof(buf);
  if (read_full(cfd, buf, n)) return -1;
  left -= n;
  if (memcmp(buf, "\x7f" "ELF", 4)) {
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "exec: payload is not an ELF");
  }

  lfd = connect_local(g_loader_port);
  if (lfd < 0) {
    int e = errno;
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "exec: cannot reach the ELF loader on 127.0.0.1:%d: %s",
                      g_loader_port, strerror(e));
  }

  /* Relay the ELF to the loader as it arrives. */
  for (;;) {
    if (write_full(lfd, buf, n)) {
      int e = errno;
      close(lfd);
      if (discard(cfd, left)) return -1;
      return send_error(cfd, "exec: the ELF loader stopped reading: %s",
                        strerror(e));
    }
    if (!left) break;
    n = left < sizeof(buf) ? left : sizeof(buf);
    if (read_full(cfd, buf, n)) {
      close(lfd);
      return -1;
    }
    left -= n;
  }
  shutdown(lfd, SHUT_WR);

  job_begin();
  started = ps5d_now_ms();
  deadline = timeout_ms ? started + timeout_ms : -1;
  logmsg("exec: started, elf=%u bytes, timeout=%u ms", elf_len, timeout_ms);

  /* Collect output until the loader closes its end, which is when the job
     exits. The client socket is watched too, so a client that goes away
     stops the wait. */
  pf[0].fd = lfd;
  pf[0].events = POLLIN;
  pf[1].fd = cfd;
  pf[1].events = POLLIN;
  rc = 0;
  for (;;) {
    int wait = 1000;
    int r;

    if (deadline >= 0) {
      int64_t rem = deadline - ps5d_now_ms();
      if (rem <= 0) {
        flags |= PS5D_RES_TIMED_OUT;
        break;
      }
      if (rem < wait) wait = (int)rem;
    }

    pf[0].revents = pf[1].revents = 0;
    r = poll(pf, 2, wait);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) continue;

    if (pf[1].revents) {
      if (client_gone(cfd)) {
        rc = -1;
        break;
      }
      pf[1].fd = -1; /* next request already queued; stop watching */
    }

    if (pf[0].revents) {
      ssize_t k = read(lfd, buf, sizeof(buf));
      if (k < 0 && errno == EINTR) continue;
      if (k <= 0) break;
      outbuf_append(&out, buf, k);
    }
  }
  close(lfd);
  job_end();
  if (out.truncated) flags |= PS5D_RES_TRUNCATED;

  logmsg("exec: %s after %lld ms, output=%zu bytes%s",
         rc ? "client left" : (flags & PS5D_RES_TIMED_OUT) ? "timed out" : "finished",
         (long long)(ps5d_now_ms() - started), out.len,
         (flags & PS5D_RES_TRUNCATED) ? " (truncated)" : "");

  if (!rc) rc = send_result(cfd, flags, -1, out.data, out.len);
  free(out.data);
  return rc;
}

/* -------------------------------------------------------------- script */

static int script_cancelled(void *arg) {
  return client_gone(*(int *)arg);
}

static int handle_script(int cfd, uint32_t len) {
  uint8_t head[8];
  struct script_opts opts = {0};
  struct script_outcome res;
  struct outbuf out = {0};
  uint32_t mem_mb, src_len;
  uint8_t flags = PS5D_RES_EXIT_KNOWN;
  int64_t started;
  char *src;
  int rc;

  if (len < sizeof(head)) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "script: payload too short");
  }
  if (read_full(cfd, head, sizeof(head))) return -1;
  src_len = len - sizeof(head);
  opts.timeout_ms = get_be32(head);
  mem_mb = get_be32(head + 4);
  if (!mem_mb) mem_mb = PS5D_SCRIPT_MEM_DEFAULT_MB;
  if (mem_mb > PS5D_SCRIPT_MEM_MAX_MB) mem_mb = PS5D_SCRIPT_MEM_MAX_MB;
  opts.mem_limit = (size_t)mem_mb << 20;
  opts.cancelled = script_cancelled;
  opts.cancel_arg = &cfd;

  if (src_len > PS5D_MAX_SCRIPT) {
    if (discard(cfd, src_len)) return -1;
    return send_error(cfd, "script: source is larger than %u bytes",
                      PS5D_MAX_SCRIPT);
  }
  src = malloc((size_t)src_len + 1);
  if (!src) {
    if (discard(cfd, src_len)) return -1;
    return send_error(cfd, "script: out of memory");
  }
  if (read_full(cfd, src, src_len)) {
    free(src);
    return -1;
  }
  src[src_len] = '\0';

  job_begin();
  started = ps5d_now_ms();
  logmsg("script: started, source=%u bytes, timeout=%u ms, memory=%u MiB",
         src_len, opts.timeout_ms, mem_mb);
  script_run(src, src_len, &opts, &out, &res);
  job_end();
  free(src);

  if (res.timed_out) flags |= PS5D_RES_TIMED_OUT;
  if (out.truncated) flags |= PS5D_RES_TRUNCATED;
  logmsg("script: %s after %lld ms, exit=%d, output=%zu bytes%s",
         res.cancelled ? "client left" : res.timed_out ? "timed out" : "finished",
         (long long)(ps5d_now_ms() - started), res.exit_code, out.len,
         out.truncated ? " (truncated)" : "");

  rc = res.cancelled ? -1
                     : send_result(cfd, flags, res.exit_code, out.data, out.len);
  free(out.data);
  return rc;
}

/* -------------------------------------------------------------- upload */

int ps5d_path_ok(const char *path) {
  size_t root_len = strlen(g_root);
  size_t len = strlen(path);
  const char *p;

  if (len <= root_len || strncmp(path, g_root, root_len)) return 0;
  if (path[len - 1] == '/') return 0;

  for (p = path + root_len; *p;) {
    const char *end = strchr(p, '/');
    size_t clen = end ? (size_t)(end - p) : strlen(p);

    if (clen == 0) return 0;
    if (clen == 1 && p[0] == '.') return 0;
    if (clen == 2 && p[0] == '.' && p[1] == '.') return 0;
    p += clen + (end ? 1 : 0);
  }
  return 1;
}

/* Create the parent directories of path, below g_root. */
int ps5d_make_parents(const char *path) {
  char tmp[PS5D_MAX_PATH];
  char *p;

  snprintf(tmp, sizeof(tmp), "%s", path);
  for (p = tmp + strlen(g_root); (p = strchr(p, '/')); p++) {
    *p = '\0';
    if (mkdir(tmp, 0777) && errno != EEXIST) return -1;
    *p = '/';
  }
  return 0;
}

static int handle_upload(int cfd, uint32_t len) {
  uint8_t buf[IO_CHUNK];
  uint8_t plen_be[2];
  char path[PS5D_MAX_PATH];
  char tmp[PS5D_MAX_PATH + 32];
  char msg[PS5D_MAX_PATH + 64];
  unsigned plen;
  unsigned long seq;
  uint32_t left, total;
  int fd, err = 0;

  if (len < 2) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "upload: payload too short");
  }
  if (read_full(cfd, plen_be, 2)) return -1;
  plen = (plen_be[0] << 8) | plen_be[1];
  left = len - 2;
  if (plen == 0 || plen >= sizeof(path) || plen > left) {
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "upload: bad path length %u", plen);
  }
  if (read_full(cfd, path, plen)) return -1;
  path[plen] = '\0';
  left -= plen;
  total = left;

  if (strlen(path) != plen || !ps5d_path_ok(path)) {
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "upload: path must be a file inside %s", g_root);
  }

  pthread_mutex_lock(&g_lock);
  seq = ++g_tmp_seq;
  pthread_mutex_unlock(&g_lock);
  snprintf(tmp, sizeof(tmp), "%s.part%lu", path, seq);

  /* Write to a temporary name and rename, so a failed transfer never leaves
     a half-written file at the target path. */
  if (ps5d_make_parents(path) ||
      (fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
    int e = errno;
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "upload: cannot create %s: %s", path, strerror(e));
  }

  while (left) {
    size_t n = left < sizeof(buf) ? left : sizeof(buf);
    size_t off = 0;

    if (read_full(cfd, buf, n)) {
      close(fd);
      unlink(tmp);
      return -1;
    }
    left -= n;
    while (off < n) {
      ssize_t w = write(fd, buf + off, n - off);
      if (w < 0) {
        if (errno == EINTR) continue;
        err = errno;
        break;
      }
      off += w;
    }
    if (err) break;
  }
  if (close(fd) && !err) err = errno;
  if (!err && rename(tmp, path)) err = errno;

  if (err) {
    unlink(tmp);
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "upload: writing %s failed: %s", path, strerror(err));
  }

  logmsg("upload: %s, %u bytes", path, total);
  snprintf(msg, sizeof(msg), "wrote %u bytes to %s\n", total, path);
  return send_result(cfd, PS5D_RES_EXIT_KNOWN, 0, msg, strlen(msg));
}

/* -------------------------------------------------------------- status */

struct sysinfo {
  int ncpu, cpu_temp, soc_temp, cpu_freq_mhz;
  int has_ncpu, has_cpu_temp, has_soc_temp, has_cpu_freq, has_load;
  int has_mem_total, has_mem_free;
  double load[3];
  uint64_t mem_total, mem_free;
};

static void read_sysinfo(struct sysinfo *si) {
  memset(si, 0, sizeof(*si));
  si->has_load = getloadavg(si->load, 3) == 3;

#ifdef __PROSPERO__
  {
    int v = 0;
    size_t sz = 0;
    size_t len;
    long freq;

    len = sizeof(v);
    if (!sysctlbyname("hw.ncpu", &v, &len, NULL, 0)) {
      si->ncpu = v;
      si->has_ncpu = 1;
    }
    if (!sceKernelGetCpuTemperature(&v)) {
      si->cpu_temp = v;
      si->has_cpu_temp = 1;
    }
    if (!sceKernelGetSocSensorTemperature(0, &v)) {
      si->soc_temp = v;
      si->has_soc_temp = 1;
    }
    freq = sceKernelGetCpuFrequency();
    if (freq > 0) {
      si->cpu_freq_mhz = (int)(freq / 1000000);
      si->has_cpu_freq = 1;
    }
    /* The console exposes no system-wide memory or load figures (see
       probes/RESULTS.md). The flexible memory budget is what a payload
       process can actually allocate, so report that. */
    if (!sceKernelConfiguredFlexibleMemorySize(&sz)) {
      si->mem_total = sz;
      si->has_mem_total = 1;
    }
    if (!sceKernelAvailableFlexibleMemorySize(&sz)) {
      si->mem_free = sz;
      si->has_mem_free = 1;
    }
  }
#else
  {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    long page = sysconf(_SC_PAGESIZE);
    long total = sysconf(_SC_PHYS_PAGES);
    long avail = sysconf(_SC_AVPHYS_PAGES);

    if (n > 0) {
      si->ncpu = (int)n;
      si->has_ncpu = 1;
    }
    if (page > 0 && total > 0) {
      si->mem_total = (uint64_t)total * page;
      si->has_mem_total = 1;
    }
    if (page > 0 && avail >= 0) {
      si->mem_free = (uint64_t)avail * page;
      si->has_mem_free = 1;
    }
  }
#endif
}

static size_t json_num(char *buf, size_t cap, size_t off, const char *key,
                       int has, long long v) {
  if (off >= cap) return off;
  if (has)
    return off + snprintf(buf + off, cap - off, "\"%s\":%lld,", key, v);
  return off + snprintf(buf + off, cap - off, "\"%s\":null,", key);
}

static int handle_status(int cfd, uint32_t len) {
  struct sysinfo si;
  char js[1024];
  size_t off = 0;
  int conns, jobs_active;
  unsigned long jobs_total;

  if (discard(cfd, len)) return -1;
  read_sysinfo(&si);

  pthread_mutex_lock(&g_lock);
  conns = g_conns;
  jobs_active = g_jobs_active;
  jobs_total = g_jobs_total;
  pthread_mutex_unlock(&g_lock);

  off += snprintf(js + off, sizeof(js) - off,
                  "{\"version\":\"%s\",\"quickjs\":\"%s\",", PS5D_VERSION,
                  script_engine_version());
  off = json_num(js, sizeof(js), off, "pid", 1, getpid());
  off = json_num(js, sizeof(js), off, "uptime_s", 1, (long long)(time(NULL) - g_started));
  off = json_num(js, sizeof(js), off, "ncpu", si.has_ncpu, si.ncpu);
  off = json_num(js, sizeof(js), off, "cpu_temp_c", si.has_cpu_temp, si.cpu_temp);
  off = json_num(js, sizeof(js), off, "soc_temp_c", si.has_soc_temp, si.soc_temp);
  off = json_num(js, sizeof(js), off, "cpu_freq_mhz", si.has_cpu_freq, si.cpu_freq_mhz);
  if (si.has_load)
    off += snprintf(js + off, sizeof(js) - off, "\"load\":[%.2f,%.2f,%.2f],",
                    si.load[0], si.load[1], si.load[2]);
  else
    off += snprintf(js + off, sizeof(js) - off, "\"load\":null,");
  off = json_num(js, sizeof(js), off, "mem_total", si.has_mem_total, (long long)si.mem_total);
  off = json_num(js, sizeof(js), off, "mem_free", si.has_mem_free, (long long)si.mem_free);
  off = json_num(js, sizeof(js), off, "conns_active", 1, conns);
  off = json_num(js, sizeof(js), off, "jobs_active", 1, jobs_active);
  off += snprintf(js + off, sizeof(js) - off, "\"jobs_total\":%lu}", jobs_total);

  return send_msg(cfd, PS5D_STATUS_RESP, NULL, 0, js, off);
}

/* ---------------------------------------------------------- connection */

static void *conn_main(void *arg) {
  int fd = (int)(intptr_t)arg;

  for (;;) {
    uint8_t hdr[5];
    uint32_t len;
    int rc;

    if (read_full(fd, hdr, sizeof(hdr))) break;
    len = get_be32(hdr);
    if (len < 1 || len > PS5D_MAX_MSG) {
      send_error(fd, "bad message length %u", len);
      break;
    }
    len -= 1;

    switch (hdr[4]) {
      case PS5D_EXEC:
        rc = handle_exec(fd, len);
        break;
      case PS5D_SCRIPT:
        rc = handle_script(fd, len);
        break;
      case PS5D_UPLOAD:
        rc = handle_upload(fd, len);
        break;
      case PS5D_STATUS:
        rc = handle_status(fd, len);
        break;
      case PS5D_SHUTDOWN: {
        static const char bye[] = "shutting down\n";
        logmsg("shutdown requested");
        g_stop = 1;
        rc = discard(fd, len);
        if (!rc) rc = send_result(fd, PS5D_RES_EXIT_KNOWN, 0, bye, sizeof(bye) - 1);
        break;
      }
      default:
        rc = discard(fd, len);
        if (!rc) rc = send_error(fd, "unknown message type 0x%02x", hdr[4]);
        break;
    }
    if (rc || g_stop) break;
  }

  close(fd);
  pthread_mutex_lock(&g_lock);
  g_conns--;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

/* -------------------------------------------------------------- server */

static int try_listen(int port) {
  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(port),
      .sin_addr.s_addr = htonl(INADDR_ANY),
  };
  int one = 1;
  int fd = socket(AF_INET, SOCK_STREAM, 0);

  if (fd < 0) return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(fd, 16) < 0) {
    int e = errno;
    close(fd);
    errno = e;
    return -1;
  }
  return fd;
}

/* Ask a daemon that already holds the port to stop. */
static void stop_previous(int port) {
  uint8_t req[5] = {0, 0, 0, 1, PS5D_SHUTDOWN};
  uint8_t sink[64];
  struct timeval tv = {.tv_sec = 3, .tv_usec = 0};
  int fd = connect_local(port);

  if (fd < 0) return;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  if (!write_full(fd, req, sizeof(req))) {
    while (recv(fd, sink, sizeof(sink), 0) > 0) {
    }
  }
  close(fd);
}

static int open_server(int port) {
  int fd = try_listen(port);
  int i;

  if (fd >= 0 || errno != EADDRINUSE) return fd;

  printf("port %d is in use, asking the previous daemon to stop\n", port);
  fflush(stdout);
  stop_previous(port);
  for (i = 0; i < 40; i++) {
    usleep(250 * 1000);
    fd = try_listen(port);
    if (fd >= 0 || errno != EADDRINUSE) return fd;
  }
  errno = EADDRINUSE;
  return -1;
}

#ifdef __PROSPERO__
/* The loader hands its client socket to the payload as stdin/stdout/stderr.
   Point them at a log file instead, so the deploy command returns and
   logging keeps working after that socket is gone. */
static void detach_stdio(void) {
  int log_fd, null_fd;

  mkdir(LOG_DIR, 0777);
  rename(LOG_FILE, LOG_FILE ".old");
  log_fd = open(LOG_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
  null_fd = open("/dev/null", O_RDWR);
  if (log_fd < 0) log_fd = null_fd;
  if (log_fd < 0) return;

  fflush(stdout);
  fflush(stderr);
  if (null_fd >= 0) dup2(null_fd, STDIN_FILENO);
  dup2(log_fd, STDOUT_FILENO);
  dup2(log_fd, STDERR_FILENO);
  if (log_fd > STDERR_FILENO) close(log_fd);
  if (null_fd > STDERR_FILENO && null_fd != log_fd) close(null_fd);
}
#endif

int main(void) {
  struct pollfd pf;
  pthread_attr_t attr;
  const char *root;
  int srv, i;

  signal(SIGPIPE, SIG_IGN);

  g_port = env_int("PS5D_PORT", PS5D_PORT);
  g_loader_port = env_int("PS5D_LOADER_PORT", PS5D_LOADER_PORT);
  root = getenv("PS5D_ROOT");
  if (root && *root) g_root = root;

  srv = open_server(g_port);
  if (srv < 0) {
    printf("ps5d: cannot listen on port %d: %s\n", g_port, strerror(errno));
    return 1;
  }

  g_started = time(NULL);
  printf("ps5d %s listening on port %d (loader port %d, upload root %s)\n",
         PS5D_VERSION, g_port, g_loader_port, g_root);
  fflush(stdout);

#ifdef __PROSPERO__
  syscall(SYS_thr_set_name, -1, "ps5d.elf");
  printf("log: %s\n", LOG_FILE);
  fflush(stdout);
  detach_stdio();
#endif
  logmsg("ps5d %s started, pid %d, port %d", PS5D_VERSION, getpid(), g_port);

  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_attr_setstacksize(&attr, CONN_STACK_SIZE))
    logmsg("warning: could not set the worker stack size; deep recursion in a "
           "script may crash the daemon");

  pf.fd = srv;
  pf.events = POLLIN;
  while (!g_stop) {
    struct timeval tv = {.tv_sec = PS5D_IDLE_TIMEOUT_S, .tv_usec = 0};
    pthread_t tid;
    int cfd, busy;

    pf.revents = 0;
    if (poll(&pf, 1, 500) <= 0) continue;
    cfd = accept(srv, NULL, NULL);
    if (cfd < 0) continue;

    no_sigpipe(cfd);
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    pthread_mutex_lock(&g_lock);
    busy = g_conns >= PS5D_MAX_CONNS;
    if (!busy) g_conns++;
    pthread_mutex_unlock(&g_lock);

    if (busy) {
      send_error(cfd, "busy: %d connections already open", PS5D_MAX_CONNS);
      close(cfd);
      continue;
    }
    if (pthread_create(&tid, &attr, conn_main, (void *)(intptr_t)cfd)) {
      send_error(cfd, "cannot start a worker thread");
      close(cfd);
      pthread_mutex_lock(&g_lock);
      g_conns--;
      pthread_mutex_unlock(&g_lock);
    }
  }
  close(srv);

  /* Give open connections a moment to finish their reply. */
  for (i = 0; i < 50; i++) {
    int conns;
    pthread_mutex_lock(&g_lock);
    conns = g_conns;
    pthread_mutex_unlock(&g_lock);
    if (!conns) break;
    usleep(100 * 1000);
  }

  logmsg("ps5d stopped");
  return 0;
}
