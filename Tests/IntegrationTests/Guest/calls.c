// Calls images use that libc does not fall back from: timerfd, memfd_create, copy_file_range,
// priorities, fadvise, sync_file_range, personality.
#define _GNU_SOURCE
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// READ_IMPLIES_EXEC across exec: the program's readable segments executable too (none r--p left)
static const char *rie_exec(void) {
  int pfd[2];
  if (pipe(pfd)) return "pipe";
  pid_t c = fork();
  if (!c) {
    dup2(pfd[1], 1);
    syscall(SYS_personality, 0x0400000);
    execl("/bin/busybox", "cat", "/proc/self/maps", (char *)NULL);
    _exit(1);
  }
  close(pfd[1]);
  static char buf[16384];
  size_t n = 0;
  ssize_t k;
  while (n < sizeof buf - 1 && (k = read(pfd[0], buf + n, sizeof buf - 1 - n)) > 0) n += (size_t)k;
  buf[n] = 0;
  close(pfd[0]);
  waitpid(c, NULL, 0);
  int seen = 0, ro = 0;
  for (char *l = strtok(buf, "\n"); l; l = strtok(NULL, "\n"))
    if (strstr(l, "busybox")) { seen++; if (strstr(l, " r--p ")) ro++; }
  return !seen ? "none" : ro ? "r--p" : "r-x";
}

