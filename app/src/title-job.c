/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Runs one Node job sent over the network, then starts the app again.

   A client connects to port 9079 and sends the job as text: one argument
   per line, then an empty line. The lines are the same as in the arguments
   file of the ps5-worker daemon (src/node_main.cc in the Node port), plus:

     --title-stay     do not start the app again after the job

   and two jobs of the app's own, sent alone:

     --title-reload   only start the app again (after an update)
     --title-check    print what the calls Node depends on answer here

   Everything Node prints comes back on that connection as it is printed,
   and the last line is "\x1eps5-exit CODE".

   As with the daemon, there is no password: use it on a network you trust.

   A title must not end by itself: the console shows an error. So exit(),
   _exit() and abort() are sent here by the linker (--wrap). They report the
   code, and another thread asks the console to load the app again. */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <ifaddrs.h>
#include <sys/file.h>
#include <sys/filio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "title-mem.h"

#define DIR_NAME "/data/ps5-worker/app"
enum { kPort = 9079, kJobBytes = 65536 };

int main(int, char **); /* Node's */
int title_stdio(const int[3]);
int sceSystemServiceLoadExec(const char *, char *const[]);
int sceKernelAvailableFlexibleMemorySize(size_t *);

char title_status[8][100]; /* what the screen shows */
static char job[kJobBytes];
static char args_path[96];
static int client = -1;
const char *title_args_file(void) { return args_path; }
static int stay;
static volatile int finished; /* 1 once a job ended */
static int log_fd = -1;

void title_log(const char *format, ...) {
  char line[512];
  va_list args;

  va_start(args, format);
  int n = vsnprintf(line, sizeof line - 1, format, args);
  va_end(args);
  if (n < 0) return;
  if (n > (int)sizeof line - 2) n = sizeof line - 2;
  line[n++] = '\n';
  if (log_fd >= 0) write(log_fd, line, (size_t)n);
}

static void send_all(const char *data, size_t size) {
  while (size > 0) {
    ssize_t n = write(client, data, size);
    if (n > 0) {
      data += n;
      size -= (size_t)n;
      continue;
    }
    struct pollfd p = {.fd = client, .events = POLLOUT};
    if (n < 0 && errno != EAGAIN && errno != EINTR) return;
    if (poll(&p, 1, 10000) <= 0) return;
  }
}

/* The job's output: one socket pair for descriptor 1 and one for 2, which
   title-missing.c puts in place of the console's own. A thread carries what
   comes out of the other ends to the client. */
static _Noreturn void finish(int code, const char *how);
static int outputs[2] = {-1, -1};
static pthread_mutex_t outputs_lock = PTHREAD_MUTEX_INITIALIZER;

static int carry(void) {
  static char data[65536];
  int moved = 0;

  pthread_mutex_lock(&outputs_lock);
  for (int i = 1; i >= 0; i--) {
    ssize_t n = recv(outputs[i], data, sizeof data, MSG_DONTWAIT);
    if (n > 0) {
      send_all(data, (size_t)n);
      moved = 1;
    } else if (n == 0 || errno != EAGAIN) {
      static int told;
      if (told++ < 4) title_log("output %d: recv %zd, errno %d", i + 1, n, errno);
    }
  }
  pthread_mutex_unlock(&outputs_lock);
  return moved;
}

static void *carry_thread(void *unused) {
  (void)unused;
  for (;;) {
    struct pollfd p[3] = {{.fd = outputs[0], .events = POLLIN},
                          {.fd = outputs[1], .events = POLLIN},
                          {.fd = client, .events = POLLIN}};
    if (poll(p, 3, -1) <= 0) continue;
    if (carry()) continue;
    char rest[64];
    if (p[2].revents != 0 && !finished &&
        recv(client, rest, sizeof rest, MSG_DONTWAIT | MSG_PEEK) == 0) {
      finish(130, "the client went away");
    }
    usleep(1000);
  }
  return NULL;
}

static void open_stdio(void) {
  pthread_t thread;
  int size = 65536;

  int fds[3] = {open("/dev/null", O_RDONLY), -1, -1};
  for (int i = 0; i < 2; i++) {
    int pair[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
      title_log("socketpair: errno %d", errno);
    }
    setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
    setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    fds[i + 1] = pair[0];
    outputs[i] = pair[1];
  }
  if (title_stdio(fds) != 0) title_log("no stdout: errno %d", errno);
  pthread_create(&thread, NULL, carry_thread, NULL);
}

