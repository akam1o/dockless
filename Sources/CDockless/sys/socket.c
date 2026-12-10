// Socket addresses, options and messages between Linux and Darwin, SCM_RIGHTS included.
#include "sys.h"
#include <net/if.h>
#include <dockless_testing.h>

static int msgf_d2l(int d);

// A unix socket's host path longer than Darwin's sun_path (104 bytes, where Linux's guest path has 108: a
// long DOCKLESS_HOME makes every one so): its directory made this thread's working directory (Darwin's
// per-thread one) for the call, the address its name alone. sun_done puts the thread back after the call;
// what such a name was is remembered, to give the guest its path back (getsockname, accept, recvfrom).
extern int __pthread_fchdir(int fd);
static __thread int sun_dirfd = -1;
static __thread char sun_full[4096];
static struct { char name[104], host[1024]; } sun_names[64];
static int sun_next;
static pthread_mutex_t sun_mu = PTHREAD_MUTEX_INITIALIZER;
void sun_done(void) {
  if (sun_dirfd < 0) return;
  __pthread_fchdir(-1);
  close(sun_dirfd);
  sun_dirfd = -1;
  sun_full[0] = 0;
}
// the host path of a unix address sockaddr_l2d made (its whole path, for a long one made short)
const char *sun_host(const struct sockaddr_storage *ss) {
  return sun_dirfd >= 0 && sun_full[0] ? sun_full : ((const struct sockaddr_un *)ss)->sun_path;
}
static int sun_short(const char *host, struct sockaddr_un *u) {
  const char *slash = strrchr(host, '/');
  if (!slash || strlen(slash + 1) >= sizeof u->sun_path || slash - host >= 4096) return -36;
  char dir[4096];
  memcpy(dir, host, (size_t)(slash - host));
  dir[slash - host] = 0;
  int fd = open(dir[0] ? dir : "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return -(int)lerr(errno);
  sun_done();
  if (__pthread_fchdir(fd)) { close(fd); return -36; }
  sun_dirfd = fd;
  strlcpy(sun_full, host, sizeof sun_full);
  strlcpy(u->sun_path, slash + 1, sizeof u->sun_path);
  pthread_mutex_lock(&sun_mu);
  int k = sun_next++ % 64;
  for (int i = 0; i < 64; i++) if (!strcmp(sun_names[i].name, u->sun_path)) { k = i; break; }
  strlcpy(sun_names[k].name, u->sun_path, sizeof sun_names[k].name);
  strlcpy(sun_names[k].host, host, sizeof sun_names[k].host);
  pthread_mutex_unlock(&sun_mu);
  return 0;
}

int64_t sockaddr_l2d(const void *la, socklen_t len, struct sockaddr_storage *ss, socklen_t *dl) {
  // the address copied once, zeros after it: a path is the bytes len gives, ended there as Linux ends it
  // (not read on as a string past them), and another thread changing it meanwhile changes nothing here
  _Alignas(8) uint8_t own[sizeof(struct sockaddr_storage) + 1] = {0};
  if (len > sizeof own - 1) len = sizeof own - 1;
  memcpy(own, la, len);
  la = own;
  uint16_t fam;
  memcpy(&fam, own, sizeof fam);
  memset(ss, 0, sizeof *ss);
  if (len > sizeof *ss) len = sizeof *ss;
  memcpy(ss, la, len);
  ((struct sockaddr *)ss)->sa_family = fam == 10 ? AF_INET6 : fam;
  ((struct sockaddr *)ss)->sa_len = len;
  if (fam == 1) {  // AF_UNIX: path is a guest path
    char host[4096];
    const char *p = (const char *)la + 2;
    if (p[0]) {
      int e = sys_resolve_w(p, host, 0);  // (bind makes the socket's file)
      if (e) return e;  // (the caller passes it on: nothing was written to host)
      struct sockaddr_un *u = (void *)ss;
      if (strlcpy(u->sun_path, host, sizeof u->sun_path) >= sizeof u->sun_path) {
        int e = sun_short(host, u);
        if (e) return e;
      }
      len = sizeof *u; u->sun_len = len;
    }
  }
  *dl = len;
  return 0;
}
void sockaddr_d2l(struct sockaddr_storage *ss, socklen_t dl, void *la, uint32_t *llen) {
  if (!la || !llen) return;
  struct sockaddr *s = (void *)ss;
  // a unix socket's file: its guest path, as Linux gives the one it was bound to (Darwin gives the host's)
  struct sockaddr_storage g;
  if (s->sa_family == AF_UNIX && dl > 2 && ((struct sockaddr_un *)ss)->sun_path[0]) {
    struct sockaddr_un *u = (void *)ss;
    char host[4096] = "", guest[4096];
    size_t pl = strnlen(u->sun_path, dl - 2 < sizeof u->sun_path ? dl - 2 : sizeof u->sun_path);
    memcpy(host, u->sun_path, pl);
    host[pl] = 0;
    if (host[0] != '/') {  // (one made short: sun_short's)
      pthread_mutex_lock(&sun_mu);
      for (int i = 0; i < 64; i++) if (sun_names[i].name[0] && !strcmp(sun_names[i].name, host)) { strlcpy(host, sun_names[i].host, sizeof host); break; }
      pthread_mutex_unlock(&sun_mu);
    }
    if (host[0] == '/') {
      host_to_guest(host, guest, sizeof guest);
      size_t gl = strlen(guest);
      // (its family, then the path and its NUL, as Linux counts them; one past 108 bytes cut there)
      uint8_t lu[2 + 108 + 1] = {0};
      lu[0] = 1;
      if (gl > 108) gl = 108;
      memcpy(lu + 2, guest, gl);
      uint32_t n = (uint32_t)(2 + gl + (gl < 108)), w = n < *llen ? n : *llen;
      memcpy(la, lu, w);
      *llen = n;
      (void)g;
      return;
    }
  }
  uint16_t fam = s->sa_family == AF_INET6 ? 10 : s->sa_family;
  char tmp[sizeof *ss];
  memcpy(tmp, ss, dl);
  *(uint16_t *)tmp = fam;
  uint32_t n = dl < *llen ? dl : *llen;
  memcpy(la, tmp, n);
  *llen = dl;
}
int msgf_l2d(int f) {
  int d = f & 7;  // OOB PEEK DONTROUTE
  if (f & 0x20) d |= MSG_TRUNC;
  if (f & 0x40) d |= MSG_DONTWAIT;
  if (f & 0x80) d |= MSG_EOR;
  if (f & 0x100) d |= MSG_WAITALL;
  return d;  // MSG_NOSIGNAL (0x4000): sockets carry SO_NOSIGPIPE
}
static int msgf_d2l(int d) {
  int f = d & 7;
  if (d & MSG_EOR) f |= 0x80;
  if (d & MSG_TRUNC) f |= 0x20;
  if (d & MSG_CTRUNC) f |= 0x8;
  return f;
}
int dkl_test_msgf_d2l(int d) { return msgf_d2l(d); }  // tests only (dockless_testing.h)

// a guest iovec array with its bases shifted (see gx)
struct iovec *iov_in(uint64_t p, int n, struct iovec *buf, int cap) {
  if (n < 0 || n > cap) return NULL;
  struct iovec *g = (void *)gx(p);
  for (int k = 0; k < n; k++) { buf[k].iov_base = (void *)gx((uint64_t)g[k].iov_base); buf[k].iov_len = g[k].iov_len; }
  return buf;
}

// Enough for getifaddrs and if_nameindex: lo, and eth0 with the container's address. The socket is
// one end of a datagram pair; a request written to it is answered on the other end.

// a control message the guest sends, Linux's level and type to Darwin's (0: one Darwin has not, left out)
static int cmsg_l2d(int lv, int ty, int *dlv, int *dty) {
  *dlv = lv == 1 ? SOL_SOCKET : lv; *dty = ty;
  if (lv == 1) return ty == 1;  // SCM_RIGHTS (SCM_CREDENTIALS: no receiver here reads them)
  if (lv == 0) { *dty = ty == 8 ? IP_PKTINFO : ty == 1 ? IP_TOS : ty == 2 ? IP_TTL : -1; return *dty >= 0; }
  if (lv == 41) { *dty = ty == 50 ? 46 : ty == 52 ? 47 : ty == 67 ? 36 : -1; return *dty >= 0; }
  return 1;
}
// one Darwin gave, as Linux's: its level, type and data written at out (room for 64 bytes); its data's length
static size_t cmsg_d2l(int fd, struct cmsghdr *h, int *lv, int *ty, uint8_t *out) {
  const uint8_t *d = CMSG_DATA(h);
  size_t dlen = h->cmsg_len - CMSG_LEN(0);
  *lv = h->cmsg_level == SOL_SOCKET ? 1 : h->cmsg_level; *ty = h->cmsg_type;
  if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_TIMESTAMP && dlen >= sizeof(struct timeval)) {
    struct timeval tv; memcpy(&tv, d, sizeof tv);
    int t = so_ts(fd);  // as asked: SO_TIMESTAMP's a timeval, SO_TIMESTAMPNS's a timespec (and their _NEW)
    *ty = t ? t : 29;
    int64_t v[2] = {tv.tv_sec, t == 35 || t == 64 ? (int64_t)tv.tv_usec * 1000 : tv.tv_usec};
    memcpy(out, v, 16);
    return 16;
  }
  if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_RECVPKTINFO && dlen >= 12) {
    memcpy(out, d, 12);
    uint32_t i; memcpy(&i, out, 4); i = i == if_nametoindex("lo0") ? 1 : i ? 2 : 0; memcpy(out, &i, 4);
    *ty = 8; return 12;
  }
  if (h->cmsg_level == IPPROTO_IP && (h->cmsg_type == IP_RECVTTL || h->cmsg_type == IP_RECVTOS) && dlen >= 1) {
    if (h->cmsg_type == IP_RECVTOS) { *ty = 1; out[0] = d[0]; return 1; }  // (Linux's TOS a byte, its TTL an int)
    int t = d[0]; memcpy(out, &t, 4); *ty = 2; return 4;
  }
  if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == 46 && dlen >= 20) {  // IPV6_PKTINFO
    memcpy(out, d, 20);
    uint32_t i; memcpy(&i, out + 16, 4); i = i == if_nametoindex("lo0") ? 1 : i ? 2 : 0; memcpy(out + 16, &i, 4);
    *ty = 50; return 20;
  }
  if (h->cmsg_level == IPPROTO_IPV6 && (h->cmsg_type == 47 || h->cmsg_type == 36) && dlen >= 4) {  // HOPLIMIT, TCLASS
    memcpy(out, d, 4); *ty = h->cmsg_type == 47 ? 52 : 67; return 4;
  }
  if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_RECVDSTADDR) return (size_t)-1;  // (never asked for)
  if (dlen > 64) return (size_t)-1;
  memcpy(out, d, dlen);
  return dlen;
}

