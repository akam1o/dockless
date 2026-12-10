// pidperms: whose scheduling and I/O priorities a process may change, and what is each thread's own (as
// Linux's, the caller with CAP_SYS_NICE: docker run --cap-add SYS_NICE)
//   another uid's process: sched_setscheduler, sched_setparam, sched_setattr, setpriority, ioprio_set
//   (a thread, a process group, a user) refused
//   nice a thread's own (sched_setattr, setpriority); SCHED_RESET_ON_FORK's fork; the flag kept; util clamps;
//   sched_rr_get_interval without a timespec; prlimit64 by a thread's id
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sched/types.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static long e(long r) { return r < 0 ? -errno : r; }
#define NOPID 4000000
// (linux/sched.h's, which <sched.h> does not let in)
#define SCHED_RESET_ON_FORK 0x40000000
#define SCHED_FLAG_KEEP_POLICY 0x08
#define SCHED_FLAG_KEEP_PARAMS 0x10
#define SCHED_FLAG_KEEP_ALL (SCHED_FLAG_KEEP_POLICY | SCHED_FLAG_KEEP_PARAMS)
#define SCHED_FLAG_UTIL_CLAMP_MIN 0x20
#define SCHED_FLAG_UTIL_CLAMP_MAX 0x40
#define SCHED_FLAG_UTIL_CLAMP (SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX)

static int getnice(int tid) {
  struct sched_attr a;
  memset(&a, 0, sizeof a);
  return syscall(SYS_sched_getattr, tid, &a, sizeof a, 0) ? -100 : a.sched_nice;
}
static long setnice(int tid, int nice) {
  struct sched_attr a = {.size = sizeof a, .sched_nice = nice};
  return e(syscall(SYS_sched_setattr, tid, &a, 0));
}

