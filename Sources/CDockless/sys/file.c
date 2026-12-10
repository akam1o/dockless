// Directory listings (getdents64), ioctls on files (a terminal's are vm/tty.c's), and closing an fd with what this
// layer kept for it.
#include "sys.h"

DIR *dirs[4096];
int64_t do_getdents64(int fd, char *buf, size_t n) {
  if (fd < 0 || fd >= 4096) return -9;
  if (!dirs[fd]) {
    int d = dup(fd);
    if (d < 0) return R(-1);
    dirs[fd] = fdopendir(d);
    if (!dirs[fd]) { close(d); return R(-1); }
  }
  DIR *dp = dirs[fd];
  size_t off = 0;
  for (;;) {
    long pos = telldir(dp);
    errno = 0;
    struct dirent *e = readdir(dp);
    if (!e) break;
    size_t nl = strlen(e->d_name);
    size_t rec = (19 + nl + 1 + 7) & ~7ul;
    if (off + rec > n) { seekdir(dp, pos); if (!off) return -22; break; }
    char *r = buf + off;
    *(uint64_t *)r = e->d_ino;
    *(int64_t *)(r + 8) = telldir(dp);
    *(uint16_t *)(r + 16) = rec;
    r[18] = e->d_type;
    memcpy(r + 19, e->d_name, nl + 1);
    off += rec;
  }
  return off;
}
void fd_closed(int fd) {
  if (fd >= 0 && fd < 4096 && dirs[fd]) { closedir(dirs[fd]); dirs[fd] = NULL; }
  sys_fd_place_clear(fd);
}

// FIOASYNC of descriptor h, on its int: a directory or a regular file (an image's too) has no async notice,
// as Linux's with no fasync: on ENOTTY, off nothing to change (its host O_ASYNC is a place's mark,
// untouched: sys/path.c)
int64_t sys_fioasync(int h, int on) {
  struct stat st;
  if (!sys_fd_fstat(h, &st) && (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) return on ? -25 : 0;
  return R(ioctl(h, FIOASYNC, &on));
}
int64_t do_ioctl(int fd, unsigned long req, uint64_t arg) {
  switch (req) {
    case 0x541B: { int v; if (ioctl(fd, FIONREAD, &v) < 0) return R(-1); *(int *)gx(arg) = v; return 0; }
    case 0x5421: return R(ioctl(fd, FIONBIO, (void *)gx(arg)));
    case 0x5452: return sys_fioasync(fd, *(int32_t *)gx(arg));  // FIOASYNC (the VM's, its int copied: vm/syscall.c)
    case 0x8901: case 0x8902: return R(fcntl(fd, F_SETOWN, *(int *)gx(arg)));          // FIOSETOWN, SIOCSPGRP
    case 0x8903: case 0x8904: { int o = fcntl(fd, F_GETOWN); if (o == -1) return R(-1); *(int *)gx(arg) = o; return 0; }  // FIOGETOWN, SIOCGPGRP
    case 0x5451: return R(fcntl(fd, F_SETFD, FD_CLOEXEC));
    case 0x5450: return R(fcntl(fd, F_SETFD, 0));
  }
  DBG("ioctl %d %#lx unsupported\n", fd, req);
  return -25;
}

// close an fd along with whatever this layer keeps for it (directory streams, eventfd and signalfd
// pipes, netlink peers, SEQPACKET sockets)
int64_t sys_close(int fd) {
  if (vfd_is(fd)) return vfd_close(fd);
  fd_closed(fd);
  sp_forget(fd);
  int ei = nefd ? efd_index(fd) : -1;
  if (ei >= 0) {
    pthread_mutex_lock(&efd_lock);
    if (efds[ei].timer) { dispatch_source_cancel(efds[ei].timer); dispatch_release(efds[ei].timer); efds[ei].timer = NULL; }
    close(efds[ei].wfd); efds[ei].rfd = -1;
    pthread_mutex_unlock(&efd_lock);
  }
  int ni = nnl ? nl_index(fd) : -1; if (ni >= 0) { close(nls[ni].peer); nls[ni].fd = -1; }
  return R(close(fd));
}
