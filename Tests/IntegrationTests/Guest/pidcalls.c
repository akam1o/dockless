// pidcalls: the calls that take a pid (sched_*, ioprio_*, prlimit64, getpriority), for this process (0, its own
// pid), one there is not (ESRCH), and a negative one (EINVAL), with what they answer, as Linux does
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sched/types.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static long e(long r) { return r < 0 ? -errno : r; }
#define NOPID 4000000

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int me = getpid();
  struct sched_param sp = {0};
  printf("getscheduler %ld %ld %ld %ld\n", e(syscall(SYS_sched_getscheduler, 0)), e(syscall(SYS_sched_getscheduler, me)),
         e(syscall(SYS_sched_getscheduler, NOPID)), e(syscall(SYS_sched_getscheduler, -1)));
  printf("getparam %ld %ld %ld %ld null=%ld\n", e(syscall(SYS_sched_getparam, 0, &sp)), e(syscall(SYS_sched_getparam, me, &sp)),
         e(syscall(SYS_sched_getparam, NOPID, &sp)), e(syscall(SYS_sched_getparam, -1, &sp)), e(syscall(SYS_sched_getparam, 0, NULL)));
  printf("setparam %ld %ld %ld prio1=%ld\n", e(syscall(SYS_sched_setparam, 0, &sp)), e(syscall(SYS_sched_setparam, NOPID, &sp)),
         e(syscall(SYS_sched_setparam, -1, &sp)), e(syscall(SYS_sched_setparam, 0, &(struct sched_param){1})));
  printf("setscheduler %ld %ld %ld badpolicy=%ld\n", e(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp)),
         e(syscall(SYS_sched_setscheduler, NOPID, SCHED_OTHER, &sp)), e(syscall(SYS_sched_setscheduler, -1, SCHED_OTHER, &sp)),
         e(syscall(SYS_sched_setscheduler, 0, 99, &sp)));
  // SCHED_BATCH and back: what getscheduler says between
  long b = e(syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &sp));
  long g = e(syscall(SYS_sched_getscheduler, 0));
  long o = e(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp));
  printf("batch %ld %ld %ld %ld\n", b, g, o, e(syscall(SYS_sched_getscheduler, 0)));
  unsigned long mask[16];
  long n = e(syscall(SYS_sched_getaffinity, 0, sizeof mask, mask));
  printf("getaffinity %d %ld %ld small=%ld\n", n > 0, e(syscall(SYS_sched_getaffinity, NOPID, sizeof mask, mask)),
         e(syscall(SYS_sched_getaffinity, -1, sizeof mask, mask)), e(syscall(SYS_sched_getaffinity, 0, 4, mask)));
  printf("setaffinity %ld %ld %ld\n", e(syscall(SYS_sched_setaffinity, 0, n > 0 ? n : 8, mask)), e(syscall(SYS_sched_setaffinity, NOPID, 8, mask)),
         e(syscall(SYS_sched_setaffinity, -1, 8, mask)));
  struct timespec ts;
  long rr = e(syscall(SYS_sched_rr_get_interval, 0, &ts));
  printf("rr_interval %ld %lld.%09ld %ld %ld\n", rr, (long long)ts.tv_sec, ts.tv_nsec, e(syscall(SYS_sched_rr_get_interval, NOPID, &ts)),
         e(syscall(SYS_sched_rr_get_interval, -1, &ts)));
  struct sched_attr at;
  memset(&at, 0, sizeof at);
  long ga = e(syscall(SYS_sched_getattr, 0, &at, sizeof at, 0));
  printf("getattr %ld size=%u policy=%u nice=%d %ld %ld\n", ga, at.size, at.sched_policy, at.sched_nice, e(syscall(SYS_sched_getattr, NOPID, &at, sizeof at, 0)),
         e(syscall(SYS_sched_getattr, -1, &at, sizeof at, 0)));
  // sched_setattr: SCHED_BATCH with nice 5, then what getattr, getscheduler and getpriority say; back to SCHED_OTHER
  memset(&at, 0, sizeof at);
  at.size = sizeof at; at.sched_policy = SCHED_BATCH; at.sched_nice = 5;
  long sa = e(syscall(SYS_sched_setattr, 0, &at, 0));
  memset(&at, 0, sizeof at);
  syscall(SYS_sched_getattr, 0, &at, sizeof at, 0);
  printf("setattr %ld policy=%u nice=%d sched=%ld prio=%ld", sa, at.sched_policy, at.sched_nice, e(syscall(SYS_sched_getscheduler, 0)),
         e(syscall(SYS_getpriority, PRIO_PROCESS, 0)));
  memset(&at, 0, sizeof at);
  at.size = sizeof at; at.sched_nice = 5;  // (back to SCHED_OTHER, its nice kept: lower takes CAP_SYS_NICE)
  long back = e(syscall(SYS_sched_setattr, 0, &at, 0));
  at.size = 47;
  long small = e(syscall(SYS_sched_setattr, 0, &at, 0));
  at.size = sizeof at; at.sched_policy = 99;
  printf(" back=%ld small=%ld badpolicy=%ld nopid=%ld flags=%ld\n", back, small, e(syscall(SYS_sched_setattr, 0, &at, 0)),
         e(syscall(SYS_sched_setattr, NOPID, &(struct sched_attr){.size = sizeof at}, 0)), e(syscall(SYS_sched_setattr, 0, &(struct sched_attr){.size = sizeof at}, 1)));
  struct rlimit64 { unsigned long long cur, max; } rl;
  printf("prlimit %ld %ld %ld\n", e(syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, NULL, &rl)), e(syscall(SYS_prlimit64, NOPID, RLIMIT_NOFILE, NULL, &rl)),
         e(syscall(SYS_prlimit64, -1, RLIMIT_NOFILE, NULL, &rl)));
  printf("getpriority %ld %ld\n", e(syscall(SYS_getpriority, PRIO_PROCESS, NOPID)), e(syscall(SYS_getpriority, PRIO_PROCESS, -1)));
  // ioprio: IOPRIO_WHO_PROCESS (1), _PGRP (2), _USER (3); a class in the top 3 bits of 16
  printf("ioprio_get %ld %ld %ld %ld %ld badwho=%ld\n", e(syscall(SYS_ioprio_get, 1, 0)), e(syscall(SYS_ioprio_get, 1, me)), e(syscall(SYS_ioprio_get, 1, NOPID)),
         e(syscall(SYS_ioprio_get, 2, 0)), e(syscall(SYS_ioprio_get, 3, 0)), e(syscall(SYS_ioprio_get, 9, 0)));
  long s1 = e(syscall(SYS_ioprio_set, 1, 0, (2 << 13) | 7));  // best effort, level 7
  long g1 = e(syscall(SYS_ioprio_get, 1, 0));
  long s2 = e(syscall(SYS_ioprio_set, 1, 0, (3 << 13)));  // idle
  long g2 = e(syscall(SYS_ioprio_get, 1, 0));
  printf("ioprio_set %ld %ld %ld %ld nopid=%ld badclass=%ld badlevel=%ld\n", s1, g1, s2, g2, e(syscall(SYS_ioprio_set, 1, NOPID, 2 << 13)),
         e(syscall(SYS_ioprio_set, 1, 0, 5 << 13)), e(syscall(SYS_ioprio_set, 1, 0, (2 << 13) | 8)));
  return 0;
}
