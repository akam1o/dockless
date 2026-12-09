// AF_UNIX SOCK_SEQPACKET as Rust's std uses it to start a child: a pair, fork, and an exec whose
// failure the child reports on it (its end closes on a good exec); messages whole between processes;
// other families refused with Linux's errno.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// fork and exec path; what the parent read on the pair: 0 (exec'd) or the child's errno
static int spawn(const char *path) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv)) return -1000 - errno;
  pid_t pid = fork();
  if (pid == 0) {
    close(sv[0]);
    execl(path, path, (char *)NULL);
    int e = errno;
    char msg[8];
    memcpy(msg, &e, 4);
    memcpy(msg + 4, "NOEX", 4);
    write(sv[1], msg, 8);
    _exit(1);
  }
  close(sv[1]);
  char buf[16];
  ssize_t n = read(sv[0], buf, sizeof buf);
  close(sv[0]);
  waitpid(pid, NULL, 0);
  if (n == 8 && !memcmp(buf + 4, "NOEX", 4)) { int e; memcpy(&e, buf, 4); return e; }
  return (int)n;
}

int main(void) {
  printf("exec=%d missing=%d ", spawn("/bin/true"), spawn("/nonexistent"));
  // messages between processes: each read one message, the child's lengths
  int sv[2];
  socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
  if (fork() == 0) {
    close(sv[0]);
    write(sv[1], "one", 3);
    write(sv[1], "", 0);
    write(sv[1], "three", 5);
    _exit(0);
  }
  close(sv[1]);
  char buf[16];
  int a = (int)read(sv[0], buf, sizeof buf), b = (int)read(sv[0], buf, sizeof buf), c = (int)read(sv[0], buf, sizeof buf);
  int end = (int)read(sv[0], buf, sizeof buf);
  wait(NULL);
  printf("msgs=%d,%d,%d,%d ", a, b, c, end);
  errno = 0;
  int s = socket(AF_INET, SOCK_SEQPACKET, 0);
  printf("inet=%d,%d\n", s, errno);
  return 0;
}