// MMAP_PAGE_ZERO across exec: page 0 readable in the program run (as root: CAP_SYS_RAWIO), not without
static const char *page0_exec(char *self) {
  pid_t c = fork();
  if (!c) {
    syscall(SYS_personality, 0x0100000);
    execl(self, self, "page0", (char *)NULL);
    _exit(1);
  }
  int st;
  waitpid(c, &st, 0);
  return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "readable" : WIFSIGNALED(st) ? "fault" : "failed";
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "page0")) {  // (read from page 0: 0 when it is mapped)
    volatile char *zero = (volatile char *)(uintptr_t)strtoul("0", NULL, 10);
    return zero[0];
  }
  if (argc > 1 && !strcmp(argv[1], "page0-run")) { printf("page0=%s\n", page0_exec(argv[0])); return 0; }
  if (argc > 1 && !strcmp(argv[1], "membarrier")) {  // .NET's FlushProcessWriteBuffers: private expedited
    long q = syscall(SYS_membarrier, 0, 0);
    long before = syscall(SYS_membarrier, 8, 0);  // (not registered yet: EPERM)
    int e = errno;
    long reg = syscall(SYS_membarrier, 16, 0), after = syscall(SYS_membarrier, 8, 0);
    printf("membarrier %d %ld %s %ld %ld\n", (q & 8) != 0, before, strerror(e), reg, after);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "prio-range")) {  // .NET's Thread.Priority: the range of SCHED_OTHER's, then FIFO's
    long omax = syscall(SYS_sched_get_priority_max, 0), omin = syscall(SYS_sched_get_priority_min, 0);
    long fmax = syscall(SYS_sched_get_priority_max, 1), fmin = syscall(SYS_sched_get_priority_min, 1);
    long bad = syscall(SYS_sched_get_priority_max, 4);
    printf("prio %ld %ld %ld %ld %ld %s\n", omin, omax, fmin, fmax, bad, strerror(errno));
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "ktls")) {  // kernel TLS as OpenSSL asks for it: none (ENOENT, ENOPROTOOPT)
    int s = socket(AF_INET, SOCK_STREAM, 0);
    char ulp[16] = "x";
    socklen_t ul = sizeof ulp;
    int g = getsockopt(s, 6, 31, ulp, &ul);  // TCP_ULP: none yet
    printf("ulp get %d %u\n", g, (unsigned)ul);
    errno = 0;
    int u = setsockopt(s, 6, 31, "tls", 4);
    printf("ulp tls %d %s\n", u, strerror(errno));
    unsigned char info[56] = {0x03, 0x03, 51, 0};  // (TLS 1.2, AES-GCM-128: as tls12_crypto_info starts)
    errno = 0;
    int t = setsockopt(s, 282, 1, info, sizeof info);  // SOL_TLS, TLS_TX
    printf("tls tx %d %s\n", t, strerror(errno));
    // UDP's segmentation offload as QUIC stacks probe it: none (ENOPROTOOPT), so they send datagram by datagram
    int d = socket(AF_INET, SOCK_DGRAM, 0), seg = 1200, one = 1;
    errno = 0;
    int gs = setsockopt(d, 17, 103, &seg, sizeof seg);  // UDP_SEGMENT
    int ge = errno;
    errno = 0;
    int gr = setsockopt(d, 17, 104, &one, sizeof one);  // UDP_GRO
    printf("udp gso %d %s gro %d %s\n", gs, strerror(ge), gr, strerror(errno));
    // TCP MD5 signatures, as haproxy's tcp-md5sig sets them (a struct tcp_md5sig, 216 bytes): none either
    unsigned char md5[216] = {0};
    errno = 0;
    int m5 = setsockopt(s, 6, 14, md5, sizeof md5);  // TCP_MD5SIG
    int me = errno;
    errno = 0;
    int mx = setsockopt(s, 6, 32, md5, sizeof md5);  // TCP_MD5SIG_EXT
    printf("tcp md5 %d %s ext %d %s\n", m5, strerror(me), mx, strerror(errno));
    // what is not a TCP socket: a pipe ENOTSOCK, a unix socket EOPNOTSUPP, a UDP one ENOPROTOOPT (its ULP too)
    int pp[2], us[2];
    pipe(pp);
    socketpair(AF_UNIX, SOCK_STREAM, 0, us);
    errno = 0;
    int a1 = setsockopt(pp[0], 6, 31, "tls", 4);
    int e1 = errno;
    errno = 0;
    int a2 = setsockopt(us[0], 6, 31, "tls", 4);
    int e2 = errno;
    errno = 0;
    ul = sizeof ulp;
    int a3 = getsockopt(d, 6, 31, ulp, &ul);
    printf("not tcp %d %s %d %s %d %s\n", a1, strerror(e1), a2, strerror(e2), a3, strerror(errno));
    // another protocol's level: set on a UDP socket, get on a TCP one (SOL_TLS, SOL_UDP)
    errno = 0;
    int b1 = setsockopt(d, 6, 31, "tls", 4);
    int f1 = errno;
    errno = 0;
    ul = sizeof ulp;
    int b2 = getsockopt(s, 282, 1, ulp, &ul);
    int f2 = errno;
    errno = 0;
    ul = sizeof ulp;
    int b3 = getsockopt(s, 17, 103, ulp, &ul);
    printf("other level %d %s %d %s %d %s\n", b1, strerror(f1), b2, strerror(f2), b3, strerror(errno));
    return 0;
  }
  // timerfd: a 20 ms timer repeating every 10 ms, read after ~55 ms: several expirations
  int t = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
  struct itimerspec its = {{0, 10000000}, {0, 20000000}}, cur;
  timerfd_settime(t, 0, &its, NULL);
  struct pollfd pf = {t, POLLIN, 0};
  int ready = poll(&pf, 1, 1000);
  usleep(35000);
  uint64_t n = 0;
  read(t, &n, 8);
  timerfd_gettime(t, &cur);
  printf("timer=%d,%d,%d ", ready, n >= 3 && n <= 6, cur.it_interval.tv_nsec == 10000000);
  struct itimerspec off = {{0, 0}, {0, 0}};
  timerfd_settime(t, 0, &off, NULL);
  int nb = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
  printf("idle=%d ", (int)read(nb, &n, 8));
  // memfd: write, size, map shared
  int m = memfd_create("x", MFD_CLOEXEC);
  ftruncate(m, 4096);
  char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
  strcpy(p, "memfd");
  char b[8] = {0};
  pread(m, b, 5, 0);  // the mapping's bytes, with no msync: one page cache, as on Linux
  pwrite(m, "W", 1, 10);
  char seen = p[10];  // the write, through the mapping
  lseek(m, 0, SEEK_SET);
  char rb[8] = {0};
  read(m, rb, 5);
  strcpy(p + 100, "fresh");
  pread(m, p + 200, 5, 100);  // into the mapping itself, from what the mapping just changed
  printf("memfd=%s,%c,%s,%.5s ", b, seen, rb, p + 200);
  // copy_file_range from the memfd into a file, with offsets
  int f = open("/tmp/cfr", O_RDWR | O_CREAT | O_TRUNC, 0600);
  loff_t oi = 1, oo = 0;
  ssize_t c = copy_file_range(m, &oi, f, &oo, 4, 0);
  char b2[8] = {0};
  pread(f, b2, 4, 0);
  ftruncate(m, 2);
  ftruncate(m, 4096);
  printf("trunc=%d,%d ", p[1] == 'e', p[3]);
  printf("copy=%zd,%s,%lld ", c, b2, (long long)oi);
  int set = setpriority(PRIO_PROCESS, 0, 5);
  int got = getpriority(PRIO_PROCESS, 0);
  printf("prio=%d,%d ", set, got);
  loff_t a = 0, b2o = 2;
  printf("overlap=%d ", (int)copy_file_range(f, &a, f, &b2o, 4, 0));
  printf("advise=%d sync=%d ", posix_fadvise(f, 0, 0, POSIX_FADV_SEQUENTIAL), sync_file_range(f, 0, 0, 0));
  // personality: read, set (the old one back), read again
  long p0 = syscall(SYS_personality, 0xffffffff), p1 = syscall(SYS_personality, 0x0040000), p2 = syscall(SYS_personality, 0xffffffff);
  long l32 = syscall(SYS_personality, 0x0008), l32e = errno, p3 = syscall(SYS_personality, 0xffffffff);  // PER_LINUX32: EINVAL, nothing changed
  struct utsname un;
  syscall(SYS_personality, 0x0020000);  // UNAME26
  uname(&un);
  syscall(SYS_personality, 0);
  // READ_IMPLIES_EXEC: a readable mapping executable too (/proc/self/maps says r-x)
  syscall(SYS_personality, 0x0400000);
  char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint64_t heap = (uint64_t)syscall(SYS_brk, 0), grown = (uint64_t)syscall(SYS_brk, heap + 65536);  // (the heap grown under it too)
  syscall(SYS_personality, 0);
  char line[256], want[32], perms[8] = "none";
  snprintf(want, sizeof want, "%lx-", (unsigned long)ro);
  FILE *maps = fopen("/proc/self/maps", "r");
  char bwant[32], bperms[8] = "none";
  snprintf(bwant, sizeof bwant, "-%lx ", (unsigned long)((grown + 4095) & ~4095ull));
  while (maps && fgets(line, sizeof line, maps)) {
    if (!strncmp(line, want, strlen(want))) sscanf(line, "%*s %4s", perms);
    if (grown > heap && strstr(line, bwant)) sscanf(line, "%*s %4s", bperms);  // (the area ending where the heap now ends)
  }
  if (maps) fclose(maps);
  printf("persona=%ld,%ld,%lx uname26=%.6s rie=%s linux32=%s rie-exec=%s rie-brk=%s\n", p0, p1, p2, un.release, perms,
         l32 == -1 && l32e == EINVAL && p3 == 0x0040000 ? "EINVAL" : "taken", rie_exec(), bperms);
  return 0;
}
