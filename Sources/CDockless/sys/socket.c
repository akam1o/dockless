// Socket addresses, options and messages between Linux and Darwin, SCM_RIGHTS included.
#include "sys.h"
#include <dockless_testing.h>

static int msgf_d2l(int d);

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
      if (strlcpy(u->sun_path, host, sizeof u->sun_path) >= sizeof u->sun_path) return -36;  // ENAMETOOLONG: not a shorter path's socket
      len = sizeof *u; u->sun_len = len;
    }
  }
  *dl = len;
  return 0;
}
void sockaddr_d2l(struct sockaddr_storage *ss, socklen_t dl, void *la, uint32_t *llen) {
  if (!la || !llen) return;
  struct sockaddr *s = (void *)ss;
  uint16_t fam = s->sa_family == AF_INET6 ? 10 : s->sa_family;
  char tmp[sizeof *ss];
  memcpy(tmp, ss, dl);
  *(uint16_t *)tmp = fam;
  uint32_t n = dl < *llen ? dl : *llen;
  memcpy(la, tmp, n);
  *llen = dl;
}
int sockopt_level(int l) { return l == 1 ? SOL_SOCKET : l == 41 ? IPPROTO_IPV6 : l; }
int sockopt_name(int level, int o) {
  if (level == 6) {  // IPPROTO_TCP
    switch (o) { case 1: return TCP_NODELAY; case 2: return TCP_MAXSEG; case 4: return TCP_KEEPALIVE;
      case 5: return TCP_KEEPINTVL; case 6: return TCP_KEEPCNT; }
    return -1;  // TCP_CORK, TCP_QUICKACK, ...: accepted and ignored
  }
  if (level == 41) return o == 26 ? IPV6_V6ONLY : -1;
  if (level == 0) return o == 1 ? IP_TOS : o == 2 ? IP_TTL : -1;
  if (level != 1) return -1;
  switch (o) { case 2: return SO_REUSEADDR; case 3: return SO_TYPE; case 4: return SO_ERROR; case 6: return SO_BROADCAST;
    case 7: return SO_SNDBUF; case 8: return SO_RCVBUF; case 9: return SO_KEEPALIVE; case 13: return SO_LINGER;
    case 15: return SO_REUSEPORT; case 20: return SO_RCVTIMEO; case 21: return SO_SNDTIMEO; }
  return -1;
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

int64_t do_msg(int fd, struct lmsghdr *lm, int flags, int send) {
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
      struct cmsghdr *h = (void *)(cbuf + o);
      h->cmsg_len = (socklen_t)CMSG_LEN(dlen); h->cmsg_level = lv == 1 ? SOL_SOCKET : lv; h->cmsg_type = ty;
      memcpy(CMSG_DATA(h), p + 16, dlen);
      if (lv == 1 && ty == 1) {  // SCM_RIGHTS: guest numbers to host fds, in our copy only
        int *fds = (int *)CMSG_DATA(h);
        for (size_t k = 0; k < dlen / 4; k++) if ((fds[k] = host_fd(fds[k])) < 0) return -9;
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
  const char *to = send && m.msg_name && ((struct sockaddr *)m.msg_name)->sa_family == AF_UNIX ? ((struct sockaddr_un *)m.msg_name)->sun_path : NULL;  // (a datagram's destination)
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
        for (int k = 0; k < nh; k++) { hs[k] = ((int *)CMSG_DATA(h))[k]; sp_adopt(hs[k]); refs[k] = sp_ref(hs[k]); efd_adopt(hs[k]); }
        if (rights && adopt((int *)CMSG_DATA(h), nh, (int *)CMSG_DATA(h))) {  // none taken: dropped, as a truncation
          for (int k = 0; k < nh; k++) sp_forget_if(hs[k], refs[k]);  // (closed already: their numbers may be another's; what was noted of an eventfd went with the close)
          m.msg_flags |= MSG_CTRUNC;
          continue;
        }
        *(uint64_t *)(out + o) = 16 + dlen; *(int *)(out + o + 8) = h->cmsg_level == SOL_SOCKET ? 1 : h->cmsg_level; *(int *)(out + o + 12) = h->cmsg_type;
        memcpy(out + o + 16, CMSG_DATA(h), dlen);
        o += (16 + dlen + 7) & ~7ul;
      }
      lm->controllen = o;
    } else if (m.msg_controllen) {  // no buffer for it: descriptors closed, as Linux drops them (MSG_CTRUNC)
      for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
        int *fds = (int *)CMSG_DATA(h), nf = (int)((h->cmsg_len - CMSG_LEN(0)) / 4);
        if (dkl_rights_hook) dkl_rights_hook(fd, NULL, fds, nf, 0);  // (here now: SO_PEERCRED's notes no longer keep theirs)
        for (int k = 0; k < nf; k++) { efd_adopt(fds[k]); sys_close(fds[k]); }
        m.msg_flags |= MSG_CTRUNC;
      }
    }
    lm->flags = msgf_d2l(m.msg_flags);
  }
  return n;
}

