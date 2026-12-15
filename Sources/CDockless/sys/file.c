// Directory listings (getdents64), ioctls on files (a terminal's are vm/tty.c's), and closing an fd with what this
// layer kept for it.
#include "sys.h"

// A directory's stream by its host fd. Host fds are the engine's, every guest process's in one: thousands of them
// in a big program, so the table grows with the highest one listed. The table's lock only finds, adds and takes
// out a stream, and pins it (refs: the table's and each call's); each stream has its own lock for reading it, so
// a slow listing holds up only calls on its own fd. A close takes it out of the table and closes it after a
// listing that has it (dp NULL then: that fd's stream gone). A stream is its directory's (dev, ino): the fd
// number another file's now (a close that raced a listing, or a number given again by dup, a socket, a pipe,
// which do not come here), the stream is closed and the file's own made
typedef struct {
  DIR *dp;
  dev_t dev;
  ino_t ino;
  int refs;
  pthread_mutex_t lock;
} dirstream_t;
static dirstream_t **dirs;
static int ndirs;
static pthread_mutex_t dirs_lock = PTHREAD_MUTEX_INITIALIZER;
static void dir_put(dirstream_t *ds) {
  pthread_mutex_lock(&dirs_lock);
  int last = --ds->refs == 0;
  pthread_mutex_unlock(&dirs_lock);
  if (last) { pthread_mutex_destroy(&ds->lock); free(ds); }
}
// a stream out of the table: closed once a listing that has it is done, and the table's pin let go
static void dir_drop(dirstream_t *ds) {
  pthread_mutex_lock(&ds->lock);
  if (ds->dp) closedir(ds->dp);
  ds->dp = NULL;
  pthread_mutex_unlock(&ds->lock);
  dir_put(ds);
}
// fd's stream, pinned and locked; opened if `open` (else NULL without one), an error then as the call's
static dirstream_t *dir_take(int fd, int open, int64_t *err) {
  struct stat st;
  if (fstat(fd, &st)) { *err = R(-1); return NULL; }  // (first: an fd that is not open grows nothing)
  if (!S_ISDIR(st.st_mode)) { *err = -20; return NULL; }  // ENOTDIR, as Linux's getdents64 on a file
  dirstream_t *stale = NULL;
  pthread_mutex_lock(&dirs_lock);
  dirstream_t *ds = fd < ndirs ? dirs[fd] : NULL;
  if (ds && (ds->dev != st.st_dev || ds->ino != st.st_ino)) { stale = ds; dirs[fd] = ds = NULL; }
  if (!ds && open) {
    int d = dup(fd);
    DIR *dp = d < 0 ? NULL : fdopendir(d);
    if (!dp) { *err = R(-1); if (d >= 0) close(d); goto out; }
    if (fd >= ndirs) {
      int nn = ndirs ? ndirs : 256;
      while (nn <= fd) nn *= 2;
      dirstream_t **g = realloc(dirs, nn * sizeof *g);
      if (!g) { closedir(dp); *err = -12; goto out; }
      memset(g + ndirs, 0, (nn - ndirs) * sizeof *g);
      dirs = g, ndirs = nn;
    }
    ds = calloc(1, sizeof *ds);
    if (!ds) { closedir(dp); *err = -12; goto out; }
    ds->dp = dp, ds->dev = st.st_dev, ds->ino = st.st_ino;
    pthread_mutex_init(&ds->lock, NULL);
    ds->refs = 1;  // (the table's)
    dirs[fd] = ds;
  }
  if (ds) ds->refs++;
out:
  pthread_mutex_unlock(&dirs_lock);
  if (stale) dir_drop(stale);
  if (!ds) return NULL;
  pthread_mutex_lock(&ds->lock);
  if (ds->dp) return ds;
  pthread_mutex_unlock(&ds->lock);  // (closed meanwhile)
  dir_put(ds);
  *err = -9;
  return NULL;
}
static void dir_release(dirstream_t *ds) {
  pthread_mutex_unlock(&ds->lock);
  dir_put(ds);
}
// Host directories and directories still in the image use the same Linux records.
// getdents puts the type at the very end, getdents64 just before the name.
size_t linux_dirent(char *dst, size_t space, uint64_t ino, uint64_t next, int type, const char *name) {
  size_t word = sys_old_getdents && sys_x86 == X86_32 ? 4 : 8;
  size_t header = 2 * word + 2, len = strlen(name) + 1;
  size_t size = (header + 1 + len + word - 1) & ~(word - 1);
  if (size > space) return 0;
  uint16_t reclen = (uint16_t)size;
  memcpy(dst, &ino, word);
  memcpy(dst + word, &next, word);
  memcpy(dst + 2 * word, &reclen, 2);
  dst[sys_old_getdents ? size - 1 : header] = (char)type;
  memcpy(dst + header + !sys_old_getdents, name, len);
  return size;
}
int64_t do_getdents64(int fd, char *buf, size_t n) {
  if (fd < 0) return -9;
  int64_t err = 0;
  dirstream_t *ds = dir_take(fd, 1, &err);
  if (!ds) return err;
  DIR *dp = ds->dp;
  ino_t node = gpu_node_ino(ds->dev, ds->ino);
  size_t off = 0;
  for (;;) {
    long pos = telldir(dp);
    errno = 0;
    struct dirent *e = readdir(dp);
    if (!e) { if (errno) err = R(-1); break; }  // (an error, not the end: what was read first, else the error)
    int type = (node && e->d_ino == node) || snd_minor(ds->dev, e->d_ino) >= 0 ? DT_CHR : e->d_type;
    size_t rec = linux_dirent(buf + off, n - off, e->d_ino, telldir(dp), type, e->d_name);
    if (!rec) { seekdir(dp, pos); if (!off) err = -22; break; }
    off += rec;
  }
  dir_release(ds);
  return off ? (int64_t)off : err;
}
void dir_rewound(int fd) {
  if (fd < 0) return;
  int64_t err;
  dirstream_t *ds = dir_take(fd, 0, &err);
  if (!ds) return;
  rewinddir(ds->dp);
  dir_release(ds);
}
void fd_closed(int fd) {
  memfd_closing(fd);
  if (fd >= 0) {
    pthread_mutex_lock(&dirs_lock);
    dirstream_t *ds = fd < ndirs ? dirs[fd] : NULL;
    if (ds) dirs[fd] = NULL;
    pthread_mutex_unlock(&dirs_lock);
    if (ds) dir_drop(ds);
  }
  sys_fd_place_clear(fd);
  so_forget(fd);
}