/* The end of the job, from whichever thread. Does not return. */
static _Noreturn void finish(int code, const char *how) {
  static int once;

  if (__sync_lock_test_and_set(&once, 1) == 0) {
    struct title_mem_stats m;
    size_t flexible = 0;
    char line[64];

    title_mem_get_stats(&m);
    sceKernelAvailableFlexibleMemorySize(&flexible);
    title_log("job ended: %s, code %d; memory: arena %zu MiB, peak in use %zu "
              "MiB, peak backed %zu MiB, refused %lu (last error %x), exec "
              "calls %lu, flexible left %zu KiB",
              how, code, m.arena >> 20, m.peak_committed >> 20,
              m.peak_backed >> 20, m.refused, (unsigned)m.last_error,
              m.exec_calls, flexible >> 10);
    int n = snprintf(line, sizeof line, "\n\x1eps5-exit %d\n", code);
    if (stdout != NULL) fflush(stdout);
    if (outputs[1] >= 0) while (carry()) {}
    if (client >= 0) send_all(line, (size_t)n);
    snprintf(title_status[1], sizeof title_status[1], "JOB ENDED, CODE %d",
             code);
    finished = 1;
  }
  for (;;) sleep(1000);
}

_Noreturn void __wrap_exit(int code) { finish(code, "exit"); }
_Noreturn void __wrap__exit(int code) { finish(code, "_exit"); }
_Noreturn void __wrap__Exit(int code) { finish(code, "_Exit"); }

/* Says where abort() was called: every value on the stack that points into
   the program, as an offset from its start. Look them up in build/title.map
   (tools: where.sh). */
extern void _start(void);
extern char __init_array_start[];
_Noreturn void __wrap_abort(void) {
  unsigned long *stack = __builtin_frame_address(0);
  unsigned long from = (unsigned long)&_start, to = (unsigned long)__init_array_start;
  char line[64];

  for (int i = 0; i < 400; i++) {
    if (stack[i] < from || stack[i] >= to) continue;
    int n = snprintf(line, sizeof line, "abort: stack[%d] offset %lx\n", i,
                     stack[i] - from);
    if (client >= 0) send_all(line, (size_t)n);
    if (log_fd >= 0) write(log_fd, line, (size_t)n);
  }
  finish(134, "abort");
}

/* Where the fault report goes (build.sh gives this name to its write()). */
long title_fault_write(int fd, const void *data, size_t size) {
  (void)fd;
  if (log_fd >= 0) write(log_fd, data, size);
  if (client >= 0) send_all(data, size);
  return (long)size;
}

/* Waits for the end of a job and loads the app again. */
void *title_supervisor(void *unused) {
  (void)unused;
  while (!finished) usleep(20000);
  if (client >= 0) {
    char rest[256];
    struct pollfd p = {.fd = client, .events = POLLIN};

    shutdown(client, SHUT_WR);
    for (int i = 0; i < 50 && poll(&p, 1, 100) >= 0; i++) {
      if ((p.revents & (POLLIN | POLLHUP | POLLERR)) &&
          read(client, rest, sizeof rest) <= 0 && errno != EAGAIN) {
        break;
      }
    }
  }
  if (args_path[0]) unlink(args_path);
  if (stay) {
    title_log("staying, as asked");
    return NULL;
  }
  title_log("loading the app again");
  int rc = sceSystemServiceLoadExec("/app0/eboot.bin", NULL);
  title_log("sceSystemServiceLoadExec returned %x", (unsigned)rc);
  snprintf(title_status[2], sizeof title_status[2],
           "COULD NOT START AGAIN: %X. CLOSE AND OPEN THE APP.", (unsigned)rc);
  return NULL;
}

