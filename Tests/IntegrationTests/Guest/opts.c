// socket options and prctl options as the kernel answers them: each set and get, its result or its
// errno's name, one per line (compared with Docker's on arm64 Linux, line for line)
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static const char *en(int e) {
  switch (e) {
    case 0: return "0";
    case EINVAL: return "EINVAL";
    case ENOPROTOOPT: return "ENOPROTOOPT";
    case EOPNOTSUPP: return "EOPNOTSUPP";
    case EPERM: return "EPERM";
    case EACCES: return "EACCES";
    case ENOENT: return "ENOENT";
    case ENODEV: return "ENODEV";
    case EFAULT: return "EFAULT";
    case ENXIO: return "ENXIO";
    case EBUSY: return "EBUSY";
    case ENOTSOCK: return "ENOTSOCK";
    case ENOTCONN: return "ENOTCONN";
    case EAGAIN: return "EAGAIN";
    case ENOMEM: return "ENOMEM";
  }
  static char b[16];
  snprintf(b, sizeof b, "e%d", e);
  return b;
}

// set an int option, then get it back: "set=R get=R value=V"
static void opt(const char *name, int s, int lv, int o, int v) {
  int r = setsockopt(s, lv, o, &v, sizeof v), se = r ? errno : 0;
  int g = 0;
  socklen_t gl = sizeof g;
  int q = getsockopt(s, lv, o, &g, &gl), ge = q ? errno : 0;
  printf("%-24s set=%s get=%s", name, en(se), en(ge));
  if (!q) printf(" value=%d", g);
  printf("\n");
}

// a prctl, its return or errno; arg2 an int to read back where the option writes one
static void pr(const char *name, int o, unsigned long a2, unsigned long a3) {
  errno = 0;
  int r = prctl(o, a2, a3, 0, 0);
  if (r < 0) printf("%-24s %s\n", name, en(errno));
  else printf("%-24s %d\n", name, r);
}

