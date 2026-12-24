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
#include <sched.h>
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
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>

#ifdef __PROSPERO__
#include <sys/param.h>
#include <sys/cpuset.h>
#include <sys/event.h>
#include <sys/proc.h>
#include <sys/rtprio.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/user.h>

long sceKernelGetCpuFrequency(void);
int sceKernelGetCpuTemperature(int *);
int sceKernelGetSocSensorTemperature(int, int *);
int sceKernelAvailableFlexibleMemorySize(size_t *);
int sceKernelConfiguredFlexibleMemorySize(size_t *);
#endif

#ifndef __PROSPERO__
#include <dirent.h>
#endif

#include "daemon.h"
#include "protocol.h"

#define IO_CHUNK (64 * 1024)
#define JOB_PRIORITY 749 /* of jobs on the console; see "cpu placement" */
#define STATUS_CONN_IDLE_S 5 /* idle limit of a status-only connection */
/* Room for QuickJS's own 1 MiB stack limit plus the handlers' buffers. */
#define CONN_STACK_SIZE (4 * 1024 * 1024)
#define LOG_DIR "/data/ps5-worker"
#define LOG_FILE LOG_DIR "/daemon.log"
#define PROC_NAME "ps5d.elf"

static const char *g_root = "/data/"; /* uploads must land under this */
static int g_port = PS5D_PORT;
static int g_loader_port = PS5D_LOADER_PORT;
static pid_t g_loader_pid; /* the ELF loader: our parent, and the jobs' */

static volatile int g_stop;
static volatile int g_srv = -1; /* listening socket */
static time_t g_started;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_conns;
static int g_status_conns; /* connections beyond PS5D_MAX_CONNS, see status_conn_main */
static int g_jobs_active;
static int g_fast_slots; /* jobs that get the fast CPUs; 0: CPUs are alike */
static int g_fast_busy;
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

/* Sends the part of a job's output that the client does not have yet. */
static int stream_output(int fd, struct outbuf *ob) {
  if (ob->len == ob->sent) return 0;
  if (send_msg(fd, PS5D_OUTPUT, NULL, 0, ob->data + ob->sent, ob->len - ob->sent)) return -1;
  ob->sent = ob->len;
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

/* ------------------------------------------------------ job processes */

/* The loader starts an ELF job as a child of its own, so the job is the
   daemon's sibling, not its child: there is no pid handed back and no
   wait(). What the console does allow (probe 6) is listing processes with
   their parent, signalling a sibling and watching it for exit. The PC
   build does the same through /proc, so the logic above is tested there. */

#define MAX_CHILDREN 256

struct job_proc {
  pid_t pid; /* 0: not identified, so no control over the job */
  int kq;    /* console: kqueue watching pid, or -1 */
  int exited;
  int status_known;
  int status; /* as wait() reports it */
};

#ifdef __PROSPERO__

/* Pids whose parent is `parent`. Returns how many, or -1. */
static int list_children(pid_t parent, pid_t *out, int max) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  char *buf, *p;
  int n = 0;

  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return -1;
  size += size / 4 + 4096;
  if (!(buf = malloc(size))) return -1;
  if (sysctl(mib, 4, buf, &size, NULL, 0)) {
    free(buf);
    return -1;
  }
  for (p = buf; p < buf + size;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p;
    if (ki->ki_structsize <= 0) break;
    p += ki->ki_structsize;
    if (ki->ki_ppid == parent && n < max) out[n++] = ki->ki_pid;
  }
  free(buf);
  return n;
}