/* What the console's functions answer in a title; for debugging. */
static void say(const char *what, long result) {
  char line[128];
  int code = errno;
  int n = snprintf(line, sizeof line, "%-22s %ld, errno %d\n", what, result, code);

  send_all(line, (size_t)n);
  errno = 0;
}
int pipe2(int *, int);
int sceKernelGetdents(int, char *, int);
extern const struct title_import { const char *name; const void *address; } title_imports[];
static void title_check(void) {
  int p[2] = {-1, -1};
  char c = 0, line[128];
  FILE *f;

  errno = 0;
  say("pipe", pipe(p));
  say("F_SETFD", fcntl(p[0], F_SETFD, FD_CLOEXEC));
  say("F_GETFD", fcntl(p[0], F_GETFD));
  say("F_GETFL", fcntl(p[0], F_GETFL));
  say("F_SETFL", fcntl(p[0], F_SETFL, O_NONBLOCK));
  say("FIOCLEX", ioctl(p[0], FIOCLEX));
  int on = 1;
  say("FIONBIO", ioctl(p[0], FIONBIO, &on));
  say("write", write(p[1], &c, 1));
  say("read", read(p[0], &c, 1));
  say("read empty", read(p[0], &c, 1));
  say("F_DUPFD_CLOEXEC", fcntl(p[0], F_DUPFD_CLOEXEC, 20));
  say("pipe2 cloexec", pipe2(p, O_CLOEXEC));
  say("pipe2 both", pipe2(p, O_CLOEXEC | O_NONBLOCK));
  say("open cloexec", open("/dev/null", O_RDWR | O_CLOEXEC));
  say("open urandom", open("/dev/urandom", O_RDONLY));
  say("socket cloexec", socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  f = fdopen(1, "w");
  say("fdopen", f != NULL);
  if (f != NULL) {
    say("fprintf to it", fprintf(f, "text through fdopen\n"));
    say("fflush", fflush(f));
  }
  say("fprintf stderr", fprintf(stderr, "text through stderr\n"));
  say("fflush", fflush(stderr));
  say("printf", printf("text through printf\n"));
  puts("text through puts");
  say("write 2", write(2, "text to 2\n", 10));
  struct stat info;
  int dir;
  say("open dir", dir = open("/data/ps5-node", O_RDONLY));
  say("fdopendir", fdopendir(dir) != NULL);
  say("open O_DIRECTORY", dir = open("/data/ps5-node", O_RDONLY | O_DIRECTORY));
  say("fdopendir", fdopendir(dir) != NULL);
  static char entries[65536] __attribute__((aligned(16)));
  long base = 0;
  int got = sceKernelGetdents(dir, entries, sizeof entries);
  say("sceKernelGetdents", got);
  for (int at = 0, k = 0; at < got && k < 6; k++) {
    struct dirent *e = (struct dirent *)(entries + at);
    int m = snprintf(line, sizeof line, "  dents fileno %lu reclen %d type %d %s\n", (unsigned long)e->d_fileno, e->d_reclen, e->d_type, e->d_name);
    send_all(line, (size_t)m);
    if (e->d_reclen == 0) break;
    at += e->d_reclen;
  }
  got = getdirentries(open("/data/ps5-node/tmp", O_RDONLY), entries, sizeof entries, &base);
  say("getdirentries dents", got);
  say("open O_NOFOLLOW", open("/data/ps5-node", O_RDONLY | O_NOFOLLOW));
  say("opendir", opendir("/data/ps5-node") != NULL);
  say("file O_DIRECTORY", open("/data/ps5-node/tmp/unpack.js", O_RDONLY | O_DIRECTORY));
  int two[2] = {-1, -1}, tcp = socket(AF_INET, SOCK_STREAM, 0);
  say("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, two));
  say("pair F_GETFL", fcntl(two[0], F_GETFL));
  say("pair FIONBIO", ioctl(two[0], FIONBIO, &on));
  say("pair F_SETFL", fcntl(two[0], F_SETFL, O_NONBLOCK));
  say("pair SO_NOSIGPIPE", setsockopt(two[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on));
  say("pair SO_NBIO", setsockopt(two[0], SOL_SOCKET, 0x1200, &on, sizeof on));
  say("pair flags after", fcntl(two[0], F_GETFL));
  say("tcp F_GETFL", fcntl(tcp, F_GETFL));
  say("tcp FIONBIO", ioctl(tcp, FIONBIO, &on));
  say("tcp F_SETFL", fcntl(tcp, F_SETFL, O_NONBLOCK));
  say("tcp SO_NBIO", setsockopt(tcp, SOL_SOCKET, 0x1200, &on, sizeof on));
  say("tcp flags after", fcntl(tcp, F_GETFL));
  int accepted_socket = client;
  say("client F_GETFL", fcntl(accepted_socket, F_GETFL));
  /* The other calls that take a path or a file, on a scratch folder. */
#define T "/data/ps5-worker/app/check"
  mkdir(T, 0777);
  int out = open(T "/a", O_RDWR | O_CREAT | O_TRUNC, 0644);
  struct timeval when[2] = {{1000000000, 0}, {1000000000, 0}};
  say("ftruncate", ftruncate(out, 100));
  say("pwrite", pwrite(out, "xyz", 3, 10));
  say("pread", pread(out, line, 3, 10));
  say("fsync", fsync(out));
  say("fdatasync", fdatasync(out));
  say("futimes", futimes(out, when));
  say("fchmod", fchmod(out, 0600));
  say("fstat", fstat(out, &info));
  say("size", (long)info.st_size);
  say("lseek", (long)lseek(out, 0, SEEK_END));
  say("utimes", utimes(T "/a", when));
  say("chmod", chmod(T "/a", 0644));
  say("rename", rename(T "/a", T "/b"));
  say("access", access(T "/b", R_OK));
  say("truncate", truncate(T "/b", 5));
  say("flock", flock(out, LOCK_EX | LOCK_NB));
  say("unlink", unlink(T "/b"));
  say("rmdir", rmdir(T));
  say("stat gone", stat(T, &info));
  say("mmap file", mmap(NULL, 100, PROT_READ, MAP_PRIVATE, open("/data/ps5-node/tmp/unpack.js", O_RDONLY), 0) != MAP_FAILED);
  say("gethostname", gethostname(line, sizeof line));
  say("getifaddrs", getifaddrs(&(struct ifaddrs *){0}));
  say("getrusage", getrusage(RUSAGE_SELF, &(struct rusage){0}));
  say("sysconf cpus", sysconf(_SC_NPROCESSORS_ONLN));
  say("pthread_setname", 0);
  say("stat .", stat(".", &info));
  say("chdir /data/ps5-node", chdir("/data/ps5-node"));
  say("stat tmp (relative)", stat("tmp", &info));
  say("open tmp/unpack.js", open("tmp/unpack.js", O_RDONLY));
  /* Where each function taken from the console ended up. */
  for (const struct title_import *i = title_imports; i->name; i++) {
    int n = snprintf(line, sizeof line, "import %s %lx\n", i->name,
                     (unsigned long)i->address);
    send_all(line, (size_t)n);
  }
}

/* Takes one job from the network. Returns 0 when there is one. */
static int take_job(int listener) {
  struct sockaddr_in peer;
  socklen_t peer_size = sizeof peer;
  size_t have = 0;
  int fd = accept(listener, (struct sockaddr *)&peer, &peer_size);

  if (fd < 0) {
    title_log("accept: errno %d", errno);
    sleep(1);
    return -1;
  }
  for (;;) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (have == sizeof job - 1 || poll(&p, 1, 5000) <= 0) break;
    ssize_t n = read(fd, job + have, sizeof job - 1 - have);
    if (n <= 0) break;
    have += (size_t)n;
    job[have] = 0;
    char *end = strstr(job, "\n\n");
    if (end == NULL) continue;
    end[1] = 0;

    char *option = strstr(job, "--title-stay\n");
    if (option == job || (option != NULL && option[-1] == '\n')) {
      stay = 1;
      memmove(option, option + 13, strlen(option + 13) + 1);
    }
    /* Node's launcher looks for a file named after the client's port. */
    snprintf(args_path, sizeof args_path, DIR_NAME "/%u.args",
             (unsigned)ntohs(peer.sin_port));
    int out = open(args_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) {
      title_log("%s: errno %d", args_path, errno);
      break;
    }
    size_t size = strlen(job);
    ssize_t wrote = write(out, job, size);
    close(out);
    if (wrote != (ssize_t)size) break;
    client = fd;
    return 0;
  }
  title_log("a connection without a whole job");
  close(fd);
  return -1;
}

void *title_job(void *unused) {
  struct sockaddr_in at = {.sin_family = AF_INET,
                           .sin_port = htons(kPort),
                           .sin_addr.s_addr = htonl(INADDR_ANY)};
  int on = 1;

  (void)unused;
  mkdir(DIR_NAME, 0777);
  /* Leaves 0, 1 and 2 taken, so that no other file gets those numbers. */
  do {
    log_fd = open(DIR_NAME "/app.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
  } while (log_fd >= 0 && log_fd <= 2);
  title_log("--- started, time %ld", (long)time(NULL));

  int listener = socket(AF_INET, SOCK_STREAM, 0);
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  int rc = bind(listener, (struct sockaddr *)&at, sizeof at);
  for (int i = 0; rc != 0 && i < 60; i++) {
    title_log("bind: errno %d", errno);
    sleep(1);
    rc = bind(listener, (struct sockaddr *)&at, sizeof at);
  }
  if (rc != 0 || listen(listener, 4) != 0) {
    snprintf(title_status[1], sizeof title_status[1], "NO NETWORK: ERRNO %d",
             errno);
    return NULL;
  }
  snprintf(title_status[1], sizeof title_status[1], "READY, PORT %d", kPort);
  title_log("ready");
  while (take_job(listener) != 0) {}
  close(listener);

  open_stdio();

  snprintf(title_status[1], sizeof title_status[1], "RUNNING A JOB");
  title_log("job: %.300s", job);
  if (strcmp(job, "--title-reload\n") == 0) finish(0, "reload");
  if (strcmp(job, "--title-check\n") == 0) {
    title_check();
    finish(0, "check");
  }
  finish(main(0, NULL), "main returned");
}
