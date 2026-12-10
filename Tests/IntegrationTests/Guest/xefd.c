// what one engine sends another by SCM_RIGHTS on the same root (docker exec's): an eventfd still an eventfd
// (counts written on either side read on the other), a socketpair's end with its SO_PEERCRED. "a DIR": listens
// at DIR/s, sends them, reads the count the other writes, writes one for it; "b DIR": connects, takes them
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc < 3) return 2;
  setvbuf(stdout, NULL, _IONBF, 0);
  struct sockaddr_un u = {.sun_family = AF_UNIX};
  snprintf(u.sun_path, sizeof u.sun_path, "%s/s", argv[2]);
  if (argv[1][0] == 'a') {
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(u.sun_path);
    bind(l, (void *)&u, sizeof u);
    listen(l, 1);
    int c = accept(l, NULL, NULL);
    int e = eventfd(0, 0), sp[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
    char pidline[32];
    int pn = snprintf(pidline, sizeof pidline, "%d", getpid());
    char cb[CMSG_SPACE(2 * sizeof(int))];
    struct iovec v = {pidline, (size_t)pn};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(2 * sizeof(int));
    int fds[2] = {e, sp[0]};
    memcpy(CMSG_DATA(h), fds, sizeof fds);
    sendmsg(c, &m, 0);
    uint64_t got = 0;
    read(e, &got, 8);  // (the other side's 3)
    uint64_t four = 4;
    write(e, &four, 8);
    char b;
    read(c, &b, 1);  // (the other side done)
    printf("a got=%llu\n", (unsigned long long)got);
    return 0;
  }
  int c = -1;
  for (int i = 0; i < 100; i++) {
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!connect(c, (void *)&u, sizeof u)) break;
    close(c); c = -1;
    usleep(50000);
  }
  if (c < 0) { printf("b no connect\n"); return 1; }
  char pidline[32] = {0}, cb[CMSG_SPACE(2 * sizeof(int))];
  struct iovec v = {pidline, sizeof pidline - 1};
  struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
  if (recvmsg(c, &m, 0) <= 0) { printf("b no message\n"); return 1; }
  struct cmsghdr *h = CMSG_FIRSTHDR(&m);
  int fds[2] = {-1, -1};
  if (h) memcpy(fds, CMSG_DATA(h), sizeof fds);
  uint64_t three = 3, got = 0;
  ssize_t wn = write(fds[0], &three, 8);
  if (wn != 8) printf("b write %zd %s\n", wn, strerror(errno));
  usleep(200000);
  ssize_t n = read(fds[0], &got, 8);  // (the other side's 4, once it has read the 3)
  if (n != 8) printf("b read %zd %s\n", n, strerror(errno));
  struct ucred cr;
  socklen_t cl = sizeof cr;
  getsockopt(fds[1], SOL_SOCKET, SO_PEERCRED, &cr, &cl);
  printf("b read=%zd got=%llu peercred-is-a=%d\n", n, (unsigned long long)got, cr.pid == atoi(pidline));
  write(c, "x", 1);
  return 0;
}