static void job_watch(struct job_proc *jp) {
  struct kevent ev;

  jp->kq = kqueue();
  if (jp->kq < 0) return;
  EV_SET(&ev, jp->pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  if (kevent(jp->kq, &ev, 1, NULL, 0, NULL)) {
    if (errno == ESRCH) jp->exited = 1; /* gone before we could watch */
    close(jp->kq);
    jp->kq = -1;
  }
}

/* Updates jp->exited and the exit status. Never blocks. */
static void job_poll(struct job_proc *jp) {
  if (jp->exited) return;
  if (jp->kq >= 0) {
    struct timespec zero = {0, 0};
    struct kevent ev;

    if (kevent(jp->kq, NULL, 0, &ev, 1, &zero) == 1 && (ev.fflags & NOTE_EXIT)) {
      jp->exited = 1;
      jp->status = (int)ev.data;
      jp->status_known = 1;
    }
  } else if (kill(jp->pid, 0) && errno == ESRCH) {
    jp->exited = 1;
  }
}

#else /* PC */

/* Reads /proc/<pid>/stat. Returns -1 if the process is gone. */
static int read_proc_stat(pid_t pid, char *state, pid_t *ppid, int *exit_status) {
  char path[64], buf[2048], *p, *save = NULL;
  size_t n;
  FILE *f;
  int field;

  snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
  if (!(f = fopen(path, "r"))) return -1;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  if (!(p = strrchr(buf, ')'))) return -1; /* the name may hold spaces */

  *state = '?';
  *ppid = 0;
  *exit_status = -1;
  /* Fields after the name: 3 is the state, 4 the parent, 52 the exit
     status in wait() form. */
  for (field = 3, p = strtok_r(p + 1, " ", &save); p; field++, p = strtok_r(NULL, " ", &save)) {
    if (field == 3) *state = p[0];
    if (field == 4) *ppid = (pid_t)atoi(p);
    if (field == 52) *exit_status = atoi(p);
  }
  return 0;
}

static int list_children(pid_t parent, pid_t *out, int max) {
  DIR *dir = opendir("/proc");
  struct dirent *de;
  int n = 0;

  if (!dir) return -1;
  while ((de = readdir(dir))) {
    char state;
    pid_t pid, ppid;
    int status;

    if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
    pid = (pid_t)atoi(de->d_name);
    if (read_proc_stat(pid, &state, &ppid, &status)) continue;
    if (ppid == parent && n < max) out[n++] = pid;
  }
  closedir(dir);
  return n;
}

static void job_watch(struct job_proc *jp) {
  jp->kq = -1;
}

static void job_poll(struct job_proc *jp) {
  char state;
  pid_t ppid;
  int status;

  if (jp->exited) return;
  if (read_proc_stat(jp->pid, &state, &ppid, &status)) {
    jp->exited = 1; /* already reaped: the status went with it */
  } else if (state == 'Z' || state == 'X') {
    jp->exited = 1;
    jp->status = status;
    jp->status_known = status >= 0;
  }
}

#endif

/* An ELF job is a process of its own, and its threads start at the same
   priority as everything else. Left there, a job with many busy threads
   makes the daemon slow to answer (see "cpu placement" for why). So the
   daemon moves the whole process to the priority that script jobs run at.

   Once per job, after JOB_PROC_GRACE_MS. Not sooner: a change made in the
   job's first moments does not last, and the delay lets a short job
   finish ahead of a long one that is already running. And not again and
   again: a build that changed a job's priority many times a second, to
   make jobs take turns, crashed the console (probes/RESULTS.md, "Busy ELF
   jobs"). After JOB_PROC_CHECK_MS the daemon looks whether the change
   held and makes it a second time if not; that is all. On the PC the
   same steps are taken with the nice value, so that the tests cover them. */
#define JOB_PROC_GRACE_MS 500
#define JOB_PROC_CHECK_MS 1500
#define JOB_PROC_NICE 10 /* PC only */

static int job_proc_lower(pid_t pid) {
#ifdef __PROSPERO__
  struct rtprio rtp = {.type = RTP_PRIO_FIFO, .prio = JOB_PRIORITY};

  return rtprio(RTP_SET, pid, &rtp);
#else
  return setpriority(PRIO_PROCESS, (id_t)pid, JOB_PROC_NICE);
#endif
}

/* Whether the job process has the lower priority: 1 yes, 0 no, -1 unknown.
   On the console this reads the main thread, which is the one thread of
   another process that can be asked about. */
static int job_proc_is_lower(pid_t pid) {
#ifdef __PROSPERO__
  struct sched_param sp;

  if (sched_getparam(pid, &sp)) return -1;
  return sp.sched_priority == JOB_PRIORITY;
#else
  int nice;

  errno = 0;
  nice = getpriority(PRIO_PROCESS, (id_t)pid);
  if (nice == -1 && errno) return -1;
  return nice == JOB_PROC_NICE;
#endif
}

/* ---------------------------------------------------------------- exec */

#define SPAWN_WAIT_MS 2000 /* how long to look for the job's process */
#define SPAWN_POLL_MS 5
#define EXIT_DRAIN_MS 1000 /* output still read after the job has exited */
#define KILL_WAIT_MS 2000

/* One spawn at a time, so that "the loader's new child" is this job. */
static pthread_mutex_t g_spawn_lock = PTHREAD_MUTEX_INITIALIZER;

/* Finds the process the loader started for the ELF it was sent on lfd: the
   one child of the loader that was not there before. Returns 0 if it
   cannot be told. An ELF sent to the loader by someone else at the same
   moment makes two candidates, and then neither is taken. */
static pid_t find_job(int lfd, const pid_t *before, int nbefore) {
  int64_t give_up = ps5d_now_ms() + SPAWN_WAIT_MS;
  pid_t self = getpid();
  int last_look = 0;

  for (;;) {
    pid_t now[MAX_CHILDREN];
    struct pollfd pf = {.fd = lfd, .events = POLLIN};
    int n = list_children(g_loader_pid, now, MAX_CHILDREN);
    pid_t found = 0;
    int count = 0, i, k;

    for (i = 0; i < n; i++) {
      if (now[i] == self) continue;
      for (k = 0; k < nbefore && before[k] != now[i]; k++) {}
      if (k == nbefore) {
        found = now[i];
        count++;
      }
    }
    if (count == 1) return found;
    if (count > 1) {
      logmsg("exec: %d new processes under the loader, cannot tell which is the job",
             count);
      return 0;
    }
    if (n < 0 || last_look) return 0;
    /* Output or end of output means the process exists or is already
       gone: look once more, then stop. */
    if (poll(&pf, 1, SPAWN_POLL_MS) > 0 || ps5d_now_ms() >= give_up) last_look = 1;
  }
}

/* Where the daemon leaves a job's argument block: see PS5D_EXEC_FILE in
   protocol.h. `port` is the local port of the connection to the loader. */
static void job_args_path(char *path, size_t cap, int port) {
  snprintf(path, cap, "%s" PS5D_JOB_DIR "/%d.args", g_root, port);
}

static int local_port(int fd) {
  struct sockaddr_in a;
  socklen_t alen = sizeof(a);

  memset(&a, 0, sizeof(a));
  if (getsockname(fd, (struct sockaddr *)&a, &alen) || a.sin_family != AF_INET) return 0;
  return ntohs(a.sin_port);
}

/* Returns 0 if the file is in place, else -1 with errno set. */
static int job_args_write(const char *path, const uint8_t *args, uint32_t args_len) {
  uint32_t off = 0;
  int fd, e;

  if (ps5d_make_parents(path)) return -1;
  fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return -1;
  while (off < args_len) {
    ssize_t w = write(fd, args + off, args_len - off);

    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      e = w ? errno : EIO;
      close(fd);
      unlink(path);
      errno = e;
      return -1;
    }
    off += (uint32_t)w;
  }
  if (close(fd)) {
    e = errno;
    unlink(path);
    errno = e;
    return -1;
  }
  return 0;
}

