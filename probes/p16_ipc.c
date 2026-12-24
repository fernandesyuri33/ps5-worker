/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 16: the plumbing an event loop such as libuv needs, inside one
   process: pipes, socket pairs, Unix-domain sockets, the kqueue filters
   beyond the ones the daemon already uses, and loading a shared library
   of our own at run time (what a Node.js native addon is).
   Acts on this process only. The library is probes/lib_p16.so, uploaded
   to /data/ps5-worker/ before the probe runs. */

#include <sys/types.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define LIB_PATH "/data/ps5-worker/lib_p16.so"
#define SOCK_PATH "/data/ps5-worker/p16.sock"

static void report(const char *what, int ok) {
  if (ok)
    printf("  %s: ok\n", what);
  else
    printf("  %s: FAILED (%s, errno %d)\n", what, strerror(errno), errno);
}

/* Reads up to n bytes, waiting at most half a second. */
static ssize_t read_soon(int fd, char *buf, size_t n) {
  struct pollfd pfd = {fd, POLLIN, 0};
  if (poll(&pfd, 1, 500) <= 0) {
    errno = ETIMEDOUT;
    return -1;
  }
  return read(fd, buf, n);
}

static int round_trip(int wr, int rd) {
  char buf[8] = {0};
  if (write(wr, "hello", 5) != 5) return 0;
  if (read_soon(rd, buf, sizeof(buf)) != 5) return 0;
  return memcmp(buf, "hello", 5) == 0;
}

static void pipes(void) {
  int p[2] = {-1, -1}, q[2] = {-1, -1};
  char buf[8];
  int ok;

  printf("Pipes:\n");
  ok = pipe(p) == 0;
  report("pipe()", ok);
  if (ok) {
    report("write then read through the pipe", round_trip(p[1], p[0]));
    ok = fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL, 0) | O_NONBLOCK) == 0;
    report("O_NONBLOCK on the read end", ok);
    ok = read(p[0], buf, sizeof(buf)) < 0 && errno == EAGAIN;
    report("empty non-blocking read gives EAGAIN", ok);
    ok = fcntl(p[0], F_SETFD, FD_CLOEXEC) == 0 && (fcntl(p[0], F_GETFD, 0) & FD_CLOEXEC);
    report("FD_CLOEXEC", ok);
    ok = dup2(p[1], 200) == 200;
    report("dup2 to descriptor 200", ok);
    if (ok) {
      report("write through the duplicate", round_trip(200, p[0]));
      close(200);
    }
    close(p[1]);
    ok = read_soon(p[0], buf, sizeof(buf)) == 0;
    report("read gives end-of-file after the write end closes", ok);
    close(p[0]);
  }
  ok = pipe2(q, O_CLOEXEC | O_NONBLOCK) == 0;
  report("pipe2(O_CLOEXEC | O_NONBLOCK)", ok);
  if (ok) {
    close(q[0]);
    close(q[1]);
  }
}

static void socket_pairs(void) {
  int sv[2] = {-1, -1};
  int ok;

  printf("Socket pairs:\n");
  ok = socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0;
  report("socketpair(AF_UNIX, SOCK_STREAM)", ok);
  if (ok) {
    report("first to second", round_trip(sv[0], sv[1]));
    report("second to first", round_trip(sv[1], sv[0]));
    close(sv[0]);
    close(sv[1]);
  }
}

static void unix_socket(void) {
  struct sockaddr_un sun;
  int srv = -1, cli = -1, acc = -1, ok;

  printf("Unix-domain socket at a path:\n");
  memset(&sun, 0, sizeof(sun));
  sun.sun_len = sizeof(sun);
  sun.sun_family = AF_UNIX;
  strncpy(sun.sun_path, SOCK_PATH, sizeof(sun.sun_path) - 1);
  unlink(SOCK_PATH);

  srv = socket(AF_UNIX, SOCK_STREAM, 0);
  report("socket(AF_UNIX)", srv >= 0);
  if (srv < 0) return;
  ok = bind(srv, (struct sockaddr *)&sun, sizeof(sun)) == 0;
  report("bind to " SOCK_PATH, ok);
  if (ok) {
    ok = listen(srv, 4) == 0;
    report("listen", ok);
  }
  if (ok) {
    cli = socket(AF_UNIX, SOCK_STREAM, 0);
    ok = cli >= 0 && connect(cli, (struct sockaddr *)&sun, sizeof(sun)) == 0;
    report("connect", ok);
  }
  if (ok) {
    struct pollfd pfd = {srv, POLLIN, 0};
    ok = poll(&pfd, 1, 500) > 0 && (acc = accept(srv, NULL, NULL)) >= 0;
    report("accept", ok);
  }
  if (ok) report("client to server", round_trip(cli, acc));
  if (acc >= 0) close(acc);
  if (cli >= 0) close(cli);
  close(srv);
  unlink(SOCK_PATH);
}

