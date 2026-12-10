// The virtual network: each container's address in 10.89.0.0/16 on loopback ports, published
// ports, and the netlink answers (interfaces, addresses) programs ask for.
#include "sys.h"
#include <dockless_testing.h>

static int is_vnet(uint32_t a);
static const char *sock_proto(int fd);
static void ipstr(uint32_t a, char *o);
static void reg_write(const char *path, const char *val);
static int reg_read(const char *path, char *buf, size_t n);
static void reg_put(const char *proto, uint32_t vip, uint32_t baddr, int vport, int hport);
static int reg_get(const char *proto, uint32_t vip, int vport);
static int reg_rev(const char *proto, int hport, uint32_t *addr, int *vport);
static void nl_put(char *buf, size_t *off, uint16_t type, uint16_t flags, uint32_t seq, const void *body, size_t blen);
static size_t rta(unsigned char *b, size_t off, uint16_t type, const void *data, size_t n);

// A container gets a virtual IP in 10.89.0.0/16. Its listening sockets really bind 127.0.0.1 on a
// free port (or the published one), and a registry shared by every container of a network records
// which (virtual IP, port) is which real port. connect() to a virtual address is looked up there.
char net_dir[1024];
char net_hosts[256] = "hosts";  // the file of net_dir that is the guest's /etc/hosts (--hosts: one per container)
static uint32_t my_ip;  // host byte order
uint32_t net_my_ip(void) { return my_ip; }
static struct { int vport, hport; } pubs[32];
static int npub;

const char *sys_net_dir(void) { return net_dir; }
// tests only (dockless_testing.h): no network, as before sys_net_config
void dkl_test_net_reset(void) { net_dir[0] = 0; strcpy(net_hosts, "hosts"); my_ip = 0; npub = 0; nnl = 0; }
// a file name, not a path: it stays inside the network directory the sandbox already opens
int sys_net_hosts(const char *name) {
  if (!name[0] || name[0] == '.' || strchr(name, '/') || strlen(name) >= sizeof net_hosts) return -22;
  strlcpy(net_hosts, name, sizeof net_hosts);
  return 0;
}

