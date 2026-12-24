/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Yuri Fernandes */

/* Probe 18: can a child process become another program with execve?
   One fork(), then one execve() in the child, of an ELF built with the
   SDK and uploaded beforehand (probes/job_exit7.elf, which prints two
   lines and exits with code 7). The parent first gives the file execute
   permission, which an upload through the daemon does not: the first run
   of this probe was refused for that ordinary reason. If execve returns, the child sends the
   error number through a pipe and leaves with code 99. The pipe's write
   end closes on a successful exec, so the parent can tell the two cases
   apart. Only if the child is still there after three seconds does the
   parent kill it, once.

   Creating processes acts on the kernel: run it with the console owner's
   go-ahead, once, not in a loop. */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TARGET "/data/ps5-worker/job_exit7.elf"

static int wait_readable(int fd, int ms) {
  struct pollfd pfd = {fd, POLLIN, 0};
  return poll(&pfd, 1, ms) > 0;
}

int main(void) {
  char *const argv[] = {(char *)TARGET, NULL};
  char *const envp[] = {NULL};
  int p[2], child_errno = 0, status = 0, killed = 0;
  struct stat st;
  pid_t pid, got;
  ssize_t n = -1;

  setvbuf(stdout, NULL, _IONBF, 0);
  if (stat(TARGET, &st)) {
    printf("%s is not on the console: upload it first\n", TARGET);
    return 1;
  }
  if (chmod(TARGET, 0755) || stat(TARGET, &st)) {
    printf("chmod 755 %s: FAILED (%s, errno %d)\n", TARGET, strerror(errno), errno);
    return 1;
  }
  printf("%s has mode %o\n", TARGET, (unsigned)(st.st_mode & 07777));
  if (pipe(p) || fcntl(p[1], F_SETFD, FD_CLOEXEC)) {
    printf("pipe: FAILED (%s, errno %d)\n", strerror(errno), errno);
    return 1;
  }
  printf("parent is pid %d; one fork(), then execve(%s) in the child\n", (int)getpid(), TARGET);

  pid = fork();
  if (pid == 0) {
    int e;
    execve(TARGET, argv, envp);
    e = errno;
    write(p[1], &e, sizeof(e));
    _exit(99);
  }
  if (pid < 0) {
    printf("fork: FAILED (%s, errno %d)\n", strerror(errno), errno);
    return 1;
  }
  printf("fork: returned child pid %d\n", (int)pid);
  close(p[1]);

  if (wait_readable(p[0], 3000)) n = read(p[0], &child_errno, sizeof(child_errno));
  if (n == sizeof(child_errno)) {
    printf("execve: FAILED in the child (%s, errno %d)\n", strerror(child_errno), child_errno);
  } else if (n == 0) {
    printf("execve: the pipe closed with no error sent, so the exec took place or the child died\n");
  } else {
    printf("execve: no word from the child in 3 s; killing it once\n");
    killed = 1;
    if (kill(pid, SIGKILL)) printf("kill: FAILED (%s, errno %d)\n", strerror(errno), errno);
  }

  /* Give the new program a moment to print and leave. */
  sleep(1);
  got = waitpid(pid, &status, WNOHANG);
  if (got == 0 && !killed) {
    printf("child still there after 1 s; killing it once\n");
    if (kill(pid, SIGKILL)) printf("kill: FAILED (%s, errno %d)\n", strerror(errno), errno);
    sleep(1);
    got = waitpid(pid, &status, WNOHANG);
  }
  if (got == pid && WIFEXITED(status))
    printf("waitpid: child exited with code %d (7 = the new program ran, 99 = execve failed)\n",
           WEXITSTATUS(status));
  else if (got == pid && WIFSIGNALED(status))
    printf("waitpid: child ended by signal %d\n", WTERMSIG(status));
  else if (got == 0)
    printf("waitpid: child has not been collected\n");
  else
    printf("waitpid: returned %d (%s, errno %d)\n", (int)got, strerror(errno), errno);
  printf("done\n");
  return 0;
}