// descriptors that came with what was read, with nowhere to put them: closed, as Linux drops them, and what
// this engine noted of them let go (SO_PEERCRED's notes, an eventfd's place)
static void rights_dropped(int fd, struct msghdr *m) {
  if (!m->msg_controllen) return;
  for (struct cmsghdr *h = CMSG_FIRSTHDR(m); h; h = CMSG_NXTHDR(m, h)) {
    if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
    int *fds = (int *)CMSG_DATA(h), nf = (int)((h->cmsg_len - CMSG_LEN(0)) / 4);
    if (dkl_rights_hook) dkl_rights_hook(fd, NULL, fds, nf, 0);  // (here now: SO_PEERCRED's notes no longer keep theirs)
    for (int k = 0; k < nf; k++) { efd_adopt(fds[k]); sys_close(fds[k]); }
    m->msg_flags |= MSG_CTRUNC;
  }
}
// read, readv and recvfrom on a unix socket: a recvmsg whose descriptors are dropped (Darwin's read would
// drop them too, but past what this engine keeps of them)
int64_t recv_plain(int fd, struct iovec *v, int n, int dflags, struct sockaddr_storage *ss, socklen_t *sl) {
  char cbuf[1024];
  struct msghdr m = {.msg_name = ss, .msg_namelen = ss ? *sl : 0, .msg_iov = v, .msg_iovlen = n, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
  int64_t r = R(recvmsg(fd, &m, dflags));
  if (r < 0) return r;
  rights_dropped(fd, &m);
  if (ss) *sl = m.msg_namelen;
  return r;
}

int64_t do_msg(int fd, struct lmsghdr *lm, int flags, int send) {
  if (!send && (flags & 0x2000)) return -11;  // MSG_ERRQUEUE: nothing is ever queued there
  struct iovec iovb[1024];
  struct msghdr m = {0};
  struct sockaddr_storage ss; socklen_t dl = 0;
  char cbuf[1024];
  int nli = nnl ? nl_index(fd) : -1;
  if (nli >= 0 && send) {  // a netlink request
    struct iovec *v = (void *)gx(lm->iov);
    if (lm->iovlen) nl_answer(nli, (void *)gx((uint64_t)v[0].iov_base), v[0].iov_len);
    size_t t = 0; for (uint64_t k = 0; k < lm->iovlen; k++) t += v[k].iov_len;
    return t;
  }
  if (nli >= 0 && !send) {  // answers come from the kernel: nl_pid 0
    if (lm->name && lm->namelen >= 12) { memset((void *)gx(lm->name), 0, 12); *(uint16_t *)gx(lm->name) = 16; lm->namelen = 12; }
    ssize_t n = recvmsg(fd, &(struct msghdr){.msg_iov = iov_in(lm->iov, (int)lm->iovlen, iovb, 1024), .msg_iovlen = (int)lm->iovlen}, msgf_l2d(flags));
    lm->controllen = 0; lm->flags = 0;
    return n < 0 ? R(-1) : n;
  }
  if (send && lm->name) { int64_t e = sockaddr_l2d((void *)gx(lm->name), lm->namelen, &ss, &dl); if (e) return e; if (net_dest(fd, &ss)) { size_t t = 0; struct iovec *v = (void *)gx(lm->iov); for (uint64_t k = 0; k < lm->iovlen; k++) t += v[k].iov_len; return t; }
    m.msg_name = &ss; m.msg_namelen = dl; }
  if (!send && lm->name) { m.msg_name = &ss; m.msg_namelen = sizeof ss; }
  m.msg_iov = iov_in(lm->iov, (int)lm->iovlen, iovb, 1024); m.msg_iovlen = (int)lm->iovlen;
  if (!m.msg_iov && lm->iovlen) return -22;
  if (send && lm->control && lm->controllen) {  // translate SCM_RIGHTS
    char *p = (char *)gx(lm->control), *end = p + lm->controllen; size_t o = 0;
    while (p + 16 <= end) {
      uint64_t len = *(uint64_t *)p; int lv = *(int *)(p + 8), ty = *(int *)(p + 12);
      if (len < 16 || len > (uint64_t)(end - p)) return -22;     // within what the guest handed over
      size_t dlen = len - 16;
      if (o + CMSG_SPACE(dlen) > sizeof cbuf) return -105;         // within our buffer (ENOBUFS)
      int dlv, dty;
      if (!cmsg_l2d(lv, ty, &dlv, &dty)) { p += (len + 7) & ~7ull; continue; }
      struct cmsghdr *h = (void *)(cbuf + o);
      h->cmsg_len = (socklen_t)CMSG_LEN(dlen); h->cmsg_level = dlv; h->cmsg_type = dty;
      memcpy(CMSG_DATA(h), p + 16, dlen);
      if (lv == 1 && ty == 1) {  // SCM_RIGHTS: guest numbers to host fds, in our copy only
        int *fds = (int *)CMSG_DATA(h);
        for (size_t k = 0; k < dlen / 4; k++) if ((fds[k] = host_fd(fds[k])) < 0) return -9;
        efd_sending(fds, (int)(dlen / 4));  // (an eventfd's counter shared, for another engine it may reach: sys/event.c)
      }
      o += CMSG_SPACE(dlen);
      p += (len + 7) & ~7ull;
    }
    m.msg_control = cbuf; m.msg_controllen = (socklen_t)o;
  } else if (!send) { m.msg_control = cbuf; m.msg_controllen = sizeof cbuf; }  // (none asked for: what comes is dropped here)
  // the fds it sends are on their way (SO_PEERCRED's notes keep theirs): said before the send, so a receiver
  // cannot take them first, and taken back if it fails
  #define RIGHTS(sent) \
    if (send && dkl_rights_hook && m.msg_controllen) \
      for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) \
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) dkl_rights_hook(fd, to, (int *)CMSG_DATA(h), (int)((h->cmsg_len - CMSG_LEN(0)) / 4), sent)
  const char *to = send && m.msg_name && ((struct sockaddr *)m.msg_name)->sa_family == AF_UNIX ? sun_host(&ss) : NULL;  // (a datagram's destination)
  RIGHTS(1);
  int64_t n;
  if (sp_is(fd)) n = send ? sp_sendmsg(fd, &m, msgf_l2d(flags)) : sp_recvmsg(fd, &m, msgf_l2d(flags));  // a message whole (seqpacket.c)
  else n = R(send ? sendmsg(fd, &m, msgf_l2d(flags)) : recvmsg(fd, &m, msgf_l2d(flags)));
  if (n < 0) { RIGHTS(-1); return n; }
  #undef RIGHTS
  if (!send) {
    if (lm->name) { uint32_t ll = lm->namelen; sockaddr_d2l(&ss, m.msg_namelen, (void *)gx(lm->name), &ll); lm->namelen = ll; }
    if (lm->control) {
      size_t o = 0; char *out = (char *)gx(lm->control);
      for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        size_t dlen = h->cmsg_len - CMSG_LEN(0);
        int rights = h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS;
        if (rights && dkl_rights_hook) dkl_rights_hook(fd, NULL, (int *)CMSG_DATA(h), (int)(dlen / 4), 0);  // here now, taken or not
        if (o + 16 + dlen > lm->controllen) {
          // (dropped, the guest's buffer too small: received and closed, so an eventfd it was the last fd of is over)
          if (rights) for (size_t k = 0; k < dlen / 4; k++) { efd_adopt(((int *)CMSG_DATA(h))[k]); sys_close(((int *)CMSG_DATA(h))[k]); }
          m.msg_flags |= MSG_CTRUNC;
          continue;
        }
        int hs[sizeof cbuf / 4], nh = rights ? (int)(dlen / 4) : 0;
        uint64_t refs[sizeof cbuf / 4];
        // a SEQPACKET socket back; an eventfd or timerfd of this engine's back (its pipe: the same one still)
        for (int k = 0; k < nh; k++) { hs[k] = ((int *)CMSG_DATA(h))[k]; so_note(hs[k]); sp_adopt(hs[k]); refs[k] = sp_ref(hs[k]); efd_adopt(hs[k]); }
        if (rights && adopt((int *)CMSG_DATA(h), nh, (int *)CMSG_DATA(h))) {  // none taken: dropped, as a truncation
          for (int k = 0; k < nh; k++) sp_forget_if(hs[k], refs[k]);  // (closed already: their numbers may be another's; what was noted of an eventfd went with the close)
          m.msg_flags |= MSG_CTRUNC;
          continue;
        }
        int llv = 1, lty = 1;
        uint8_t ld[64];
        const uint8_t *data = CMSG_DATA(h);
        if (!rights) {  // (one turned: no larger than Darwin's but for a timestamp, made to fit as Linux's)
          size_t n = cmsg_d2l(fd, h, &llv, &lty, ld);
          if (n == (size_t)-1) continue;
          if (o + 16 + n > lm->controllen) { m.msg_flags |= MSG_CTRUNC; continue; }
          dlen = n; data = ld;
        }
        *(uint64_t *)(out + o) = 16 + dlen; *(int *)(out + o + 8) = llv; *(int *)(out + o + 12) = lty;
        memcpy(out + o + 16, data, dlen);
        o += (16 + dlen + 7) & ~7ul;
      }
      // TCP_INQ: what is left to read, after each read (a cmsg of its own, as Linux's)
      if (so_kept(fd, 6, 36)) {
        int q = 0;
        ioctl(fd, FIONREAD, &q);
        if (o + 20 <= lm->controllen) { *(uint64_t *)(out + o) = 20; *(int *)(out + o + 8) = 6; *(int *)(out + o + 12) = 36; memcpy(out + o + 16, &q, 4); o += 24; }
        else m.msg_flags |= MSG_CTRUNC;
      }
      lm->controllen = o;
    } else rights_dropped(fd, &m);  // no buffer for it: descriptors closed, as Linux drops them (MSG_CTRUNC)
    lm->flags = msgf_d2l(m.msg_flags);
  }
  return n;
}

