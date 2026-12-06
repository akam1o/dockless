// Calls images use that libc does not fall back from: timerfd, memfd_create, copy_file_range,
// priorities, fadvise, sync_file_range.
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

int main(void) {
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
  printf("advise=%d sync=%d\n", posix_fadvise(f, 0, 0, POSIX_FADV_SEQUENTIAL), sync_file_range(f, 0, 0, 0));
  return 0;
}
