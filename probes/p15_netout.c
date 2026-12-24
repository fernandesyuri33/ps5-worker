/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 15: can a payload reach the internet, and resolve names?
   Everything a Node.js runtime on the console would fetch (packages, API
   calls) needs outbound TCP and DNS. The probe opens a TCP connection to a
   literal public address, resolves two public names with getaddrinfo, and
   reads the status line of a plain HTTP reply. It sends nothing but that
   one request line. Every step has a time limit. */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define STEP_TIMEOUT_MS 6000

static double now_ms(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

/* Returns a connected socket, or -1 with errno set. */
static int connect_to(const struct sockaddr *sa, socklen_t len, const char *label) {
  double t0 = now_ms();
  struct pollfd pfd;
  int err = 0;
  socklen_t errlen = sizeof(err);
  int fd = socket(sa->sa_family, SOCK_STREAM, 0);

  if (fd < 0) {
    printf("  %s: socket: %s (errno %d)\n", label, strerror(errno), errno);
    return -1;
  }
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  if (connect(fd, sa, len) && errno != EINPROGRESS) {
    printf("  %s: connect: %s (errno %d)\n", label, strerror(errno), errno);
    close(fd);
    return -1;
  }
  pfd.fd = fd;
  pfd.events = POLLOUT;
  pfd.revents = 0;
  if (poll(&pfd, 1, STEP_TIMEOUT_MS) <= 0) {
    printf("  %s: connect: no answer in %d ms\n", label, STEP_TIMEOUT_MS);
    close(fd);
    return -1;
  }
  getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen);
  if (err) {
    printf("  %s: connect: %s (errno %d)\n", label, strerror(err), err);
    close(fd);
    return -1;
  }
  printf("  %s: connected in %.0f ms\n", label, now_ms() - t0);
  return fd;
}

static void literal_address(const char *ip, int port) {
  struct sockaddr_in sin;
  char label[64];
  int fd;

  memset(&sin, 0, sizeof(sin));
  sin.sin_len = sizeof(sin);
  sin.sin_family = AF_INET;
  sin.sin_port = htons(port);
  inet_pton(AF_INET, ip, &sin.sin_addr);
  snprintf(label, sizeof(label), "%s:%d", ip, port);
  fd = connect_to((struct sockaddr *)&sin, sizeof(sin), label);
  if (fd >= 0) close(fd);
}

/* Resolves the name, connects to its first IPv4 address. Returns the
   socket or -1. */
static int by_name(const char *name, const char *port) {
  struct addrinfo hints, *res = NULL, *ai;
  char text[INET6_ADDRSTRLEN], label[128];
  double t0 = now_ms();
  int rc, fd = -1, count = 0;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  rc = getaddrinfo(name, port, &hints, &res);
  if (rc) {
    printf("  getaddrinfo(%s): failed after %.0f ms: %s (code %d, errno %d)\n", name,
           now_ms() - t0, gai_strerror(rc), rc, errno);
    return -1;
  }
  for (ai = res; ai; ai = ai->ai_next) count++;
  printf("  getaddrinfo(%s): %d address(es) in %.0f ms\n", name, count, now_ms() - t0);
  for (ai = res; ai; ai = ai->ai_next) {
    const void *addr;
    if (ai->ai_family == AF_INET)
      addr = &((struct sockaddr_in *)ai->ai_addr)->sin_addr;
    else if (ai->ai_family == AF_INET6)
      addr = &((struct sockaddr_in6 *)ai->ai_addr)->sin6_addr;
    else
      continue;
    inet_ntop(ai->ai_family, addr, text, sizeof(text));
    printf("    %s %s\n", ai->ai_family == AF_INET ? "IPv4" : "IPv6", text);
  }
  for (ai = res; ai; ai = ai->ai_next) {
    if (ai->ai_family != AF_INET) continue;
    snprintf(label, sizeof(label), "%s:%s", name, port);
    fd = connect_to(ai->ai_addr, ai->ai_addrlen, label);
    break;
  }
  freeaddrinfo(res);
  return fd;
}

static void http_status_line(int fd, const char *host) {
  char req[160], buf[256];
  struct pollfd pfd;
  ssize_t n;
  char *eol;

  snprintf(req, sizeof(req), "HEAD / HTTP/1.0\r\nHost: %s\r\n\r\n", host);
  if (write(fd, req, strlen(req)) < 0) {
    printf("  HTTP request: write: %s\n", strerror(errno));
    return;
  }
  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, STEP_TIMEOUT_MS) <= 0) {
    printf("  HTTP reply: none in %d ms\n", STEP_TIMEOUT_MS);
    return;
  }
  n = read(fd, buf, sizeof(buf) - 1);
  if (n <= 0) {
    printf("  HTTP reply: read returned %zd (%s)\n", n, strerror(errno));
    return;
  }
  buf[n] = 0;
  if ((eol = strpbrk(buf, "\r\n"))) *eol = 0;
  printf("  HTTP reply: %s\n", buf);
}

int main(void) {
  int fd;

  setvbuf(stdout, NULL, _IONBF, 0);

  printf("Outbound TCP to a literal address:\n");
  literal_address("1.1.1.1", 443);
  literal_address("1.1.1.1", 80);

  printf("Name resolution and plain HTTP:\n");
  fd = by_name("example.com", "80");
  if (fd >= 0) {
    http_status_line(fd, "example.com");
    close(fd);
  }

  printf("Name resolution and the HTTPS port of the npm registry (TCP only, no TLS):\n");
  fd = by_name("registry.npmjs.org", "443");
  if (fd >= 0) close(fd);

  printf("done\n");
  return 0;
}
