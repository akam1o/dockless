// descriptors sent with SCM_RIGHTS and read with read, readv, recv or recvfrom (no control buffer): dropped, as
// Linux drops them. 1100 eventfds each sent once and read so: a new eventfd still comes after them (none holds
// its place), and the bytes they came with are read
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

int main(void) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { perror("socketpair"); return 1; }
  int got = 0;
  for (int i = 0; i < 1100; i++) {
    int e = eventfd(0, 0);
    if (e < 0) { printf("eventfd %d: %s\n", i, strerror(errno)); return 1; }
    char c = (char)('a' + i % 26), cb[CMSG_SPACE(sizeof(int))];
    struct iovec v = {&c, 1};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &e, sizeof e);
    if (sendmsg(sv[0], &m, 0) != 1) { printf("sendmsg %d: %s\n", i, strerror(errno)); return 1; }
    close(e);
    char r = 0;
    ssize_t n;
    struct iovec rv = {&r, 1};
    switch (i % 4) {
      case 0: n = read(sv[1], &r, 1); break;
      case 1: n = readv(sv[1], &rv, 1); break;
      case 2: n = recv(sv[1], &r, 1, 0); break;
      default: n = recvfrom(sv[1], &r, 1, 0, NULL, NULL); break;
    }
    if (n == 1 && r == c) got++;
  }
  int e = eventfd(0, 0);
  printf("read %d, eventfd after %s\n", got, e >= 0 ? "ok" : strerror(errno));
  return 0;
}