// The interfaces netlink shows (sys/net.c: lo 127.0.0.1/8, and eth0 with the container's address /16;
// indexes 1 and 2, MTU 65536), through the old ioctls on a socket: each answers for the one named in a
// struct ifreq (ENODEV for another; SIOCGIFCONF, which lists them, is vm/syscall.c's). eth0's hardware
// address is Docker's: 02:42 then the address.
static int64_t if_ioctl(int fd, unsigned long req, uint64_t arg) {
  struct stat st;
  if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) return -25;  // ENOTTY: not a socket
  uint32_t ip = net_my_ip();
  int nif = ip ? 2 : 1;
  char *r = (char *)gx(arg);
  int k = -1;
  if (req == 0x8910) k = *(int32_t *)(r + 16) - 1;  // SIOCGIFNAME: by index
  else if (!strncmp(r, "lo", 16)) k = 0;
  else if (!strncmp(r, "eth0", 16)) k = 1;
  if (k < 0 || k >= nif) return -19;  // ENODEV
  if (req == 0x8910) { memset(r, 0, 16); strcpy(r, k ? "eth0" : "lo"); return 0; }
  memset(r + 16, 0, sys_x86 == X86_32 ? 16 : 24);
  uint32_t addr = k ? ip : 0x7f000001, mask = k ? 0xffff0000 : 0xff000000;
  switch (req) {
    case 0x8913: *(int16_t *)(r + 16) = k ? 0x1043 : 0x49; break;  // SIOCGIFFLAGS: UP|BROADCAST|RUNNING|MULTICAST; UP|LOOPBACK|RUNNING
    case 0x8915: case 0x8919: case 0x891b: {  // SIOCGIFADDR, SIOCGIFBRDADDR (none for lo: 0.0.0.0), SIOCGIFNETMASK
      uint32_t v = req == 0x8915 ? addr : req == 0x891b ? mask : k ? (addr | ~mask) : 0;
      *(uint16_t *)(r + 16) = AF_INET;
      *(uint32_t *)(r + 20) = htonl(v);
      break;
    }
    case 0x8921: *(int32_t *)(r + 16) = 65536; break;  // SIOCGIFMTU
    case 0x8927:  // SIOCGIFHWADDR: ARPHRD_ETHER and the address, ARPHRD_LOOPBACK and none
      *(uint16_t *)(r + 16) = k ? 1 : 772;
      if (k) { r[18] = 0x02; r[19] = 0x42; uint32_t be = htonl(ip); memcpy(r + 20, &be, 4); }
      break;
    case 0x8933: *(int32_t *)(r + 16) = k + 1; break;  // SIOCGIFINDEX
    case 0x8942: break;  // SIOCGIFTXQLEN: no transmit queue
  }
  return 0;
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
    case 0x8910: case 0x8913: case 0x8915: case 0x8919: case 0x891b: case 0x8921: case 0x8927: case 0x8933: case 0x8942:
      return if_ioctl(fd, req, arg);
    case 0x541B: { int v; if (ioctl(fd, FIONREAD, &v) < 0) return R(-1); *(int *)gx(arg) = v; return 0; }
    case 0x5421: return R(ioctl(fd, FIONBIO, (void *)gx(arg)));
    case 0x5452: return sys_fioasync(fd, *(int32_t *)gx(arg));  // FIOASYNC (the VM's, its int copied: vm/syscall.c)
    case 0x8901: case 0x8902: return R(fcntl(fd, F_SETOWN, *(int *)gx(arg)));          // FIOSETOWN, SIOCSPGRP
    case 0x8903: case 0x8904: { int o = fcntl(fd, F_GETOWN); if (o == -1) return R(-1); *(int *)gx(arg) = o; return 0; }  // FIOGETOWN, SIOCGPGRP
    case 0x5451: return R(fcntl(fd, F_SETFD, FD_CLOEXEC));
    case 0x5450: return R(fcntl(fd, F_SETFD, 0));
  }
  DBG("ioctl %d %#lx unsupported\n", fd, req);
  unsupported_note(U_IOCTL, (int64_t)req, 0);
  return -25;
}

// close an fd along with whatever this layer keeps for it (directory streams, eventfd and signalfd
// pipes, netlink peers, SEQPACKET sockets)
int64_t sys_close(int fd) {
  if (vfd_is(fd)) return vfd_close(fd);
  fd_closed(fd);
  sp_forget(fd);
  sockaddr_abs_forget(fd);
  int ei = nefd ? efd_closing(fd) : -1;  // (an eventfd's or timerfd's: over once its pipe has no reader)
  if (nnl) {
    pthread_mutex_lock(&nl_lock);
    int ni = nl_index(fd);
    if (ni >= 0) { close(nls[ni].peer); nls[ni].fd = nls[ni].peer = -1; while (nnl && nls[nnl - 1].fd < 0) nnl--; }
    pthread_mutex_unlock(&nl_lock);
  }
  int64_t r = R(close(fd));
  efd_after_close(ei);
  gpu_after_close();
  return r;
}
