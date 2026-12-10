// what socket options do to messages, and prctl's options that act: one line each, compared with Docker's
// on arm64 Linux line for line
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// a datagram from a to b (bound to loopback), received with the control messages the options give: each as
// level/type/len, and what is checked of it
static void cmsgs(const char *name, int fam, int lv, int o) {
  int a = socket(fam, SOCK_DGRAM, 0), b = socket(fam, SOCK_DGRAM, 0), one = 1;
  struct sockaddr_storage ss = {0};
  socklen_t sl;
  if (fam == AF_INET) {
    struct sockaddr_in *s = (void *)&ss;
    s->sin_family = AF_INET; s->sin_addr.s_addr = htonl(INADDR_LOOPBACK); sl = sizeof *s;
  } else {
    struct sockaddr_in6 *s = (void *)&ss;
    s->sin6_family = AF_INET6; s->sin6_addr = in6addr_loopback; sl = sizeof *s;
  }
  bind(b, (void *)&ss, sl);
  getsockname(b, (void *)&ss, &sl);
  int r = setsockopt(b, lv, o, &one, sizeof one);
  sendto(a, "x", 1, 0, (void *)&ss, sl);
  char buf[8], cb[256];
  struct iovec v = {buf, sizeof buf};
  struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
  ssize_t n = recvmsg(b, &m, 0);
  printf("%-22s set=%d n=%zd", name, r, n);
  for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h)) {
    printf(" [%d/%d/%zu", h->cmsg_level, h->cmsg_type, (size_t)h->cmsg_len);
    unsigned char *d = CMSG_DATA(h);
    if (h->cmsg_level == SOL_SOCKET && (h->cmsg_type == SO_TIMESTAMP || h->cmsg_type == SO_TIMESTAMPNS)) {
      struct timespec now; clock_gettime(CLOCK_REALTIME, &now);
      long long s, f; memcpy(&s, d, 8); memcpy(&f, d + 8, 8);
      printf(" near=%d sub_ok=%d", (s - now.tv_sec) * (s - now.tv_sec) <= 4, f >= 0 && f < (h->cmsg_type == SO_TIMESTAMP ? 1000000 : 1000000000));
    }
    if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO) {
      struct in_pktinfo p; memcpy(&p, d, sizeof p);
      printf(" if=%d addr=%08x", p.ipi_ifindex, ntohl(p.ipi_addr.s_addr));
    }
    if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_TTL) { int t; memcpy(&t, d, 4); printf(" ttl=%d", t); }
    if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_TOS) printf(" tos=%d", d[0]);
    if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_PKTINFO) {
      struct in6_pktinfo p; memcpy(&p, d, sizeof p);
      printf(" if=%d lo=%d", p.ipi6_ifindex, !memcmp(&p.ipi6_addr, &in6addr_loopback, 16));
    }
    if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_HOPLIMIT) { int t; memcpy(&t, d, 4); printf(" hops=%d", t); }
    if (h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_TCLASS) { int t; memcpy(&t, d, 4); printf(" tclass=%d", t); }
    printf("]");
  }
  printf("\n");
  close(a); close(b);
}

static int listener(struct sockaddr_in *s) {
  int l = socket(AF_INET, SOCK_STREAM, 0);
  socklen_t sl = sizeof *s;
  memset(s, 0, sizeof *s);
  s->sin_family = AF_INET; s->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  bind(l, (void *)s, sl);
  listen(l, 4);
  getsockname(l, (void *)s, &sl);
  return l;
}

