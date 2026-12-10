// a directory descriptor opened through one of the places a directory is mounted at (DIR): its
// /proc/self/fd link, a lookup of ../NAME from it (and through /dev/fd/N/), fchdir and getcwd, and execveat of ../PROG from it
// (whose /proc/<pid>/exe it prints) are of that place, and so are the descriptors received for it and one of the other place's (OTHER) by SCM_RIGHTS
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
extern char **environ;
int main(int c, char **v) {
  char b[4096], l[64];
  if (c < 4) return 2;
  int fd = open(v[1], O_RDONLY | O_DIRECTORY);
  if (fd < 0) { perror("open"); return 1; }
  snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(l, b, sizeof b - 1);
  b[n > 0 ? n : 0] = 0;
  printf("%s\n", b);
  printf("%s\n", faccessat(fd, v[2], F_OK, 0) ? "missing" : "found");
  snprintf(b, sizeof b, "/dev/fd/%d/%s", fd, v[2]);
  printf("%s\n", access(b, F_OK) ? "missing" : "found");
  // fd and one opened through the other place (OTHER), sent together by SCM_RIGHTS: the receiver's are of
  // the same places, each its own
  int other = c > 4 ? open(v[4], O_RDONLY | O_DIRECTORY) : fd, sv[2], got[2] = {-1, -1};
  char cb[CMSG_SPACE(2 * sizeof(int))] = {0}, x = 0;
  struct iovec io = {&x, 1};
  struct msghdr mh = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
  struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
  cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(2 * sizeof(int));
  int both[2] = {fd, other};
  memcpy(CMSG_DATA(cm), both, sizeof both);
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) || sendmsg(sv[0], &mh, 0) != 1) { perror("sendmsg"); return 1; }
  memset(cb, 0, sizeof cb);
  if (recvmsg(sv[1], &mh, 0) != 1 || !(cm = CMSG_FIRSTHDR(&mh))) { perror("recvmsg"); return 1; }
  memcpy(got, CMSG_DATA(cm), sizeof got);
  for (int k = 0; k < 2; k++) {
    snprintf(l, sizeof l, "/proc/self/fd/%d", got[k]);
    n = readlink(l, b, sizeof b - 1);
    b[n > 0 ? n : 0] = 0;
    printf("%s ", b);
  }
  printf("%s\n", faccessat(got[0], v[2], F_OK, 0) ? "missing" : "found");
  // OTHER's sent on one socket pair, fd's then on another, received the other way round: each the
  // place of the pair it came by; and "" from fd, ENOENT
  int pa[2], pb[2], ra = -1, rb = -1;
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pa) || socketpair(AF_UNIX, SOCK_STREAM, 0, pb)) { perror("socketpair"); return 1; }
  for (int k = 0; k < 2; k++) {
    int s = k ? pb[0] : pa[0], one = k ? fd : other;
    memset(cb, 0, sizeof cb);
    mh.msg_control = cb; mh.msg_controllen = CMSG_SPACE(sizeof(int));
    cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &one, sizeof one);
    if (sendmsg(s, &mh, 0) != 1) { perror("sendmsg"); return 1; }
  }
  for (int k = 0; k < 2; k++) {
    int s = k ? pa[1] : pb[1], *r = k ? &ra : &rb;
    memset(cb, 0, sizeof cb);
    mh.msg_control = cb; mh.msg_controllen = sizeof cb;
    if (recvmsg(s, &mh, 0) != 1 || !(cm = CMSG_FIRSTHDR(&mh))) { perror("recvmsg"); return 1; }
    memcpy(r, CMSG_DATA(cm), sizeof *r);
  }
  for (int k = 0; k < 2; k++) {
    snprintf(l, sizeof l, "/proc/self/fd/%d", k ? ra : rb);
    n = readlink(l, b, sizeof b - 1);
    b[n > 0 ? n : 0] = 0;
    printf("%s%s", b, k ? "\n" : " ");
  }
  printf("%s\n", openat(fd, "", O_RDONLY) < 0 && errno == ENOENT ? "empty-ENOENT" : "empty-opened");
  printf("%s\n", (fcntl(fd, F_GETFL) | fcntl(other, F_GETFL)) & (O_APPEND | O_SYNC | O_DSYNC) ? "flags-shown" : "flags-own");  // (their places' marks: not the guest's)
  if (c > 4) {
    // the guest's own O_APPEND: shown, opened with it or set since, the place kept either way; FIOASYNC
    // changes neither
    int ap = open(v[4], O_RDONLY | O_DIRECTORY | O_APPEND), on = 1, k;
    printf("%s ", ap >= 0 && fcntl(ap, F_GETFL) & O_APPEND ? "append-opened" : "append-lost");
    printf("%s ", !fcntl(other, F_SETFL, O_APPEND) && fcntl(other, F_GETFL) & O_APPEND ? "append-set" : "append-unset");
    int off = 0;
    printf("%s ", ioctl(fd, FIOASYNC, &on) == -1 && errno == ENOTTY && !ioctl(fd, FIOASYNC, &off) ? "async-ENOTTY" : "async-taken");
    int img = open("/etc/alpine-release", O_RDONLY);  // (an image's file, over the layers)
    printf("%s ", ioctl(img, FIOASYNC, &on) == -1 && errno == ENOTTY && !ioctl(img, FIOASYNC, &off) ? "file-async-ENOTTY" : "file-async-taken");
    close(img);
    // OTHER, O_APPEND set on it, passed by SCM_RIGHTS: the received one's place still OTHER's
    int ps[2], rcv = -1;
    char pcb[CMSG_SPACE(sizeof(int))] = {0}, px = 0;
    struct iovec pio = {&px, 1};
    struct msghdr pm = {.msg_iov = &pio, .msg_iovlen = 1, .msg_control = pcb, .msg_controllen = sizeof pcb};
    struct cmsghdr *pc = CMSG_FIRSTHDR(&pm);
    pc->cmsg_level = SOL_SOCKET; pc->cmsg_type = SCM_RIGHTS; pc->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(pc), &other, sizeof other);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ps) || sendmsg(ps[0], &pm, 0) != 1) { perror("sendmsg"); return 1; }
    memset(pcb, 0, sizeof pcb);
    if (recvmsg(ps[1], &pm, 0) != 1 || !(pc = CMSG_FIRSTHDR(&pm))) { perror("recvmsg"); return 1; }
    memcpy(&rcv, CMSG_DATA(pc), sizeof rcv);
    for (k = 0; k < 4; k++) {
      snprintf(l, sizeof l, "/proc/self/fd/%d", k == 0 ? ap : k == 1 ? other : k == 2 ? rcv : fd);
      n = readlink(l, b, sizeof b - 1);
      b[n > 0 ? n : 0] = 0;
      printf("%s%s", b, k == 3 ? "\n" : " ");
    }
    close(ap); close(rcv); close(ps[0]); close(ps[1]);
  }
  // OTHER's received with no room for it (dropped), then fd's: fd's place
  int pc[2], rc = -1;
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, pc)) { perror("socketpair"); return 1; }
  for (int k = 0; k < 2; k++) {
    int one = k ? fd : other;
    memset(cb, 0, sizeof cb);
    mh.msg_control = cb; mh.msg_controllen = CMSG_SPACE(sizeof(int));
    cm = CMSG_FIRSTHDR(&mh);
    cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &one, sizeof one);
    if (sendmsg(pc[0], &mh, 0) != 1) { perror("sendmsg"); return 1; }
  }
  mh.msg_control = NULL; mh.msg_controllen = 0;
  if (recvmsg(pc[1], &mh, 0) != 1) { perror("recvmsg"); return 1; }
  memset(cb, 0, sizeof cb);
  mh.msg_control = cb; mh.msg_controllen = sizeof cb;
  if (recvmsg(pc[1], &mh, 0) != 1 || !(cm = CMSG_FIRSTHDR(&mh))) { perror("recvmsg"); return 1; }
  memcpy(&rc, CMSG_DATA(cm), sizeof rc);
  snprintf(l, sizeof l, "/proc/self/fd/%d", rc);
  n = readlink(l, b, sizeof b - 1);
  b[n > 0 ? n : 0] = 0;
  printf("after-dropped %s\n", b);
  if (fchdir(fd) || !getcwd(b, sizeof b)) { perror("fchdir"); return 1; }
  printf("%s\n", b);
  fflush(stdout);
  char *av[] = {"busybox", "sh", "-c", "readlink /proc/$$/exe; :", NULL};
  syscall(SYS_execveat, fd, v[3], av, environ, 0);
  perror("execveat");
  return 1;
}