/* Runs an ELF that is in memory and replies to the client. Takes over
   `elf` and `args` (which may be NULL). Returns 0 to keep the connection,
   -1 to drop it. */
static int run_elf(int cfd, uint8_t *elf, uint32_t elf_len, uint32_t timeout_ms, int stream,
                   uint8_t *args, uint32_t args_len) {
  uint8_t buf[IO_CHUNK];
  char args_path[PS5D_MAX_PATH + 64];
  int lfd, lport;
  struct outbuf out = {0};
  struct job_proc jp = {.kq = -1};
  pid_t before[MAX_CHILDREN];
  int nbefore;
  uint8_t flags = 0;
  int32_t exit_code = -1;
  int64_t started, deadline, drain_until = -1;
  struct pollfd pf[3];
  int out_eof = 0, client_left = 0;
  int lower_step = 0; /* 0: not yet lowered, 1: lowered, 2: checked */
  const char *how;

  pthread_mutex_lock(&g_spawn_lock);
  nbefore = list_children(g_loader_pid, before, MAX_CHILDREN);
  lfd = connect_local(g_loader_port);
  if (lfd < 0) {
    int e = errno;
    pthread_mutex_unlock(&g_spawn_lock);
    free(elf);
    free(args);
    return send_error(cfd, "exec: cannot reach the ELF loader on 127.0.0.1:%d: %s",
                      g_loader_port, strerror(e));
  }
  /* The argument file has to be there before the loader has the ELF. A
     file left behind by an earlier job on the same port goes away, so
     that a job without arguments finds none. */
  lport = local_port(lfd);
  job_args_path(args_path, sizeof(args_path), lport);
  if (!args_len) {
    if (lport) unlink(args_path);
  } else if (!lport || job_args_write(args_path, args, args_len)) {
    int e = lport ? errno : 0;
    pthread_mutex_unlock(&g_spawn_lock);
    close(lfd);
    free(elf);
    free(args);
    if (!lport) return send_error(cfd, "exec: cannot tell the port of the connection to the ELF loader");
    return send_error(cfd, "exec: cannot write the job's arguments to %s: %s", args_path, strerror(e));
  }
  free(args);
  if (write_full(lfd, elf, elf_len)) {
    int e = errno;
    pthread_mutex_unlock(&g_spawn_lock);
    close(lfd);
    free(elf);
    if (args_len) unlink(args_path);
    return send_error(cfd, "exec: the ELF loader stopped reading: %s", strerror(e));
  }
  free(elf);
  shutdown(lfd, SHUT_WR);
  job_begin();
  started = ps5d_now_ms();
  deadline = timeout_ms ? started + timeout_ms : -1;
  if (nbefore >= 0) jp.pid = find_job(lfd, before, nbefore);
  pthread_mutex_unlock(&g_spawn_lock);
  if (jp.pid) job_watch(&jp);

  if (jp.pid)
    logmsg("exec: started, elf=%u bytes, args=%u bytes, timeout=%u ms, pid %d", elf_len,
           args_len, timeout_ms, (int)jp.pid);
  else
    logmsg("exec: started, elf=%u bytes, args=%u bytes, timeout=%u ms, process not identified",
           elf_len, args_len, timeout_ms);

  /* With the process known, the job ends when the process does. Without
     it, all there is to go by is the loader closing the output, and a job
     that outlives its timeout cannot be stopped. The client socket is
     watched too: a client that goes away ends the job. */
  pf[0].fd = lfd;
  pf[0].events = POLLIN;
  pf[1].fd = cfd;
  pf[1].events = POLLIN;
  pf[2].fd = jp.kq;
  pf[2].events = POLLIN;
  for (;;) {
    int64_t now = ps5d_now_ms();
    int wait = jp.pid ? 100 : 1000;
    int r;

    if (jp.pid) job_poll(&jp);
    if (jp.pid && !jp.exited && lower_step < 2) {
      /* See job_proc_lower: one change, one check, and never on a
         process that is known to have exited. */
      int64_t due = started + (lower_step ? JOB_PROC_CHECK_MS : JOB_PROC_GRACE_MS);

      if (now < due) {
        if (due - now < wait) wait = (int)(due - now);
      } else if (lower_step == 0) {
        if (job_proc_lower(jp.pid))
          logmsg("exec: pid %d: lowering its priority failed: %s", (int)jp.pid, strerror(errno));
        lower_step = 1;
      } else {
        int is = job_proc_is_lower(jp.pid);

        if (is == 0) {
          int failed = job_proc_lower(jp.pid);
          logmsg("exec: pid %d: its priority had gone back, lowered again%s", (int)jp.pid,
                 failed ? " (failed)" : "");
        } else {
          logmsg("exec: pid %d: priority lowered%s", (int)jp.pid, is < 0 ? " (could not be read back)" : "");
        }
        lower_step = 2;
      }
    }
    if (jp.pid && jp.exited) {
      if (drain_until < 0) drain_until = now + EXIT_DRAIN_MS;
      if (out_eof || now >= drain_until) break;
      if (drain_until - now < wait) wait = (int)(drain_until - now);
    } else {
      if (!jp.pid && out_eof) break;
      if (deadline >= 0) {
        if (now >= deadline) {
          flags |= PS5D_RES_TIMED_OUT;
          break;
        }
        if (deadline - now < wait) wait = (int)(deadline - now);
      }
    }

    pf[0].revents = pf[1].revents = pf[2].revents = 0;
    r = poll(pf, 3, wait);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) continue;

    if (pf[1].revents) {
      if (client_gone(cfd)) {
        client_left = 1;
        break;
      }
      pf[1].fd = -1; /* next request already queued; stop watching */
    }

    if (pf[0].revents) {
      ssize_t k = read(lfd, buf, sizeof(buf));
      if (k < 0 && errno == EINTR) continue;
      if (k <= 0) {
        out_eof = 1;
        pf[0].fd = -1;
      } else {
        outbuf_append(&out, buf, k);
        if (stream && stream_output(cfd, &out)) {
          client_left = 1;
          break;
        }
      }
    }
  }

  /* A job that is over time, or that nobody is waiting for, is stopped. */
  if (jp.pid && !jp.exited && ((flags & PS5D_RES_TIMED_OUT) || client_left)) {
    if (kill(jp.pid, SIGKILL)) {
      logmsg("exec: could not stop pid %d: %s", (int)jp.pid, strerror(errno));
    } else {
      int64_t until = ps5d_now_ms() + KILL_WAIT_MS;
      while (!jp.exited && ps5d_now_ms() < until) {
        usleep(20 * 1000);
        job_poll(&jp);
      }
    }
  }
  close(lfd);
  if (jp.kq >= 0) close(jp.kq);
  if (args_len) unlink(args_path);
  job_end();

  if (out.truncated) flags |= PS5D_RES_TRUNCATED;
  if (flags & PS5D_RES_TIMED_OUT) {
    if (jp.pid && jp.exited) {
      exit_code = 124; /* as for scripts */
      flags |= PS5D_RES_EXIT_KNOWN;
    } else {
      flags |= PS5D_RES_STILL_RUNNING;
    }
  } else if (jp.pid && jp.exited && jp.status_known) {
    if (WIFEXITED(jp.status)) exit_code = WEXITSTATUS(jp.status);
    else if (WIFSIGNALED(jp.status)) exit_code = 128 + WTERMSIG(jp.status);
    if (exit_code >= 0) flags |= PS5D_RES_EXIT_KNOWN;
  }

  if (client_left)
    how = !jp.pid ? "client left, job not stopped" : jp.exited ? "client left, job stopped" : "client left, job would not stop";
  else if (flags & PS5D_RES_STILL_RUNNING)
    how = "timed out, job not stopped";
  else if (flags & PS5D_RES_TIMED_OUT)
    how = "timed out, job stopped";
  else
    how = "finished";
  logmsg("exec: %s after %lld ms, exit=%d, output=%zu bytes%s", how,
         (long long)(ps5d_now_ms() - started), (int)exit_code, out.len,
         (flags & PS5D_RES_TRUNCATED) ? " (truncated)" : "");

  if (client_left) {
    free(out.data);
    return -1;
  }
  {
    int rc = send_result(cfd, flags, exit_code, out.data + out.sent, out.len - out.sent);
    free(out.data);
    return rc;
  }
}

