// nocontrol: SCM_RIGHTS received by a recvmsg with no control buffer, as Linux has it: the descriptors
// closed (a pipe's write end sent with a socket and received so: its reader at end of file), and
// MSG_CTRUNC set.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  int ch[2], p[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, ch) || pipe(p)) { printf("setup %s\n", strerror(errno)); return 1; }
  pid_t child = fork();
  if (!child) {  // a socketpair's end (its peer: this child) and the pipe's write end, sent; then gone
    int x[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, x);
    int fds[2] = {x[0], p[1]};
    char one = 'x', cb[CMSG_SPACE(sizeof fds)] = {0};
    struct iovec io = {&one, 1};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof fds);
    memcpy(CMSG_DATA(h), fds, sizeof fds);
    if (sendmsg(ch[0], &m, 0) != 1) printf("sendmsg %s\n", strerror(errno));
    _exit(0);
  }
  waitpid(child, NULL, 0);
  close(p[1]); close(ch[0]);
  char one;
  struct iovec io = {&one, 1};
  struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1};
  int n = (int)recvmsg(ch[1], &m, 0);
  printf("received %d%s\n", n, m.msg_flags & MSG_CTRUNC ? " MSG_CTRUNC" : "");
  char b;
  fcntl(p[0], F_SETFL, O_NONBLOCK);  // (still open somewhere: EAGAIN, not a wait)
  printf("pipe %s\n", read(p[0], &b, 1) == 0 ? "eof" : "open");
  return 0;
}