static int go, tid2;  // (handed over with __atomic: the worker's tid, the main thread's go)
static void *worker(void *x) {
  (void)x;
  __atomic_store_n(&tid2, (int)syscall(SYS_gettid), __ATOMIC_RELEASE);
  while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) usleep(1000);
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  int parent = getpid();
  struct sched_param sp = {0};
  // another uid's (this one, uid 0): a child of uid 1000, no capability, refused
  pid_t c = fork();
  if (!c) {
    if (setresuid(1000, 1000, 1000)) _exit(9);
    struct sched_attr a = {.size = sizeof a, .sched_nice = 3};
    printf("other sched %ld %ld %ld setpriority %ld\n", e(syscall(SYS_sched_setscheduler, parent, SCHED_BATCH, &sp)),
           e(syscall(SYS_sched_setparam, parent, &sp)), e(syscall(SYS_sched_setattr, parent, &a, 0)),
           e(syscall(SYS_setpriority, PRIO_PROCESS, parent, 10)));
    printf("other ioprio %ld %ld %ld\n", e(syscall(SYS_ioprio_set, 1, parent, 3 << 13)), e(syscall(SYS_ioprio_set, 2, getpgid(parent), 3 << 13)),
           e(syscall(SYS_ioprio_set, 3, 0, 3 << 13)));  // (who 0: uid 0's threads, as Linux takes it, not the caller's)
    // SCHED_RESET_ON_FORK, once set, not taken off without CAP_SYS_NICE (its own: allowed to set)
    long on = e(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER | SCHED_RESET_ON_FORK, &sp));  // (one after the other)
    long off = e(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp));
    printf("reset-flag %ld %ld\n", on, off);
    _exit(0);
  }
  waitpid(c, NULL, 0);
  printf("after other: sched=%ld nice=%d ioprio=%ld\n", e(syscall(SYS_sched_getscheduler, 0)), getnice(0), e(syscall(SYS_ioprio_get, 1, 0)));
  // nice: each thread's own
  pthread_t th;
  pthread_create(&th, NULL, worker, NULL);
  while (!__atomic_load_n(&tid2, __ATOMIC_ACQUIRE)) usleep(1000);
  long s1 = setnice(tid2, 7);
  printf("thread nice set=%ld main=%d thread=%d prio main=%ld thread=%ld\n", s1, getnice(0), getnice(tid2),
         e(syscall(SYS_getpriority, PRIO_PROCESS, 0)), e(syscall(SYS_getpriority, PRIO_PROCESS, tid2)));
  long s2 = e(syscall(SYS_setpriority, PRIO_PROCESS, tid2, 4));
  printf("setpriority thread=%ld main=%d thread=%d ioprio-grp=%ld\n", s2, getnice(0), getnice(tid2), e(syscall(SYS_ioprio_get, 2, 0)));
  struct { unsigned long long cur, max; } rl;  // (another thread's, the worker still there)
  printf("prlimit by tid %ld\n", e(syscall(SYS_prlimit64, tid2, RLIMIT_NOFILE, NULL, &rl)));
  __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
  pthread_join(th, NULL);
  // SCHED_RESET_ON_FORK: a real-time policy back to SCHED_OTHER in the child, BATCH kept, a nice below 0 back to 0
  struct sched_param rt = {.sched_priority = 10};
  long f = e(syscall(SYS_sched_setscheduler, 0, SCHED_FIFO | SCHED_RESET_ON_FORK, &rt));
  c = fork();
  if (!c) {
    struct sched_param p;
    syscall(SYS_sched_getparam, 0, &p);
    printf("fork fifo: set=%ld sched=%ld prio=%d\n", f, e(syscall(SYS_sched_getscheduler, 0)), p.sched_priority);
    _exit(0);
  }
  waitpid(c, NULL, 0);
  syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &sp);
  long b = e(syscall(SYS_sched_setscheduler, 0, SCHED_BATCH | SCHED_RESET_ON_FORK, &sp));
  struct sched_attr kn = {.size = sizeof kn, .sched_flags = SCHED_FLAG_KEEP_POLICY, .sched_nice = -5};  // (the policy, and its flag, kept)
  long n = e(syscall(SYS_sched_setattr, 0, &kn, 0));
  c = fork();
  if (!c) {
    printf("fork batch: set=%ld nice-set=%ld sched=%ld nice=%d\n", b, n, e(syscall(SYS_sched_getscheduler, 0)), getnice(0));
    _exit(0);
  }
  waitpid(c, NULL, 0);
  printf("parent after: sched=%#lx nice=%d\n", (unsigned long)e(syscall(SYS_sched_getscheduler, 0)), getnice(0));
  // util clamps: kept and read back; past 1024, or a min above the max, EINVAL
  struct sched_attr u = {.size = sizeof u, .sched_policy = SCHED_OTHER, .sched_flags = SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_UTIL_CLAMP_MAX | SCHED_FLAG_KEEP_PARAMS,
                         .sched_util_min = 100, .sched_util_max = 200};
  long u1 = e(syscall(SYS_sched_setattr, 0, &u, 0));
  memset(&u, 0, sizeof u);
  syscall(SYS_sched_getattr, 0, &u, sizeof u, 0);
  printf("uclamp set=%ld min=%u max=%u", u1, u.sched_util_min, u.sched_util_max);
  u = (struct sched_attr){.size = sizeof u, .sched_flags = SCHED_FLAG_UTIL_CLAMP_MAX | SCHED_FLAG_KEEP_ALL, .sched_util_max = 2000};
  long u2 = e(syscall(SYS_sched_setattr, 0, &u, 0));
  u = (struct sched_attr){.size = sizeof u, .sched_flags = SCHED_FLAG_UTIL_CLAMP | SCHED_FLAG_KEEP_ALL, .sched_util_min = 300, .sched_util_max = 200};
  long u3 = e(syscall(SYS_sched_setattr, 0, &u, 0));
  // clamps in a struct of the first version's 48 bytes, which has none: EINVAL, the clamps left
  u = (struct sched_attr){.size = 48, .sched_flags = SCHED_FLAG_UTIL_CLAMP_MIN | SCHED_FLAG_KEEP_ALL};
  long u4 = e(syscall(SYS_sched_setattr, 0, &u, 0));
  memset(&u, 0, sizeof u);
  syscall(SYS_sched_getattr, 0, &u, sizeof u, 0);
  printf(" big=%ld crossed=%ld short=%ld min=%u\n", u2, u3, u4, u.sched_util_min);
  printf("rr_interval null %ld %ld\n", e(syscall(SYS_sched_rr_get_interval, 0, NULL)), e(syscall(SYS_sched_rr_get_interval, NOPID, NULL)));
  return 0;
}