/* Returns 0 to keep the connection, -1 to drop it. */
static int handle_exec(int cfd, uint32_t len, int stream) {
  uint8_t buf[IO_CHUNK];
  uint8_t tmo[4];
  uint32_t timeout_ms, left, elf_len;
  size_t n;
  uint8_t *elf;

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

  /* Take the whole ELF from the client first. The console's loader starts
     the job as soon as the bytes stop coming, without waiting for the end
     of the stream, so it has to get the ELF in one go, and only after we
     have noted who its children are. */
  elf = malloc(elf_len);
  if (!elf) {
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "exec: no memory for an ELF of %u bytes", elf_len);
  }
  memcpy(elf, buf, n);
  if (left && read_full(cfd, elf + n, left)) {
    free(elf);
    return -1;
  }
  return run_elf(cfd, elf, elf_len, timeout_ms, stream, NULL, 0);
}

/* PS5D_EXEC_FILE: the ELF is a file on the console, and the rest of the
   payload is the job's argument block. */
static int handle_exec_file(int cfd, uint32_t len, int stream) {
  uint8_t head[6];
  char path[PS5D_MAX_PATH];
  struct stat st;
  uint32_t timeout_ms, left, args_len, elf_len, got = 0;
  unsigned plen;
  uint8_t *args = NULL, *elf;
  int fd;

  if (len < sizeof(head)) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "exec: payload too short");
  }
  if (read_full(cfd, head, sizeof(head))) return -1;
  timeout_ms = get_be32(head);
  plen = (head[4] << 8) | head[5];
  left = len - sizeof(head);
  if (plen == 0 || plen >= sizeof(path) || plen > left) {
    if (discard(cfd, left)) return -1;
    return send_error(cfd, "exec: bad path length %u", plen);
  }
  if (read_full(cfd, path, plen)) return -1;
  path[plen] = '\0';
  args_len = left - plen;
  if (args_len > PS5D_MAX_JOB_ARGS) {
    if (discard(cfd, args_len)) return -1;
    return send_error(cfd, "exec: the argument block has %u bytes, more than the %u allowed",
                      args_len, PS5D_MAX_JOB_ARGS);
  }
  if (args_len) {
    args = malloc(args_len);
    if (!args) {
      if (discard(cfd, args_len)) return -1;
      return send_error(cfd, "exec: no memory for the argument block");
    }
    if (read_full(cfd, args, args_len)) {
      free(args);
      return -1;
    }
  }

  if (strlen(path) != plen || !ps5d_path_ok(path)) {
    free(args);
    return send_error(cfd, "exec: path must be a file inside %s", g_root);
  }
  /* Non-blocking for the reason given in handle_download. */
  fd = open(path, O_RDONLY | O_NONBLOCK);
  if (fd < 0) {
    int e = errno;
    free(args);
    return send_error(cfd, "exec: cannot open %s: %s", path, strerror(e));
  }
  if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
    close(fd);
    free(args);
    return send_error(cfd, "exec: %s is not a regular file", path);
  }
  if ((uint64_t)st.st_size > PS5D_MAX_MSG) {
    close(fd);
    free(args);
    return send_error(cfd, "exec: %s has %llu bytes, more than the %u MiB an ELF job may have",
                      path, (unsigned long long)st.st_size, PS5D_MAX_MSG >> 20);
  }
  elf_len = (uint32_t)st.st_size;
  elf = malloc(elf_len ? elf_len : 1);
  if (!elf) {
    close(fd);
    free(args);
    return send_error(cfd, "exec: no memory for an ELF of %u bytes", elf_len);
  }
  while (got < elf_len) {
    ssize_t n = read(fd, elf + got, elf_len - got);

    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    got += (uint32_t)n;
  }
  close(fd);
  if (got != elf_len || elf_len < 4 || memcmp(elf, "\x7f" "ELF", 4)) {
    int short_read = got != elf_len;

    free(elf);
    free(args);
    return send_error(cfd, short_read ? "exec: reading %s failed" : "exec: %s is not an ELF", path);
  }
  return run_elf(cfd, elf, elf_len, timeout_ms, stream, args, args_len);
}