static void kqueue_filters(void) {
  struct kevent kev, out;
  struct timespec half = {0, 500 * 1000 * 1000};
  int p[2], kq, ok, fd;

  printf("kqueue filters:\n");
  kq = kqueue();
  report("kqueue()", kq >= 0);
  if (kq < 0) return;

  if (pipe(p) == 0) {
    EV_SET(&kev, p[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
    ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
    report("EVFILT_READ on a pipe: register", ok);
    if (ok) {
      write(p[1], "x", 1);
      ok = kevent(kq, NULL, 0, &out, 1, &half) == 1 && out.filter == EVFILT_READ && out.data == 1;
      report("EVFILT_READ on a pipe: fires with 1 byte waiting", ok);
    }
    EV_SET(&kev, p[1], EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, NULL);
    ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
    report("EVFILT_WRITE on a pipe: register", ok);
    close(p[0]);
    close(p[1]);
  }
  close(kq);
  kq = kqueue();

  EV_SET(&kev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
  ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
  report("EVFILT_USER: register", ok);
  if (ok) {
    EV_SET(&kev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0 && kevent(kq, NULL, 0, &out, 1, &half) == 1 &&
         out.filter == EVFILT_USER;
    report("EVFILT_USER: trigger and receive", ok);
  }

  EV_SET(&kev, 2, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 50, NULL);
  ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
  report("EVFILT_TIMER: register 50 ms", ok);
  if (ok) {
    ok = kevent(kq, NULL, 0, &out, 1, &half) == 1 && out.filter == EVFILT_TIMER;
    report("EVFILT_TIMER: fires", ok);
  }

  fd = open("/data/ps5-worker/p16.watch", O_CREAT | O_RDWR | O_TRUNC, 0644);
  report("create a file to watch", fd >= 0);
  if (fd >= 0) {
    EV_SET(&kev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE, 0,
           NULL);
    ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
    report("EVFILT_VNODE: register", ok);
    if (ok) {
      write(fd, "x", 1);
      ok = kevent(kq, NULL, 0, &out, 1, &half) == 1 && out.filter == EVFILT_VNODE;
      report("EVFILT_VNODE: fires on a write", ok);
    }
    close(fd);
    unlink("/data/ps5-worker/p16.watch");
  }

  EV_SET(&kev, SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
  ok = kevent(kq, &kev, 1, NULL, 0, NULL) == 0;
  report("EVFILT_SIGNAL: register (not raised)", ok);
  close(kq);
}

static void own_library(void) {
  struct stat st;
  void *lib;
  int (*answer)(void);
  int (*length)(const char *);
  int (*pid)(void);

  printf("A shared library of our own, loaded at run time:\n");
  if (stat(LIB_PATH, &st)) {
    printf("  %s is not on the console: upload it first\n", LIB_PATH);
    return;
  }
  lib = dlopen(LIB_PATH, RTLD_NOW);
  if (!lib) {
    printf("  dlopen: FAILED: %s\n", dlerror());
    return;
  }
  printf("  dlopen: ok\n");
  answer = dlsym(lib, "p16_answer");
  length = dlsym(lib, "p16_length");
  pid = dlsym(lib, "p16_pid");
  if (!answer || !length || !pid) {
    printf("  dlsym: FAILED: %s\n", dlerror());
  } else {
    printf("  dlsym: ok\n");
    printf("  a plain function: returned %d, expected 42\n", answer());
    printf("  a function that calls the C library: returned %d, expected 5\n", length("hello"));
    printf("  a function that calls the kernel library: returned %d, expected %d\n", pid(),
           (int)getpid());
  }
  if (dlclose(lib))
    printf("  dlclose: FAILED: %s\n", dlerror());
  else
    printf("  dlclose: ok\n");
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  pipes();
  socket_pairs();
  unix_socket();
  kqueue_filters();
  own_library();
  printf("done\n");
  return 0;
}
