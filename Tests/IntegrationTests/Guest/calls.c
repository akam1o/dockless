// Calls images use that libc does not fall back from: timerfd, memfd_create, copy_file_range,
// priorities, fadvise, sync_file_range, personality.
#define _GNU_SOURCE
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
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

// views2's signal handler: where it ran (a local's address: on the alternate stack)
static volatile uintptr_t alt_at;
static void alt_handler(int sig) {
  volatile int here = sig;
  alt_at = (uintptr_t)&here;
}

static int mapped(uintptr_t a) {
  FILE *f = fopen("/proc/self/maps", "r");
  if (!f) return 1;
  char line[512];
  unsigned long start, end;
  int found = 0;
  while (fgets(line, sizeof line, f)) {
    if (sscanf(line, "%lx-%lx", &start, &end) == 2 && start <= a && a < end) {
      found = 1;
      break;
    }
  }
  fclose(f);
  return found;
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
  if (argc > 1 && !strcmp(argv[1], "views")) {  // a memfd mapped twice at 4 KB phases that differ (CoreCLR's W^X)
    int fd = memfd_create("views", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 0x10000)) return 1;
    // rw: the memfd from offset 0, where dockless puts it; x: fixed in a reservation of the program's own, the file
    // from 4 KB at a 16 KB boundary (another phase), as CoreCLR's executable views are
    uint8_t *rw = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t *res = mmap(NULL, 0x20000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *x = (uint8_t *)(((uintptr_t)res + 0x3fff) & ~(uintptr_t)0x3fff);
    if (rw == MAP_FAILED || res == MAP_FAILED || mmap(x, 0x8000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0x1000) != x) return 1;
    for (int i = 0; i < 0x8000; i++) rw[0x1000 + i] = (uint8_t)(i * 7 + 1);
    int seen = 1;
    for (int i = 0; i < 0x8000; i++) seen &= x[i] == (uint8_t)(i * 7 + 1);
    x[0x5004] = 0xa5;  // the other way: through x, seen through rw
    int back = rw[0x6004] == 0xa5;
    // code written through rw, run through x made executable (a 16 KB chunk's second page: another one's in rw)
    static const uint32_t ret42[] = {0x52800540, 0xd65f03c0};  // mov w0, #42; ret
    memcpy(rw + 0x3000, ret42, sizeof ret42);
    mprotect(x, 0x8000, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)x + 0x2000, (char *)x + 0x2008);
    int ran = ((int (*)(void))(x + 0x2000))();
    mprotect(x, 0x8000, PROT_READ | PROT_WRITE);
    // a host call's buffer in x: read(2) into it, write(2) out of it
    int p[2];
    if (pipe(p)) return 1;
    write(p[1], "views!", 6);
    int rd = read(p[0], x + 0x6ffd, 6) == 6 && !memcmp(rw + 0x7ffd, "views!", 6);
    int wr = write(p[1], x + 0x6ffd, 6) == 6;
    char got[6];
    wr &= read(p[0], got, 6) == 6 && !memcmp(got, "views!", 6);
    // pwrite to the memfd itself out of x, across a page of it: the file's bytes and every view's
    int pw = pwrite(fd, x + 0x2ffe, 4, 0xa000) == 4 && !memcmp(rw + 0xa000, rw + 0x3ffe, 4);
    // one page fixed in a 16 KB chunk whose other pages are private ones touched before and after it
    uint8_t *res2 = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *q = (uint8_t *)(((uintptr_t)res2 + 0x3fff) & ~(uintptr_t)0x3fff);
    q[0x1000] = 1;
    if (mmap(q, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != q) return 1;
    q[0x2000] = 2;
    q[0] = 0x77;
    rw[1] = 0x66;
    int part = rw[0] == 0x77 && q[1] == 0x66 && q[0x1000] == 1 && q[0x2000] == 2;
    // a child's write through x, seen through the parent's rw
    pid_t c = fork();
    if (!c) { x[0x10] = 0x5a; _exit(0); }
    waitpid(c, NULL, 0);
    printf("views %d %d %d %d %d %d %d %d\n", seen, back, ran, rd, wr, pw, part, rw[0x1010] == 0x5a);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "views2")) {  // what else meets a memfd's pages at another 4 KB phase
    int fd = memfd_create("views2", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 0x20000)) return 1;
    uint8_t *rw = mmap(NULL, 0x20000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t *res = mmap(NULL, 0x30000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *x = (uint8_t *)(((uintptr_t)res + 0x3fff) & ~(uintptr_t)0x3fff);
    if (rw == MAP_FAILED || res == MAP_FAILED || mmap(x, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0x1000) != x) return 1;
    // a signal on an alternate stack there: its frame written there (seen through rw), the handler run on it, the
    // interrupted code back as it was
    stack_t ss = {.ss_sp = x, .ss_size = 0x8000, .ss_flags = 0};
    struct sigaction sa = {0};
    sa.sa_handler = alt_handler;
    sa.sa_flags = SA_ONSTACK;
    if (sigaltstack(&ss, NULL) || sigaction(SIGUSR1, &sa, NULL)) return 1;
    volatile int keep = 12345;
    raise(SIGUSR1);
    int framed = 0;
    for (int i = 0x8000; i < 0x9000; i++) framed |= rw[i];
    int alt = alt_at >= (uintptr_t)x && alt_at < (uintptr_t)x + 0x8000 && keep == 12345 && framed;
    // FUTEX_WAKE_OP's second word there (set to 7 if it was 1), and a FUTEX_WAIT's timeout read from there
    uint32_t *w2 = (uint32_t *)(x + 0x9000);
    *w2 = 1;
    long n = syscall(SYS_futex, rw + 0x10000, 5, 1, 1, w2, (7 << 12) | 1);  // FUTEX_OP(SET, 7, CMP_EQ, 1)
    int wop = n == 0 && *(uint32_t *)(rw + 0xa000) == 7;
    struct timespec *ts = (struct timespec *)(x + 0xa000);
    ts->tv_sec = 0;
    ts->tv_nsec = 1000000;
    uint32_t fw = 0;
    long tw = syscall(SYS_futex, &fw, 0, 0, ts, NULL, 0);
    int tmo = tw == -1 && errno == ETIMEDOUT;
    // a mapping at another phase placed where it lines up with the object (dockless puts it 4 KB into a chunk, its
    // last page free too), a private page fixed in either free page beside it: its pages still the file's
    // (second time, fix and touch both private pages before the first touch of the shared mapping)
    int fixed = -1;
    uint8_t *l = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x11000);
    if (l == MAP_FAILED) return 1;
    l[0] = 0x31;
    uint8_t *before = l - 0x1000, *after = l + 0x2000;
    if (((uintptr_t)l & 0x3fff) == 0x1000 && !mapped((uintptr_t)before) && !mapped((uintptr_t)after)) {  // (both free)
      if (mmap(before, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != before) return 1;
      if (mmap(after, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != after) return 1;
      before[0] = 0x41;
      after[0] = 0x42;
      l[1] = 0x32;
      rw[0x11002] = 0x33;
      rw[0x12000] = 0x34;
      fixed = rw[0x11000] == 0x31 && rw[0x11001] == 0x32 && l[2] == 0x33 && l[0x1000] == 0x34 && before[0] == 0x41 && after[0] == 0x42;
    }
    uint8_t *l2 = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x15000);
    if (l2 == MAP_FAILED) return 1;
    int untouched = -1;
    uint8_t *before2 = l2 - 0x1000, *after2 = l2 + 0x2000;
    if (((uintptr_t)l2 & 0x3fff) == 0x1000 && !mapped((uintptr_t)before2) && !mapped((uintptr_t)after2)) {  // (both free)
      if (mmap(before2, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != before2) return 1;
      if (mmap(after2, 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != after2) return 1;
      before2[0] = 0x51;
      after2[0] = 0x52;
      l2[0] = 0x53;
      rw[0x15001] = 0x54;
      rw[0x16000] = 0x55;
      untouched = rw[0x15000] == 0x53 && l2[1] == 0x54 && l2[0x1000] == 0x55 && before2[0] == 0x51 && after2[0] == 0x52;
    }
    // a wake through an untouched alias (the child waits through rw)
    uint32_t *word = (uint32_t *)(rw + 0x1c000);
    *word = 0;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
      syscall(SYS_futex, word, 0 /* FUTEX_WAIT, shared */, 0, NULL, NULL, 0);
      _exit(0);
    }
    uint8_t *alias = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0x1c000);
    long w = 0;
    for (int i = 0; alias != MAP_FAILED && i < 400; i++) {
      w = syscall(SYS_futex, alias, 1 /* FUTEX_WAKE, shared */, 1, NULL, NULL, 0);
      if (w == 1) break;
      usleep(5000);
    }
    if (w != 1) kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    int wake = w == 1;
    // an eventfd counter across two pages of x, seen through rw
    int e = eventfd(0, EFD_NONBLOCK);
    uint64_t count = 0x123456789abcdef0ull;
    memcpy(x + 0xdffc, &count, 8);
    if (e < 0 || write(e, x + 0xdffc, 8) != 8) return 1;
    memset(x + 0xdffc, 0, 8);
    if (read(e, x + 0xdffc, 8) != 8 || memcmp(rw + 0xeffc, &count, 8)) return 1;
    close(e);
    // clocks written through x (seen through rw)
    struct timespec *cts = (struct timespec *)(x + 0xb000);
    struct timeval *ctv = (struct timeval *)(x + 0xb010);
    long rc1 = syscall(SYS_clock_gettime, CLOCK_MONOTONIC, cts);
    long rc2 = syscall(SYS_gettimeofday, ctv, NULL);
    int clk = rc1 == 0 && rc2 == 0 && (cts->tv_sec || cts->tv_nsec) && ctv->tv_sec > 1000000000 &&
              !memcmp(rw + 0xc000, cts, sizeof *cts) && !memcmp(rw + 0xc010, ctv, sizeof *ctv);
    // an undefined instruction fetched through x (SIGILL in the child)
    child = fork();
    if (child < 0) return 1;
    if (!child) {
      *(uint32_t *)(rw + 0xd000) = 0;  // UDF #0
      if (mprotect(x + 0xc000, 0x1000, PROT_READ | PROT_EXEC)) _exit(1);
      __builtin___clear_cache((char *)x + 0xc000, (char *)x + 0xd000);
      ((void (*)(void))(x + 0xc000))();
      _exit(1);
    }
    int st;
    if (waitpid(child, &st, 0) != child) return 1;
    int ill = WIFSIGNALED(st) && WTERMSIG(st) == SIGILL;
    printf("views2 %d %d %d %d %d %d %d %d\n", alt, wop, tmo, fixed, untouched, wake, clk, ill);
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "xattr-null")) {
    char buf[16];
    long r = syscall(SYS_getxattr, NULL, "user.x", buf, sizeof buf);
    printf("xattr-null %d\n", r == -1 && errno == EFAULT);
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
  // timerfd: a 20 ms timer repeating every 10 ms, read after ~55 ms: several expirations (no more than the
  // time that went by allows: a loaded machine sleeps longer)
  int t = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
  struct itimerspec its = {{0, 10000000}, {0, 20000000}}, cur;
  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  timerfd_settime(t, 0, &its, NULL);
  struct pollfd pf = {t, POLLIN, 0};
  int ready = poll(&pf, 1, 1000);
  usleep(35000);
  uint64_t n = 0;
  read(t, &n, 8);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
  timerfd_gettime(t, &cur);
  printf("timer=%d,%d,%d ", ready, n >= 3 && (long)n <= (ms - 20) / 10 + 2, cur.it_interval.tv_nsec == 10000000);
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