void sys_net_config(const char *dir, const char *ip, char **publish, int n) {
  // the resolved spelling (/tmp is /private/tmp): the sandbox matches that one
  if (!realpath(dir, net_dir)) strlcpy(net_dir, dir, sizeof net_dir);
  struct in_addr a; inet_pton(AF_INET, ip, &a); my_ip = ntohl(a.s_addr);
  for (int i = 0; i < n && npub < 32; i++) { pubs[npub].vport = atoi(publish[i]); const char *c = strchr(publish[i], ':'); pubs[npub].hport = c ? atoi(c + 1) : pubs[npub].vport; npub++; }
  char p[1100]; snprintf(p, sizeof p, "%s/ports", net_dir); mkdir(p, 0755);
  snprintf(p, sizeof p, "%s/rev", dir); mkdir(p, 0755);
}
static int is_vnet(uint32_t a) { return (a >> 16) == 0x0A59; }
static const char *sock_proto(int fd) { int t = 0; socklen_t l = sizeof t; getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &l); return t == SOCK_DGRAM ? "udp" : "tcp"; }
static void ipstr(uint32_t a, char *o) { snprintf(o, 16, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); }
static void reg_write(const char *path, const char *val) {
  char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.%d", path, getpid());
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (fd < 0) return;
  write(fd, val, strlen(val)); close(fd); rename(tmp, path);
}
static int reg_read(const char *path, char *buf, size_t n) {
  int fd = open(path, O_RDONLY); if (fd < 0) return -1;
  ssize_t k = read(fd, buf, n - 1); close(fd); if (k <= 0) return -1; buf[k] = 0; return 0;
}
static void reg_put(const char *proto, uint32_t vip, uint32_t baddr, int vport, int hport) {
  char ip[16], p[1200], v[64]; ipstr(vip, ip);
  snprintf(p, sizeof p, "%s/ports/%s-%s-%d", net_dir, proto, ip, vport); snprintf(v, sizeof v, "%d\n", hport); reg_write(p, v);
  snprintf(p, sizeof p, "%s/rev/%s-%d", net_dir, proto, hport); snprintf(v, sizeof v, "%u %d\n", baddr, vport); reg_write(p, v);
}
static int reg_get(const char *proto, uint32_t vip, int vport) {
  char ip[16], p[1200], v[64]; ipstr(vip, ip);
  snprintf(p, sizeof p, "%s/ports/%s-%s-%d", net_dir, proto, ip, vport);
  return reg_read(p, v, sizeof v) ? -1 : atoi(v);
}
static int reg_rev(const char *proto, int hport, uint32_t *addr, int *vport) {
  char p[1200], v[64]; snprintf(p, sizeof p, "%s/rev/%s-%d", net_dir, proto, hport);
  if (reg_read(p, v, sizeof v)) return -1;
  unsigned a; int vp; if (sscanf(v, "%u %d", &a, &vp) != 2) return -1;
  *addr = a; *vport = vp; return 0;
}
// rewrite an outgoing destination; returns 0, or -errno (Linux) when nothing listens there
int net_dest(int fd, struct sockaddr_storage *ss) {
  if (!net_dir[0]) return 0;
  if (ss->ss_family == AF_INET6) {  // v6 sockets reach containers through v4-mapped loopback
    struct sockaddr_in6 *s6 = (void *)ss;
    uint32_t a;
    if (IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr) || IN6_IS_ADDR_UNSPECIFIED(&s6->sin6_addr)) a = my_ip;
    else if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) { memcpy(&a, &s6->sin6_addr.s6_addr[12], 4); a = ntohl(a); if (a == 0 || (a >> 24) == 127) a = my_ip; }
    else return 0;
    if (a == HOST_GATEWAY) { memset(&s6->sin6_addr, 0, 16); s6->sin6_addr.s6_addr[10] = s6->sin6_addr.s6_addr[11] = 0xff; s6->sin6_addr.s6_addr[12] = 127; s6->sin6_addr.s6_addr[15] = 1; return 0; }
    if (!(a == my_ip || is_vnet(a))) return 0;
    int hp = reg_get(sock_proto(fd), a, ntohs(s6->sin6_port));
    if (hp < 0) return strcmp(sock_proto(fd), "udp") ? -111 : 0;  // a UDP connect sends nothing (musl probes families this way)
    memset(&s6->sin6_addr, 0, 16); s6->sin6_addr.s6_addr[10] = s6->sin6_addr.s6_addr[11] = 0xff;
    s6->sin6_addr.s6_addr[12] = 127; s6->sin6_addr.s6_addr[15] = 1; s6->sin6_port = htons(hp);
    return 0;
  }
  if (ss->ss_family != AF_INET) return 0;
  struct sockaddr_in *s = (void *)ss;
  uint32_t a = ntohl(s->sin_addr.s_addr); int vp = ntohs(s->sin_port);
  uint32_t target;
  if (a == HOST_GATEWAY) { s->sin_addr.s_addr = htonl(0x7f000001); return 0; }
  if (a == 0 || (a >> 24) == 127) target = my_ip;
  else if (is_vnet(a)) target = a;
  else return 0;  // the outside world
  int hp = reg_get(sock_proto(fd), target, vp);
  if (hp < 0) return strcmp(sock_proto(fd), "udp") ? -111 : 0;  // as above
  s->sin_addr.s_addr = htonl(0x7f000001); s->sin_port = htons(hp);
  return 0;
}
int64_t net_bind(int fd, struct sockaddr_storage *ss, socklen_t dl) {
  // port 0 on the wildcard is a client's socket (musl binds one before each DNS query): it must be
  // able to reach the outside, so it stays as asked; the sandbox keeps anything but loopback from
  // connecting in
  if (ss->ss_family == AF_INET && !((struct sockaddr_in *)ss)->sin_port && !((struct sockaddr_in *)ss)->sin_addr.s_addr) return R(bind(fd, (void *)ss, dl));
  if (ss->ss_family == AF_INET6 && !((struct sockaddr_in6 *)ss)->sin6_port && IN6_IS_ADDR_UNSPECIFIED(&((struct sockaddr_in6 *)ss)->sin6_addr)) return R(bind(fd, (void *)ss, dl));
  if (ss->ss_family == AF_INET6) {  // "::" or "::1": listen on v4-mapped loopback so IPv4 peers reach it too
    struct sockaddr_in6 *s6 = (void *)ss;
    if (!(IN6_IS_ADDR_UNSPECIFIED(&s6->sin6_addr) || IN6_IS_ADDR_LOOPBACK(&s6->sin6_addr))) return -99;
    int vp = ntohs(s6->sin6_port), hp = 0;
    for (int i = 0; i < npub; i++) if (pubs[i].vport == vp && vp) hp = pubs[i].hport;
    int off = 0;
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off);
    memset(&s6->sin6_addr, 0, 16); s6->sin6_addr.s6_addr[10] = s6->sin6_addr.s6_addr[11] = 0xff;
    s6->sin6_addr.s6_addr[12] = 127; s6->sin6_addr.s6_addr[15] = 1; s6->sin6_port = htons(hp);
    if (bind(fd, (void *)s6, sizeof *s6) < 0) {
      // the IPv4 socket of the same port holds the published one: this one takes a free port
      if (!(hp && errno == EADDRINUSE)) return R(-1);
      s6->sin6_port = 0;
      if (bind(fd, (void *)s6, sizeof *s6) < 0) return R(-1);
    }
    struct sockaddr_in6 got; socklen_t gl = sizeof got;
    getsockname(fd, (void *)&got, &gl);
    int actual = ntohs(got.sin6_port);
    reg_put(sock_proto(fd), my_ip, 0, vp ? vp : actual, actual);
    return 0;
  }
  struct sockaddr_in *s = (void *)ss;
  uint32_t a = ntohl(s->sin_addr.s_addr); int vp = ntohs(s->sin_port);
  if (!(a == 0 || (a >> 24) == 127 || a == my_ip)) return -99;
  int hp = 0;
  for (int i = 0; i < npub; i++) if (pubs[i].vport == vp && vp) hp = pubs[i].hport;
  s->sin_addr.s_addr = htonl(0x7f000001); s->sin_port = htons(hp);
  if (bind(fd, (void *)s, dl) < 0) {
    if (!(hp && errno == EADDRINUSE)) return R(-1);  // as above, the other family holds it
    s->sin_port = 0;
    if (bind(fd, (void *)s, dl) < 0) return R(-1);
  }
  struct sockaddr_in got; socklen_t gl = sizeof got;
  getsockname(fd, (void *)&got, &gl);
  int actual = ntohs(got.sin_port);
  reg_put(sock_proto(fd), my_ip, a, vp ? vp : actual, actual);
  return 0;
}
// what the guest should see for a local or peer address
void net_view(int fd, struct sockaddr_storage *ss) {
  if (net_dir[0] && ss->ss_family == AF_INET6) {
    struct sockaddr_in6 *s6 = (void *)ss;
    if (!IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr) || s6->sin6_addr.s6_addr[12] != 127) return;
    uint32_t a; int vp;
    if (!reg_rev(sock_proto(fd), ntohs(s6->sin6_port), &a, &vp)) { memset(&s6->sin6_addr, 0, 16); s6->sin6_port = htons(vp); }
    return;
  }
  if (!net_dir[0] || ss->ss_family != AF_INET) return;
  struct sockaddr_in *s = (void *)ss;
  if (ntohl(s->sin_addr.s_addr) != 0x7f000001) return;
  uint32_t a; int vp;
  if (!reg_rev(sock_proto(fd), ntohs(s->sin_port), &a, &vp)) { s->sin_addr.s_addr = htonl(a); s->sin_port = htons(vp); }
}
struct nls_entry nls[MAXNL];
int nnl;
int nl_index(int fd) { for (int i = 0; i < nnl; i++) if (nls[i].fd == fd) return i; return -1; }

