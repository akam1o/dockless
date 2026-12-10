// coredump_filter read and written through one fd as Linux has it: a write sets the filter and leaves the
// offset, a read then gives the new value; pwritev and preadv too; a read on an fd open only to write EBADF;
// another uid's open only to read (uid 1000 opening root's: EACCES to write or truncate, its own fine); one opened
// relative to an open /proc/<pid> too, one passed on by SCM_RIGHTS, one opened again by /proc/self/fd/N or
// /dev/fd/N;
// preadv's offset -1 EINVAL
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  char b[32] = {0};
  int pd = open("/proc/self", O_RDONLY | O_DIRECTORY), first = openat(pd, "coredump_filter", O_RDONLY);  // first, relative
  printf("first=%d ", (int)read(first, b, 9));
  int f = open("/proc/self/coredump_filter", O_RDWR);
  int w = (int)write(f, "0x11\n", 5);
  int n = (int)read(f, b, sizeof b - 1);
  printf("write=%d read=%d,%.8s", w, n, b);
  memset(b, 0, sizeof b);
  printf(" again=%d", (int)read(f, b, sizeof b));  // at the end now
  struct iovec v[2] = {{"0x2", 3}, {"2", 1}};  // two writes: 0x2, then 2
  printf(" pwritev=%d", (int)pwritev(f, v, 2, 0));
  char x[4] = {0}, y[8] = {0};
  struct iovec r[2] = {{x, 4}, {y, 8}};
  int got = (int)preadv(f, r, 2, 0);
  printf(" preadv=%d,%.4s%.4s", got, x, y);
  printf(" pread=%d", (int)pread(f, b, 3, 6));
  int dir = open("/proc/self", O_RDONLY | O_DIRECTORY), rel = openat(dir, "coredump_filter", O_WRONLY);  // relative to /proc/<pid>
  write(rel, "5", 1);
  memset(b, 0, sizeof b);
  int fr = open("/proc/self/coredump_filter", O_RDONLY);
  read(fr, b, 8);
  printf(" relative=%.8s", b);
  int sv[2], sent = open("/proc/self/coredump_filter", O_WRONLY), got_fd = -1;  // passed on by SCM_RIGHTS: one still
  socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
  char cb[CMSG_SPACE(sizeof(int))] = {0}, one = 'x';
  struct iovec io = {&one, 1};
  struct msghdr mh = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
  struct cmsghdr *ch = CMSG_FIRSTHDR(&mh);
  ch->cmsg_level = SOL_SOCKET; ch->cmsg_type = SCM_RIGHTS; ch->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(ch), &sent, sizeof sent);
  sendmsg(sv[0], &mh, 0);
  close(sent);
  recvmsg(sv[1], &mh, 0);
  memcpy(&got_fd, CMSG_DATA(CMSG_FIRSTHDR(&mh)), sizeof got_fd);
  write(got_fd, "6", 1);
  memset(b, 0, sizeof b);
  pread(fr, b, 8, 0);
  printf(" passed=%.8s", b);
  char via[64];  // opened again through /proc/self/fd/N: one still
  snprintf(via, sizeof via, "/proc/self/fd/%d", f);
  int again = open(via, O_WRONLY);
  write(again, "9", 1);
  memset(b, 0, sizeof b);
  pread(fr, b, 8, 0);
  printf(" via-fd=%.8s", b);
  snprintf(via, sizeof via, "/dev/fd/%d", f);  // and through /dev/fd/N
  int dev = open(via, O_WRONLY);
  write(dev, "0xa", 3);
  memset(b, 0, sizeof b);
  pread(fr, b, 8, 0);
  printf(" dev-fd=%.8s", b);
  struct iovec one_v = {b, 4};
  printf(" preadv-1=%s", preadv(f, &one_v, 1, -1) == -1 && errno == EINVAL ? "EINVAL" : "?");
  int wo = open("/proc/self/coredump_filter", O_WRONLY);
  printf(" wronly=%s", read(wo, b, 4) == -1 && errno == EBADF ? "EBADF" : "?");
  lseek(f, 4, SEEK_SET);  // opened again by /proc/self/fd/N and /dev/fd/N: offsets and modes of their own
  char again_b[16] = {0}, dev_b[16] = {0};
  snprintf(via, sizeof via, "/proc/self/fd/%d", f);
  int ro = open(via, O_RDONLY);
  int got1 = (int)read(ro, again_b, 9), wr1 = write(ro, "1", 1) == -1 && errno == EBADF;
  snprintf(via, sizeof via, "/dev/fd/%d", f);
  int ro2 = open(via, O_RDONLY);
  int got2 = (int)read(ro2, dev_b, 9);
  int sp[2];  // a read-only reopen passed on (SCM_RIGHTS): read-only still
  socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
  char cb2[CMSG_SPACE(sizeof(int))] = {0}, one2 = 'x';
  struct iovec io2 = {&one2, 1};
  struct msghdr m2 = {.msg_iov = &io2, .msg_iovlen = 1, .msg_control = cb2, .msg_controllen = sizeof cb2};
  struct cmsghdr *h2 = CMSG_FIRSTHDR(&m2);
  h2->cmsg_level = SOL_SOCKET; h2->cmsg_type = SCM_RIGHTS; h2->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(h2), &ro2, sizeof ro2);
  sendmsg(sp[0], &m2, 0);
  recvmsg(sp[1], &m2, 0);
  int ro3 = -1;
  memcpy(&ro3, CMSG_DATA(CMSG_FIRSTHDR(&m2)), sizeof ro3);
  int wr3 = write(ro3, "1", 1) == -1 && errno == EBADF;
  printf(" reopen=%d,%d,%d,%d,%d", got1, wr1, got2, (int)lseek(f, 0, SEEK_CUR), wr3);
  struct iovec fv = {b, 4};  // preadv2's and pwritev2's flags: NOWAIT and unknown ones EOPNOTSUPP, HIPRI taken
  int nowait = preadv2(f, &fv, 1, 0, 0x8) == -1 && errno == EOPNOTSUPP;
  struct iovec wv = {"0x33", 4};
  int unknown = pwritev2(f, &wv, 1, 0, 0x100) == -1 && errno == EOPNOTSUPP;
  int dsync = pwritev2(f, &wv, 1, 0, 0x2) == -1 && errno == EOPNOTSUPP;  // (known, but not this file's)
  struct iovec none = {b, 0};  // an empty transfer: 0, its flags not looked at
  int empty = (int)pwritev2(f, &none, 1, 0, 0x2) == 0;
  int hipri = (int)pwritev2(f, &wv, 1, 0, 0x1);
  printf(" rwf=%d,%d,%d,%d,%d", nowait, unknown, dsync, empty, hipri);
  char parent[64];
  snprintf(parent, sizeof parent, "/proc/%d/coredump_filter", getpid());
  int st[2], mine = open(parent, O_RDONLY);  // (its length seen by an fd open before: unchanged by any of the child's)
  pipe(st);
  if (!fork()) {
    setresgid(1000, 1000, 1000);
    setresuid(1000, 1000, 1000);
    int ro = open(parent, O_RDONLY), rw = open(parent, O_WRONLY), e = errno, own = open("/proc/self/coredump_filter", O_WRONLY);
    int tr = open(parent, O_RDONLY | O_TRUNC), te = errno;  // (O_TRUNC writes too: EACCES)
    char res[4] = {ro >= 0 ? 'r' : '-', rw == -1 && e == EACCES ? 'A' : '?', own >= 0 ? 'o' : '-', tr == -1 && te == EACCES ? 'T' : '?'};
    write(st[1], res, 4);
    _exit(0);
  }
  char res[5] = {0};
  read(st[0], res, 4);
  wait(NULL);
  struct stat ms;
  printf(" other=%s size=%lld\n", res, fstat(mine, &ms) ? -1LL : (long long)ms.st_size);
  return 0;
}
