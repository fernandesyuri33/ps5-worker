/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 17: can a payload create a child process?
   One call to fork(), made once. The child writes its pid to a pipe and
   leaves with exit code 7, touching nothing else. The parent reads the
   pid, sees the pipe close, and collects the exit status. Only if the
   child is still there after three seconds does the parent kill it, once.

   Creating processes acts on the kernel in a way no earlier probe did:
   run it with the console owner's go-ahead, once, not in a loop. */

#include <sys/types.h>
#include <sys/wait.h>

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int wait_readable(int fd, int ms) {
  struct pollfd pfd = {fd, POLLIN, 0};
  return poll(&pfd, 1, ms) > 0;
}

static void print_status(pid_t got, pid_t pid, int status) {
  if (got == pid && WIFEXITED(status))
    printf("waitpid: child exited with code %d (expected 7)\n", WEXITSTATUS(status));
  else if (got == pid && WIFSIGNALED(status))
    printf("waitpid: child ended by signal %d\n", WTERMSIG(status));
  else if (got == 0)
    printf("waitpid: child has not been collected yet\n");
  else
    printf("waitpid: returned %d (%s, errno %d)\n", (int)got, strerror(errno), errno);
}

int main(void) {
  int p[2], child_says = -1, status = 0;
  pid_t parent = getpid(), pid, got;
  char byte;

  setvbuf(stdout, NULL, _IONBF, 0);
  if (pipe(p)) {
    printf("pipe: FAILED (%s, errno %d)\n", strerror(errno), errno);
    return 1;
  }
  printf("parent is pid %d; calling fork() once\n", (int)parent);

  pid = fork();
  if (pid == 0) {
    int me = (int)getpid();
    write(p[1], &me, sizeof(me));
    _exit(7);
  }
  if (pid < 0) {
    printf("fork: FAILED (%s, errno %d)\n", strerror(errno), errno);
    return 1;
  }
  printf("fork: returned child pid %d\n", (int)pid);
  close(p[1]);

  if (wait_readable(p[0], 2000) && read(p[0], &child_says, sizeof(child_says)) == sizeof(child_says))
    printf("child ran: it reports pid %d (%s), parent still pid %d\n", child_says,
           child_says == (int)pid ? "matches" : "DIFFERENT", (int)getpid());
  else
    printf("child ran: no word from it in 2 s\n");

  /* The pipe closes when the child is gone. */
  if (wait_readable(p[0], 3000) && read(p[0], &byte, 1) == 0) {
    printf("child's end of the pipe closed\n");
  } else {
    printf("child still there after 3 s; killing it once\n");
    if (kill(pid, SIGKILL)) printf("kill: FAILED (%s, errno %d)\n", strerror(errno), errno);
  }

  usleep(100 * 1000);
  got = waitpid(pid, &status, WNOHANG);
  if (got == 0) {
    sleep(1);
    got = waitpid(pid, &status, WNOHANG);
  }
  print_status(got, pid, status);
  printf("done\n");
  return 0;
}