/* ------------------------------------------------------- cpu placement */

/* The console's CPUs are not alike (probes 7 to 9, firmware 14.10). The
   five that the ELF loader gives a payload run at full speed. Joining the
   root CPU set adds the other eleven, but eight of those run at a quarter
   of the speed, the scheduler puts a lone thread on one of them, and the
   only mask a thread may ask for is a subset of the loader's five.

   So the daemon joins the root set and hands out "fast slots". A job that
   holds one narrows its thread to the loader's CPUs; the others run
   wherever the scheduler puts them and take a slot when one is freed. A
   thread cannot widen its mask again, so a connection whose thread was
   narrowed counts as fast for every later job. */

#ifdef __PROSPERO__
/* The kernel takes CPU masks of exactly 8 bytes, not the SDK's cpuset_t. */
#define CPU_MASK_SIZE sizeof(uint64_t)

static uint64_t g_fast_mask;

static uint64_t process_cpu_mask(void) {
  uint64_t mask = 0;

  if (cpuset_getaffinity(CPU_LEVEL_WHICH, CPU_WHICH_PID, -1, CPU_MASK_SIZE,
                         (cpuset_t *)&mask))
    return 0;
  return mask;
}

/* Number of CPUs this process may run on, or -1. */
static int usable_cpus(void) {
  uint64_t mask = process_cpu_mask();

  return mask ? __builtin_popcountll(mask) : -1;
}

/* Call before any thread exists, so that they all inherit the result. */
static void setup_cpus(void) {
  uint64_t loader_mask = process_cpu_mask();
  int given = __builtin_popcountll(loader_mask);
  cpusetid_t root;
  int usable;

  if (!loader_mask) {
    logmsg("cannot read the cpu mask (%s); leaving the cpus alone", strerror(errno));
    return;
  }
  if (cpuset_getid(CPU_LEVEL_ROOT, CPU_WHICH_PID, -1, &root) ||
      cpuset_setid(CPU_WHICH_PID, -1, root)) {
    logmsg("could not join the root cpu set (%s); jobs stay on %d cpus",
           strerror(errno), given);
    return;
  }
  usable = usable_cpus();
  if (usable <= given) {
    logmsg("cpus usable by jobs: %d", usable);
    return;
  }
  /* One of the loader's CPUs is left to the system and the other payloads
     that live there: a job on each of them gains nothing (probe 9). */
  g_fast_mask = loader_mask;
  g_fast_slots = given > 1 ? given - 1 : 1;
  logmsg("cpus usable by jobs: %d (the loader gave %d); %d jobs at a time "
         "get the loader's cpus",
         usable, given, g_fast_slots);
}
#endif

/* Payload threads on the console are SCHED_FIFO, all at priority 700 in a
   range of 256 to 767 where the larger number gives way (probes 10 and
   11). A busy thread keeps its CPU: another thread of the same priority
   that wakes up there waits, for seconds if it has to. That is how script
   jobs stalled the daemon's own accept loop. So a script runs below
   everything that has the default priority.

   Not at the bottom, though. Something on the console runs at 750 and
   takes about half of any CPU that only lower threads are using, so a job
   at 751 or more runs at half speed. 749 is just above it. Whatever that
   is, connections to the console stall when it gets no CPU at all, so a
   script also pauses now and then to give it a turn: see YIELD_MS in
   script.c. */
/* Moves the calling thread to JOB_PRIORITY and returns the priority it
   had, or -1 if nothing was changed. */
static int job_priority_lower(void) {
#ifdef __PROSPERO__
  struct sched_param sp;
  int policy, was;

  if (pthread_getschedparam(pthread_self(), &policy, &sp)) return -1;
  was = sp.sched_priority;
  sp.sched_priority = JOB_PRIORITY;
  if (sp.sched_priority <= was) return -1;
  if (pthread_setschedparam(pthread_self(), policy, &sp)) {
    logmsg("script: could not lower the thread priority: %s", strerror(errno));
    return -1;
  }
  return was;
#else
  return -1;
#endif
}

static void job_priority_restore(int was) {
#ifdef __PROSPERO__
  struct sched_param sp;
  int policy;

  if (was < 0 || pthread_getschedparam(pthread_self(), &policy, &sp)) return;
  sp.sched_priority = was;
  pthread_setschedparam(pthread_self(), policy, &sp);
#else
  (void)was;
#endif
}