static void nl_put(char *buf, size_t *off, uint16_t type, uint16_t flags, uint32_t seq, const void *body, size_t blen) {
  uint32_t len = (uint32_t)(16 + blen);
  char *h = buf + *off;
  *(uint32_t *)h = len; *(uint16_t *)(h + 4) = type; *(uint16_t *)(h + 6) = flags; *(uint32_t *)(h + 8) = seq; *(uint32_t *)(h + 12) = (uint32_t)getpid();  // the port id getsockname reports
  memcpy(h + 16, body, blen);
  *off += (len + 3) & ~3u;
}
static size_t rta(unsigned char *b, size_t off, uint16_t type, const void *data, size_t n) {
  *(uint16_t *)(b + off) = 4 + n; *(uint16_t *)(b + off + 2) = type;
  memcpy(b + off + 4, data, n);
  return off + ((4 + n + 3) & ~3u);
}
void nl_answer(int i, const char *req, size_t n) {
  if (n < 16) return;
  uint16_t type = *(uint16_t *)(req + 4);
  uint32_t seq = *(uint32_t *)(req + 8);
  char out[4096]; size_t off = 0;
  uint32_t addrs[2] = {0x7f000001, my_ip};
  int nif = my_ip ? 2 : 1;
  const char *names[2] = {"lo", "eth0"};
  for (int k = 0; k < nif; k++) {
    unsigned char body[256]; size_t bl;
    if (type == 18) {  // RTM_GETLINK: struct ifinfomsg, then IFLA_IFNAME, IFLA_MTU
      memset(body, 0, 16);
      *(uint16_t *)(body + 2) = k ? 1 : 772;  // ARPHRD_ETHER / ARPHRD_LOOPBACK
      *(int32_t *)(body + 4) = k + 1;
      *(uint32_t *)(body + 8) = k ? 0x11043 : 0x10049;  // UP|BROADCAST|RUNNING|MULTICAST|LOWER_UP, UP|LOOPBACK|RUNNING|LOWER_UP
      bl = rta(body, 16, 3, names[k], strlen(names[k]) + 1);
      uint32_t mtu = 65536; bl = rta(body, bl, 4, &mtu, 4);
      nl_put(out, &off, 16, 2, seq, body, bl);  // RTM_NEWLINK, NLM_F_MULTI
    } else if (type == 22) {  // RTM_GETADDR: struct ifaddrmsg, then IFA_ADDRESS, IFA_LOCAL, IFA_LABEL
      body[0] = 2; body[1] = k ? 16 : 8; body[2] = 0; body[3] = k ? 0 : 254; *(uint32_t *)(body + 4) = k + 1;
      uint32_t a = htonl(addrs[k]);
      bl = rta(body, 8, 1, &a, 4);
      bl = rta(body, bl, 2, &a, 4);
      bl = rta(body, bl, 3, names[k], strlen(names[k]) + 1);
      nl_put(out, &off, 20, 2, seq, body, bl);  // RTM_NEWADDR
    }
  }
  int32_t zero = 0;
  nl_put(out, &off, 3, 2, seq, &zero, 4);  // NLMSG_DONE
  send(nls[i].peer, out, off, 0);
}
