/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 3: threads + network listener.
   Creates worker threads and opens a TCP server socket.
   The PC side connects to verify reachability. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define TEST_PORT 9077
#define N_THREADS 8

static volatile int thread_ok[N_THREADS];

static void *worker(void *arg) {
  int id = (int)(intptr_t)arg;
  thread_ok[id] = 1;
  return NULL;
}

int main() {
  printf("== p3_threads_net ==\n");

  /* --- threads --- */
  pthread_t tids[N_THREADS];
  memset((void *)thread_ok, 0, sizeof(thread_ok));

  for (int i = 0; i < N_THREADS; i++) {
    int rc = pthread_create(&tids[i], NULL, worker, (void *)(intptr_t)i);
    if (rc) {
      printf("thread %d create FAIL: %s\n", i, strerror(rc));
    }
  }
  for (int i = 0; i < N_THREADS; i++) {
    pthread_join(tids[i], NULL);
  }

  int ok = 0;
  for (int i = 0; i < N_THREADS; i++) ok += thread_ok[i];
  printf("threads: %d/%d OK\n", ok, N_THREADS);
  fflush(stdout);

  /* --- TCP listener --- */
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) {
    printf("socket: %s\n", strerror(errno));
    printf("== done ==\n");
    return 1;
  }

  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr = {
      .sin_family = AF_INET,
      .sin_port = htons(TEST_PORT),
      .sin_addr.s_addr = INADDR_ANY,
  };

  if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    printf("bind %d: %s\n", TEST_PORT, strerror(errno));
    close(srv);
    printf("== done ==\n");
    return 1;
  }

  if (listen(srv, 1) < 0) {
    printf("listen: %s\n", strerror(errno));
    close(srv);
    printf("== done ==\n");
    return 1;
  }

  printf("listening on port %d — connect from PC within 15s\n", TEST_PORT);
  fflush(stdout);

  /* accept with a timeout */
  struct timeval tv = {.tv_sec = 15, .tv_usec = 0};
  setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  struct sockaddr_in peer;
  socklen_t plen = sizeof(peer);
  int cli = accept(srv, (struct sockaddr *)&peer, &plen);
  if (cli < 0) {
    printf("accept: %s (timeout is expected if no connection)\n",
           strerror(errno));
  } else {
    char peerip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &peer.sin_addr, peerip, sizeof(peerip));
    printf("accepted connection from %s:%d\n", peerip, ntohs(peer.sin_port));

    const char *msg = "hello from ps5\n";
    write(cli, msg, strlen(msg));
    close(cli);
  }

  close(srv);
  printf("== done ==\n");
  return 0;
}