struct script_job {
  int cfd;
  int *narrowed; /* the connection's thread is confined to the fast CPUs */
  int has_slot;
  struct outbuf *stream; /* send the output as it comes; NULL: at the end */
};

/* Takes a fast slot for the job if one is free, or in any case if force. */
static void fast_slot_take(struct script_job *sj, int force) {
  int taken = 0;

  if (!g_fast_slots || sj->has_slot) return;
  pthread_mutex_lock(&g_lock);
  if (force || g_fast_busy < g_fast_slots) {
    g_fast_busy++;
    taken = 1;
  }
  pthread_mutex_unlock(&g_lock);
  if (!taken) return;

  sj->has_slot = 1;
  if (*sj->narrowed) return;
  *sj->narrowed = 1;
#ifdef __PROSPERO__
  if (cpuset_setaffinity(CPU_LEVEL_WHICH, CPU_WHICH_TID, -1, CPU_MASK_SIZE,
                         (cpuset_t *)&g_fast_mask))
    logmsg("script: could not move to the fast cpus: %s", strerror(errno));
#endif
}

static void fast_slot_release(struct script_job *sj) {
  if (!sj->has_slot) return;
  pthread_mutex_lock(&g_lock);
  g_fast_busy--;
  pthread_mutex_unlock(&g_lock);
  sj->has_slot = 0;
}

/* -------------------------------------------------------------- script */

/* Polled a few times a second while a script runs. */
static int script_cancelled(void *arg) {
  struct script_job *sj = arg;

  if (g_fast_slots && !sj->has_slot) {
    fast_slot_take(sj, 0);
    if (sj->has_slot) logmsg("script: moved to the fast cpus");
  }
  /* A client that does not take the output is as good as gone. */
  if (sj->stream && stream_output(sj->cfd, sj->stream)) return 1;
  return client_gone(sj->cfd);
}

static int handle_script(int cfd, uint32_t len, int *narrowed, int stream) {
  struct script_job sj = {.cfd = cfd, .narrowed = narrowed};
  uint8_t head[8];
  struct script_opts opts = {0};
  struct script_outcome res;
  struct outbuf out = {0};
  uint32_t mem_mb, src_len;
  uint8_t flags = PS5D_RES_EXIT_KNOWN;
  int64_t started;
  char *src;
  int rc, priority;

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
  opts.cancel_arg = &sj;
  if (stream) sj.stream = &out;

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
  fast_slot_take(&sj, *narrowed);
  started = ps5d_now_ms();
  logmsg("script: started, source=%u bytes, timeout=%u ms, memory=%u MiB%s",
         src_len, opts.timeout_ms, mem_mb,
         !g_fast_slots ? "" : sj.has_slot ? ", fast cpus" : ", any cpu");
  priority = job_priority_lower();
  script_run(src, src_len, &opts, &out, &res);
  job_priority_restore(priority);
  fast_slot_release(&sj);
  job_end();
  free(src);

  if (res.timed_out) flags |= PS5D_RES_TIMED_OUT;
  if (out.truncated) flags |= PS5D_RES_TRUNCATED;
  logmsg("script: %s after %lld ms, exit=%d, output=%zu bytes%s",
         res.cancelled ? "client left" : res.timed_out ? "timed out" : "finished",
         (long long)(ps5d_now_ms() - started), res.exit_code, out.len,
         out.truncated ? " (truncated)" : "");

  rc = res.cancelled ? -1
                     : send_result(cfd, flags, res.exit_code, out.data + out.sent, out.len - out.sent);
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

/* ------------------------------------------------------------ download */

static int handle_download(int cfd, uint32_t len) {
  uint8_t buf[IO_CHUNK];
  uint8_t plen_be[2];
  uint8_t hdr[5];
  char path[PS5D_MAX_PATH];
  struct stat st;
  unsigned plen;
  uint64_t left;
  int fd;

  if (len < 2) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "download: payload too short");
  }
  if (read_full(cfd, plen_be, 2)) return -1;
  plen = (plen_be[0] << 8) | plen_be[1];
  len -= 2;
  if (plen == 0 || plen >= sizeof(path) || plen != len) {
    if (discard(cfd, len)) return -1;
    return send_error(cfd, "download: bad path length %u", plen);
  }
  if (read_full(cfd, path, plen)) return -1;
  path[plen] = '\0';

  if (strlen(path) != plen || !ps5d_path_ok(path))
    return send_error(cfd, "download: path must be a file inside %s", g_root);

  /* Non-blocking, so that a FIFO someone left there cannot hold the
     connection; it makes no difference to a regular file. */
  fd = open(path, O_RDONLY | O_NONBLOCK);
  if (fd < 0) return send_error(cfd, "download: cannot open %s: %s", path, strerror(errno));
  if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
    close(fd);
    return send_error(cfd, "download: %s is not a regular file", path);
  }
  if ((uint64_t)st.st_size > PS5D_MAX_DOWNLOAD) {
    close(fd);
    return send_error(cfd, "download: %s has %llu bytes, more than the %u MiB that one download carries",
                      path, (unsigned long long)st.st_size, PS5D_MAX_DOWNLOAD >> 20);
  }

  /* The length goes out before the bytes, so from here on the only way to
     report a problem is to close the connection. */
  left = (uint64_t)st.st_size;
  put_be32(hdr, (uint32_t)(1 + left));
  hdr[4] = PS5D_FILE;
  if (write_full(cfd, hdr, sizeof(hdr))) {
    close(fd);
    return -1;
  }
  while (left) {
    ssize_t n = read(fd, buf, left < sizeof(buf) ? (size_t)left : sizeof(buf));

    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      logmsg("download: %s: %s, connection closed", path,
             n ? strerror(errno) : "the file got shorter");
      close(fd);
      return -1;
    }
    if (write_full(cfd, buf, (size_t)n)) {
      close(fd);
      return -1;
    }
    left -= (uint64_t)n;
  }
  close(fd);
  logmsg("download: %s, %llu bytes", path, (unsigned long long)st.st_size);
  return 0;
}