int main(void) {
  int t = socket(AF_INET, SOCK_STREAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0), t6 = socket(AF_INET6, SOCK_STREAM, 0);
  int u6 = socket(AF_INET6, SOCK_DGRAM, 0), x = socket(AF_UNIX, SOCK_STREAM, 0);
  // SOL_SOCKET
  opt("SO_DEBUG", t, SOL_SOCKET, 1, 1);
  opt("SO_DONTROUTE", t, SOL_SOCKET, 5, 1);
  opt("SO_OOBINLINE", t, SOL_SOCKET, 10, 1);
  opt("SO_NO_CHECK", u, SOL_SOCKET, 11, 1);
  opt("SO_PRIORITY", t, SOL_SOCKET, 12, 3);
  opt("SO_PASSCRED", x, SOL_SOCKET, 16, 1);
  opt("SO_RCVLOWAT", t, SOL_SOCKET, 18, 4);
  opt("SO_SNDLOWAT", t, SOL_SOCKET, 19, 4);
  opt("SO_BINDTODEVICE", t, SOL_SOCKET, 25, 0);
  opt("SO_TIMESTAMP", u, SOL_SOCKET, 29, 1);
  opt("SO_ACCEPTCONN", t, SOL_SOCKET, 30, 1);
  opt("SO_PASSSEC", x, SOL_SOCKET, 34, 1);
  opt("SO_TIMESTAMPNS", u, SOL_SOCKET, 35, 1);
  opt("SO_MARK", t, SOL_SOCKET, 36, 1);
  opt("SO_TIMESTAMPING", u, SOL_SOCKET, 37, 1);
  opt("SO_PROTOCOL", t, SOL_SOCKET, 38, 0);
  opt("SO_DOMAIN", t, SOL_SOCKET, 39, 0);
  opt("SO_RXQ_OVFL", u, SOL_SOCKET, 40, 1);
  opt("SO_WIFI_STATUS", u, SOL_SOCKET, 41, 1);
  opt("SO_PEEK_OFF", x, SOL_SOCKET, 42, 0);
  opt("SO_NOFCS", u, SOL_SOCKET, 43, 1);
  opt("SO_LOCK_FILTER", t, SOL_SOCKET, 44, 1);
  opt("SO_SELECT_ERR_QUEUE", t, SOL_SOCKET, 45, 1);
  opt("SO_BUSY_POLL", t, SOL_SOCKET, 46, 10);
  opt("SO_MAX_PACING_RATE", t, SOL_SOCKET, 47, 1000000);
  opt("SO_BPF_EXTENSIONS", t, SOL_SOCKET, 48, 0);
  opt("SO_INCOMING_CPU", t, SOL_SOCKET, 49, 0);
  opt("SO_INCOMING_NAPI_ID", t, SOL_SOCKET, 56, 0);
  opt("SO_ZEROCOPY", t, SOL_SOCKET, 60, 1);
  opt("SO_TXTIME", u, SOL_SOCKET, 61, 0);
  opt("SO_BUF_LOCK", t, SOL_SOCKET, 72, 1);
  opt("SO_PREFER_BUSY_POLL", t, SOL_SOCKET, 69, 1);
  opt("SO_RCVMARK", t, SOL_SOCKET, 75, 1);
  opt("SO_unknown_200", t, SOL_SOCKET, 200, 1);
  // IPPROTO_IP
  opt("IP_OPTIONS", t, IPPROTO_IP, 4, 0);
  opt("IP_HDRINCL", u, IPPROTO_IP, 3, 1);
  opt("IP_RECVOPTS", u, IPPROTO_IP, 6, 1);
  opt("IP_RETOPTS", u, IPPROTO_IP, 7, 1);
  opt("IP_PKTINFO", u, IPPROTO_IP, 8, 1);
  opt("IP_MTU_DISCOVER", t, IPPROTO_IP, 10, 0);
  opt("IP_RECVERR", u, IPPROTO_IP, 11, 1);
  opt("IP_RECVTTL", u, IPPROTO_IP, 12, 1);
  opt("IP_RECVTOS", u, IPPROTO_IP, 13, 1);
  opt("IP_MTU", t, IPPROTO_IP, 14, 0);
  opt("IP_FREEBIND", t, IPPROTO_IP, 15, 1);
  opt("IP_PASSSEC", u, IPPROTO_IP, 18, 1);
  opt("IP_TRANSPARENT", t, IPPROTO_IP, 19, 1);
  opt("IP_BIND_ADDRESS_NO_PORT", t, IPPROTO_IP, 24, 1);
  opt("IP_MULTICAST_IF", u, IPPROTO_IP, 32, 0);
  opt("IP_MULTICAST_TTL", u, IPPROTO_IP, 33, 2);
  opt("IP_MULTICAST_LOOP", u, IPPROTO_IP, 34, 0);
  {
    struct ip_mreq m = {0};
    m.imr_multiaddr.s_addr = htonl(0xe00000fb);  // 224.0.0.251
    int r = setsockopt(u, IPPROTO_IP, 35, &m, sizeof m);
    printf("%-24s set=%s\n", "IP_ADD_MEMBERSHIP", en(r ? errno : 0));
    r = setsockopt(u, IPPROTO_IP, 36, &m, sizeof m);
    printf("%-24s set=%s\n", "IP_DROP_MEMBERSHIP", en(r ? errno : 0));
  }
  opt("IP_unknown_99", t, IPPROTO_IP, 99, 1);
  // IPPROTO_IPV6
  opt("IPV6_UNICAST_HOPS", t6, IPPROTO_IPV6, 16, 5);
  opt("IPV6_MULTICAST_IF", u6, IPPROTO_IPV6, 17, 0);
  opt("IPV6_MULTICAST_HOPS", u6, IPPROTO_IPV6, 18, 3);
  opt("IPV6_MULTICAST_LOOP", u6, IPPROTO_IPV6, 19, 0);
  {
    struct ipv6_mreq m = {0};
    m.ipv6mr_interface = 1;  // guest loopback for both join and leave, independent of host routes
    m.ipv6mr_multiaddr.s6_addr[0] = 0xff; m.ipv6mr_multiaddr.s6_addr[1] = 0x02; m.ipv6mr_multiaddr.s6_addr[15] = 0xfb;
    int r = setsockopt(u6, IPPROTO_IPV6, 20, &m, sizeof m);
    printf("%-24s set=%s\n", "IPV6_JOIN_GROUP", en(r ? errno : 0));
    r = setsockopt(u6, IPPROTO_IPV6, 21, &m, sizeof m);
    printf("%-24s set=%s\n", "IPV6_LEAVE_GROUP", en(r ? errno : 0));
  }
  opt("IPV6_MTU_DISCOVER", t6, IPPROTO_IPV6, 23, 0);
  opt("IPV6_RECVERR", u6, IPPROTO_IPV6, 25, 1);
  opt("IPV6_RECVPKTINFO", u6, IPPROTO_IPV6, 49, 1);
  opt("IPV6_TCLASS", t6, IPPROTO_IPV6, 67, 0);
  opt("IPV6_FREEBIND", t6, IPPROTO_IPV6, 78, 1);
  // IPPROTO_TCP
  opt("TCP_CORK", t, IPPROTO_TCP, 3, 1);
  opt("TCP_KEEPIDLE", t, IPPROTO_TCP, 4, 30);
  opt("TCP_KEEPIDLE=0", t, IPPROTO_TCP, 4, 0);
  opt("TCP_KEEPCNT=0", t, IPPROTO_TCP, 6, 0);
  opt("TCP_KEEPINTVL=0", t, IPPROTO_TCP, 5, 0);
  opt("TCP_SYNCNT", t, IPPROTO_TCP, 7, 3);
  opt("TCP_LINGER2", t, IPPROTO_TCP, 8, 10);
  opt("TCP_DEFER_ACCEPT", t, IPPROTO_TCP, 9, 5);
  opt("TCP_WINDOW_CLAMP", t, IPPROTO_TCP, 10, 65536);
  opt("TCP_QUICKACK", t, IPPROTO_TCP, 12, 1);
  opt("TCP_USER_TIMEOUT", t, IPPROTO_TCP, 18, 1000);
  opt("TCP_FASTOPEN", t, IPPROTO_TCP, 23, 5);
  opt("TCP_NOTSENT_LOWAT", t, IPPROTO_TCP, 25, 16384);
  opt("TCP_FASTOPEN_CONNECT", t, IPPROTO_TCP, 30, 1);
  opt("TCP_unknown_99", t, IPPROTO_TCP, 99, 1);
  // UDP
  opt("UDP_CORK", u, IPPROTO_UDP, 1, 1);
  opt("UDP_unknown_99", u, IPPROTO_UDP, 99, 1);
  // prctl
  int v = -1;
  pr("PR_GET_DUMPABLE", PR_GET_DUMPABLE, 0, 0);
  pr("PR_SET_DUMPABLE=0", PR_SET_DUMPABLE, 0, 0);
  pr("PR_GET_DUMPABLE", PR_GET_DUMPABLE, 0, 0);
  pr("PR_SET_DUMPABLE=1", PR_SET_DUMPABLE, 1, 0);
  pr("PR_SET_DUMPABLE=2", PR_SET_DUMPABLE, 2, 0);
  pr("PR_GET_TIMING", PR_GET_TIMING, 0, 0);
  pr("PR_SET_TIMING=1", PR_SET_TIMING, 1, 0);
  pr("PR_SET_NAME", PR_SET_NAME, (unsigned long)"probe-name", 0);
  {
    char n[17] = {0};
    prctl(PR_GET_NAME, n, 0, 0, 0);
    printf("%-24s %s\n", "PR_GET_NAME", n);
    FILE *f = fopen("/proc/self/comm", "r");
    char c[32] = {0};
    if (f && fgets(c, sizeof c, f)) c[strcspn(c, "\n")] = 0;
    if (f) fclose(f);
    printf("%-24s %s\n", "/proc/self/comm", c);
  }
  pr("PR_GET_SECCOMP", PR_GET_SECCOMP, 0, 0);
  pr("PR_SET_SECCOMP=bad", PR_SET_SECCOMP, 99, 0);
  pr("PR_CAPBSET_READ(37)", PR_CAPBSET_READ, 37, 0);
  pr("PR_CAPBSET_DROP(37)", PR_CAPBSET_DROP, 37, 0);
  pr("PR_CAPBSET_READ(37)", PR_CAPBSET_READ, 37, 0);
  pr("PR_GET_TIMERSLACK", PR_GET_TIMERSLACK, 0, 0);
  pr("PR_SET_TIMERSLACK", PR_SET_TIMERSLACK, 100000, 0);
  pr("PR_GET_TIMERSLACK", PR_GET_TIMERSLACK, 0, 0);
  pr("PR_TASK_PERF_DISABLE", PR_TASK_PERF_EVENTS_DISABLE, 0, 0);
  pr("PR_MCE_KILL_GET", PR_MCE_KILL_GET, 0, 0);
  pr("PR_MCE_KILL", PR_MCE_KILL, 1, 1);
  pr("PR_MCE_KILL_GET", PR_MCE_KILL_GET, 0, 0);
  pr("PR_SET_MM", PR_SET_MM, PR_SET_MM_ARG_START, 0);
  v = -1;
  pr("PR_SET_CHILD_SUBREAPER", PR_SET_CHILD_SUBREAPER, 1, 0);
  prctl(PR_GET_CHILD_SUBREAPER, &v, 0, 0, 0);
  printf("%-24s %d\n", "PR_GET_CHILD_SUBREAPER v", v);
  {
    unsigned long a = 1;
    int r = prctl(PR_GET_TID_ADDRESS, &a, 0, 0, 0);
    printf("%-24s %s nonzero=%d\n", "PR_GET_TID_ADDRESS", r ? en(errno) : "0", a != 0 && a != 1);
  }
  pr("PR_GET_THP_DISABLE", PR_GET_THP_DISABLE, 0, 0);
  pr("PR_SET_THP_DISABLE", PR_SET_THP_DISABLE, 1, 0);
  pr("PR_GET_THP_DISABLE", PR_GET_THP_DISABLE, 0, 0);
  pr("PR_CAP_AMBIENT_IS_SET(0)", PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 0);
  pr("PR_CAP_AMBIENT_RAISE(0)", PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 0);
  pr("PR_CAP_AMBIENT_IS_SET(0)", PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 0);
  pr("PR_CAP_AMBIENT_CLEAR", PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0);
  pr("PR_CAP_AMBIENT_IS_SET(0)", PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 0);
  pr("PR_GET_SPECULATION(0)", 52, 0, 0);
  pr("PR_PAC_RESET_KEYS", 54, 0, 0);
  pr("PR_GET_TAGGED_ADDR", 56, 0, 0);
  pr("PR_SET_TAGGED_ADDR", 55, 0, 0);
  pr("PR_GET_IO_FLUSHER", 58, 0, 0);
  pr("PR_SET_SYSCALL_DISP", 59, 0, 0);
  pr("PR_PAC_GET_KEYS", 61, 0, 0);
  pr("PR_SCHED_CORE(0)", 62, 0, 0);
  pr("PR_GET_MDWE", 66, 0, 0);
  pr("PR_SET_MDWE", 65, 0, 0);
  pr("PR_GET_MEMORY_MERGE", 68, 0, 0);
  pr("PR_SET_VMA", 0x53564d41, 0, 0);
  pr("PR_SET_PTRACER", 0x59616d61, 0, 0);
  return 0;
}