static void *thread_name(void *x) {
  (void)x;
  char n[16] = {0};
  prctl(PR_SET_NAME, "worker", 0, 0, 0);
  prctl(PR_GET_NAME, n, 0, 0, 0);
  printf("%-22s %s\n", "thread PR_GET_NAME", n);
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  cmsgs("SO_TIMESTAMP", AF_INET, SOL_SOCKET, SO_TIMESTAMP);
  cmsgs("SO_TIMESTAMPNS", AF_INET, SOL_SOCKET, SO_TIMESTAMPNS);
  cmsgs("IP_PKTINFO", AF_INET, IPPROTO_IP, IP_PKTINFO);
  cmsgs("IP_RECVTTL", AF_INET, IPPROTO_IP, IP_RECVTTL);
  cmsgs("IP_RECVTOS", AF_INET, IPPROTO_IP, IP_RECVTOS);
  cmsgs("IPV6_RECVPKTINFO", AF_INET6, IPPROTO_IPV6, IPV6_RECVPKTINFO);
  cmsgs("IPV6_RECVHOPLIMIT", AF_INET6, IPPROTO_IPV6, IPV6_RECVHOPLIMIT);
  cmsgs("IPV6_RECVTCLASS", AF_INET6, IPPROTO_IPV6, IPV6_RECVTCLASS);
  {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    char b[4];
    struct iovec v = {b, 4};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1};
    ssize_t n = recvmsg(u, &m, MSG_ERRQUEUE);
    printf("%-22s %zd %s\n", "recvmsg MSG_ERRQUEUE", n, n < 0 && errno == EAGAIN ? "EAGAIN" : "other");
    n = recv(u, b, 4, MSG_ERRQUEUE);
    printf("%-22s %zd %s\n", "recv MSG_ERRQUEUE", n, n < 0 && errno == EAGAIN ? "EAGAIN" : "other");
    close(u);
  }
  {
    struct sockaddr_in s;
    int l = listener(&s), acc = -1;
    socklen_t al = sizeof acc;
    getsockopt(l, SOL_SOCKET, SO_ACCEPTCONN, &acc, &al);
    printf("%-22s %d\n", "SO_ACCEPTCONN listen", acc);
    struct tcp_info ti; socklen_t tl = sizeof ti;
    getsockopt(l, IPPROTO_TCP, TCP_INFO, &ti, &tl);
    printf("%-22s state=%d\n", "TCP_INFO listener", ti.tcpi_state);
    int c = socket(AF_INET, SOCK_STREAM, 0);
    ssize_t n = sendto(c, "hello", 5, MSG_FASTOPEN, (void *)&s, sizeof s);
    int a = accept(l, NULL, NULL);
    char b[16] = {0};
    ssize_t g = read(a, b, sizeof b - 1);
    printf("%-22s sent=%zd got=%zd %s\n", "MSG_FASTOPEN", n, g, b);
    tl = sizeof ti;
    getsockopt(c, IPPROTO_TCP, TCP_INFO, &ti, &tl);
    printf("%-22s state=%d len_ok=%d\n", "TCP_INFO connected", ti.tcpi_state, tl >= 104);
    int one = 1;
    setsockopt(a, IPPROTO_TCP, TCP_INQ, &one, sizeof one);
    write(c, "abcdef", 6);
    usleep(100000);
    char cb[64];
    struct iovec v = {b, 2};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb};
    n = recvmsg(a, &m, 0);
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    int q = -1;
    if (h && h->cmsg_level == IPPROTO_TCP && h->cmsg_type == TCP_CM_INQ) memcpy(&q, CMSG_DATA(h), 4);
    printf("%-22s n=%zd inq=%d\n", "TCP_INQ", n, q);
    struct linger lg = {1, 5};
    setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
    struct linger lg2 = {0}; socklen_t ll = sizeof lg2;
    getsockopt(c, SOL_SOCKET, SO_LINGER, &lg2, &ll);
    printf("%-22s on=%d secs=%d\n", "SO_LINGER", lg2.l_onoff, lg2.l_linger);
    struct timeval tv = {1, 500000}, tv2 = {0};
    socklen_t tvl = sizeof tv2;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    getsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv2, &tvl);
    printf("%-22s %ld.%06ld len=%u\n", "SO_RCVTIMEO", (long)tv2.tv_sec, (long)tv2.tv_usec, tvl);
    int prot = -1; socklen_t pl = sizeof prot;
    getsockopt(a, SOL_SOCKET, SO_PROTOCOL, &prot, &pl);
    printf("%-22s %d\n", "SO_PROTOCOL accepted", prot);
    close(a); close(c); close(l);
  }
  {
    pthread_t th;
    pthread_create(&th, NULL, thread_name, NULL);
    pthread_join(th, NULL);
    char n[16] = {0};
    prctl(PR_GET_NAME, n, 0, 0, 0);
    printf("%-22s %s\n", "main PR_GET_NAME", n);
  }
  {
    // a subreaper: the orphan of its child comes to it
    prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    int p[2];
    pipe(p);
    pid_t me = getpid(), c = fork();
    if (!c) {
      if (!fork()) { usleep(200000); pid_t pp = getppid(); write(p[1], &pp, sizeof pp); _exit(0); }
      _exit(0);
    }
    waitpid(c, NULL, 0);
    pid_t pp = 0;
    read(p[0], &pp, sizeof pp);
    int st;
    pid_t w = wait(&st);
    printf("%-22s parent_is_me=%d reaped=%d\n", "PR_SET_CHILD_SUBREAPER", pp == me, w > 0);
  }
  {
    int d0 = prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    pid_t c = fork();
    if (!c) { _exit(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0)); }
    int st;
    waitpid(c, &st, 0);
    printf("%-22s before=%d child=%d\n", "PR_SET_DUMPABLE fork", d0, WEXITSTATUS(st));
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
  }
  return 0;
}