/* -------------------------------------------------------------- status */

#ifdef __PROSPERO__
/* A daemon whose listening socket died cannot be asked to shut down over
   TCP, and it would sit there holding a CPU set and memory. Shortly after
   start, kill any other process that carries our name. The delay lets a
   predecessor that was asked politely finish its replies and exit. */
static void *reap_stale_instances(void *arg) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t size = 0;
  char *buf, *p;

  (void)arg;
  sleep(10);
  if (sysctl(mib, 4, NULL, &size, NULL, 0)) return NULL;
  size += size / 4;
  if (!(buf = malloc(size))) return NULL;
  if (!sysctl(mib, 4, buf, &size, NULL, 0)) {
    for (p = buf; p < buf + size;) {
      struct kinfo_proc *ki = (struct kinfo_proc *)p;
      if (ki->ki_structsize <= 0) break;
      p += ki->ki_structsize;
      if (ki->ki_pid != getpid() && !strcmp(ki->ki_comm, PROC_NAME)) {
        logmsg("killing stale daemon, pid %d: %s", ki->ki_pid,
               kill(ki->ki_pid, SIGKILL) ? strerror(errno) : "done");
      }
    }
  }
  free(buf);
  return NULL;
}
#endif

struct sysinfo {
  int ncpu, ncpu_usable, cpu_temp, soc_temp, cpu_freq_mhz;
  int has_ncpu, has_ncpu_usable, has_cpu_temp, has_soc_temp, has_cpu_freq, has_load;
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
    v = usable_cpus();
    if (v > 0) {
      si->ncpu_usable = v;
      si->has_ncpu_usable = 1;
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
      si->ncpu = si->ncpu_usable = (int)n;
      si->has_ncpu = si->has_ncpu_usable = 1;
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
  int conns, jobs_active, fast_busy;
  unsigned long jobs_total;

  if (discard(cfd, len)) return -1;
  read_sysinfo(&si);

  pthread_mutex_lock(&g_lock);
  conns = g_conns + g_status_conns;
  jobs_active = g_jobs_active;
  jobs_total = g_jobs_total;
  fast_busy = g_fast_busy;
  pthread_mutex_unlock(&g_lock);

  off += snprintf(js + off, sizeof(js) - off,
                  "{\"version\":\"%s\",\"quickjs\":\"%s\",", PS5D_VERSION,
                  script_engine_version());
  off = json_num(js, sizeof(js), off, "pid", 1, getpid());
  off = json_num(js, sizeof(js), off, "uptime_s", 1, (long long)(time(NULL) - g_started));
  off = json_num(js, sizeof(js), off, "ncpu", si.has_ncpu, si.ncpu);
  off = json_num(js, sizeof(js), off, "ncpu_usable", si.has_ncpu_usable, si.ncpu_usable);
  off = json_num(js, sizeof(js), off, "fast_slots", g_fast_slots > 0, g_fast_slots);
  off = json_num(js, sizeof(js), off, "fast_slots_busy", g_fast_slots > 0, fast_busy);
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

static int handle_shutdown(int fd, uint32_t len) {
  static const char bye[] = "shutting down\n";

  logmsg("shutdown requested");
  g_stop = 1;
  if (discard(fd, len)) return -1;
  return send_result(fd, PS5D_RES_EXIT_KNOWN, 0, bye, sizeof(bye) - 1);
}

/* A connection accepted while PS5D_MAX_CONNS others are open. With every
   regular connection running a job, this is how a client can still ask
   how the console is doing, or stop the daemon. It serves nothing else:
   another request is refused as busy, unread, and the connection closed. */
static void *status_conn_main(void *arg) {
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
    if (hdr[4] == PS5D_STATUS) {
      rc = handle_status(fd, len);
    } else if (hdr[4] == PS5D_SHUTDOWN) {
      rc = handle_shutdown(fd, len);
    } else {
      int64_t until = ps5d_now_ms() + 1000;
      struct timeval tv = {0, 200 * 1000};
      uint8_t junk[4096];

      send_error(fd, "busy: %d connections already open, only status is answered", PS5D_MAX_CONNS);
      /* The client is still sending its request. Closing now would reset
         the connection and could cost it the reply, so take what it sends
         for a moment first. */
      shutdown(fd, SHUT_WR);
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
      while (ps5d_now_ms() < until && recv(fd, junk, sizeof(junk), 0) > 0) {
      }
      break;
    }
    if (rc || g_stop) break;
  }

  close(fd);
  pthread_mutex_lock(&g_lock);
  g_status_conns--;
  pthread_mutex_unlock(&g_lock);
  return NULL;
}

static void *conn_main(void *arg) {
  int fd = (int)(intptr_t)arg;
  int narrowed = 0; /* see "cpu placement" */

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
      case PS5D_EXEC_STREAM:
        rc = handle_exec(fd, len, hdr[4] == PS5D_EXEC_STREAM);
        break;
      case PS5D_EXEC_FILE:
      case PS5D_EXEC_FILE_STREAM:
        rc = handle_exec_file(fd, len, hdr[4] == PS5D_EXEC_FILE_STREAM);
        break;
      case PS5D_SCRIPT:
      case PS5D_SCRIPT_STREAM:
        rc = handle_script(fd, len, &narrowed, hdr[4] == PS5D_SCRIPT_STREAM);
        break;
      case PS5D_UPLOAD:
        rc = handle_upload(fd, len);
        break;
      case PS5D_DOWNLOAD:
        rc = handle_download(fd, len);
        break;
      case PS5D_STATUS:
        rc = handle_status(fd, len);
        break;
      case PS5D_SHUTDOWN:
        rc = handle_shutdown(fd, len);
        break;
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

/* Replace a listening socket that stopped working. Blocks until a new one
   is listening or the daemon is told to stop; returns -1 in that case. */
static int reopen_listener(int old) {
  int fd, logged = 0;

  if (old >= 0) close(old);
  while (!g_stop) {
    fd = try_listen(g_port);
    if (fd >= 0) {
      logmsg("listening again on port %d", g_port);
      return fd;
    }
    if (!logged) {
      logmsg("cannot listen on port %d yet: %s; retrying", g_port, strerror(errno));
      logged = 1;
    }
    sleep(2);
  }
  return -1;
}

#ifndef __PROSPERO__
/* Test hook, PC build only: SIGUSR1 breaks the listening socket the way a
   network reset does on the console, so the tests can check recovery. */
static void break_listener(int sig) {
  (void)sig;
  if (g_srv >= 0) shutdown(g_srv, SHUT_RDWR);
}
#endif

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
  int srv, i, accept_failures = 0;

  signal(SIGPIPE, SIG_IGN);
#ifndef __PROSPERO__
  signal(SIGUSR1, break_listener);
#endif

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
  g_loader_pid = getppid();
  printf("ps5d %s listening on port %d (loader port %d, upload root %s)\n",
         PS5D_VERSION, g_port, g_loader_port, g_root);
  fflush(stdout);

#ifdef __PROSPERO__
  syscall(SYS_thr_set_name, -1, PROC_NAME);
  printf("log: %s\n", LOG_FILE);
  fflush(stdout);
  detach_stdio();
#endif
  logmsg("ps5d %s started, pid %d, port %d", PS5D_VERSION, getpid(), g_port);
#ifdef __PROSPERO__
  setup_cpus();
#endif
  /* For the tests: the PC has no slow CPUs, but the books can be kept. */
  g_fast_slots = env_int("PS5D_FAST_SLOTS", g_fast_slots);

  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_attr_setstacksize(&attr, CONN_STACK_SIZE))
    logmsg("warning: could not set the worker stack size; deep recursion in a "
           "script may crash the daemon");

#ifdef __PROSPERO__
  {
    pthread_t reaper;
    pthread_create(&reaper, &attr, reap_stale_instances, NULL);
  }
#endif

  g_srv = srv;
  pf.fd = srv;
  pf.events = POLLIN;
  while (!g_stop) {
    struct timeval tv = {.tv_sec = PS5D_IDLE_TIMEOUT_S, .tv_usec = 0};
    pthread_t tid;
    int cfd = -1, busy, status_only, r, broken = 0;
    const char *why = "";

    /* The listening socket can die under us: on the console it does when
       the network is reset, for instance around rest mode. Without this
       the loop would spin on the dead socket forever. */
    pf.revents = 0;
    r = poll(&pf, 1, 500);
    if (r == 0 || (r < 0 && errno == EINTR)) continue;
    if (r < 0) {
      broken = 1;
      why = strerror(errno);
    } else if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      broken = 1;
      why = "socket error";
    } else {
      cfd = accept(srv, NULL, NULL);
      if (cfd < 0 && errno != EINTR && ++accept_failures >= 5) {
        broken = 1;
        why = strerror(errno);
      }
    }
    if (broken) {
      logmsg("the listening socket stopped working (%s); reopening it", why);
      g_srv = srv = reopen_listener(srv);
      pf.fd = srv;
      accept_failures = 0;
      continue;
    }
    if (cfd < 0) {
      usleep(100 * 1000); /* never spin on a failing accept */
      continue;
    }
    accept_failures = 0;

    no_sigpipe(cfd);
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    pthread_mutex_lock(&g_lock);
    status_only = g_conns >= PS5D_MAX_CONNS;
    busy = status_only && g_status_conns >= PS5D_STATUS_CONNS;
    if (!status_only) g_conns++;
    else if (!busy) g_status_conns++;
    pthread_mutex_unlock(&g_lock);

    if (busy) {
      send_error(cfd, "busy: %d connections already open", PS5D_MAX_CONNS + PS5D_STATUS_CONNS);
      close(cfd);
      continue;
    }
    if (status_only) {
      /* These are few and meant for one quick question: do not let an
         idle one hold its place for long. */
      struct timeval brief = {STATUS_CONN_IDLE_S, 0};
      setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &brief, sizeof(brief));
    }
    if (pthread_create(&tid, &attr, status_only ? status_conn_main : conn_main, (void *)(intptr_t)cfd)) {
      send_error(cfd, "cannot start a worker thread");
      close(cfd);
      pthread_mutex_lock(&g_lock);
      if (status_only) g_status_conns--;
      else g_conns--;
      pthread_mutex_unlock(&g_lock);
    }
  }
  g_srv = -1;
  if (srv >= 0) close(srv);

  /* Give open connections a moment to finish their reply. */
  for (i = 0; i < 50; i++) {
    int conns;
    pthread_mutex_lock(&g_lock);
    conns = g_conns + g_status_conns;
    pthread_mutex_unlock(&g_lock);
    if (!conns) break;
    usleep(100 * 1000);
  }

  logmsg("ps5d stopped");
  return 0;
}
