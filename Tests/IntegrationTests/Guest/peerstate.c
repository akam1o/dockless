// peerstate: a process's signals and capabilities seen from another (docker exec's engine, with dockless).
//   peerstate hold F  SIGUSR1 caught, SIGUSR2 ignored, SIGHUP blocked; a second thread without CAP_KILL
//                     (capset); a child ended and not waited for; writes "pid tid child" to F, waits for F.done
//   peerstate ask F   the holder's /proc/<pid>/status lines (SigBlk, SigIgn, SigCgt, CapEff: whether all
//                     the holder's are there) and capget of the process and of its second thread; the child's
//                     status (a zombie: its state, its lines still)
//   peerstate lead F  its first thread ends (pthread_exit) once the second is made, which blocks SIGUSR2 (its
//                     own mark; the first blocks none): the process goes on in that one
//   peerstate led F   once that process has one thread (its status's Threads: 1), its status: its lines, and
//                     whether its SigBlk is the second thread's. (dockless's: it answers by a thread still there,
//                     as for its own /proc. Linux keeps the ended first thread, Threads: 2 and its mask, which
//                     musl's pthread_exit left blocking every signal.)
#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void on(int s) { (void)s; }
static int caps(int tid, unsigned long long *eff) {
  struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, tid};
  struct __user_cap_data_struct d[2];
  memset(d, 0, sizeof d);
  if (syscall(SYS_capget, &h, d)) return -errno;
  *eff = d[0].effective | (unsigned long long)d[1].effective << 32;
  return 0;
}
static const char *file;
static int tid2, child, mark;
static void *worker(void *x) {
  (void)x;
  tid2 = (int)syscall(SYS_gettid);
  if (mark) {  // (this thread's mask alone)
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &m, NULL);
  }
  struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct d[2];
  syscall(SYS_capget, &h, d);
  d[0].effective &= ~(1u << CAP_KILL);  // (this thread's alone)
  syscall(SYS_capset, &h, d);
  char tmp[256], done[256];
  snprintf(tmp, sizeof tmp, "%s.tmp", file);
  snprintf(done, sizeof done, "%s.done", file);
  FILE *f = fopen(tmp, "w");
  if (!f) return NULL;
  fprintf(f, "%d %d %d\n", getpid(), tid2, child);
  fclose(f);
  rename(tmp, file);
  for (int i = 0; i < 300 && access(done, F_OK); i++) usleep(50000);
  return NULL;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc != 3) return 2;
  file = argv[2];
  if (!strcmp(argv[1], "lead")) {
    mark = 1;
    pthread_t th;
    pthread_create(&th, NULL, worker, NULL);
    pthread_exit(NULL);  // (the second thread goes on; the process ends with it)
  }
  if (!strcmp(argv[1], "led")) {
    int pid = 0, tid = 0, z = 0;
    for (int i = 0; i < 200 && !tid; i++) {
      FILE *f = fopen(file, "r");
      if (f && fscanf(f, "%d %d %d", &pid, &tid, &z) != 3) tid = 0;
      if (f) fclose(f);
      if (!tid) usleep(50000);
    }
    char path[64], l[256];
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    int threads = 0, lines = 0;
    unsigned long long blk = 0;
    for (int i = 0; i < 500; i++) {  // (until its first thread has ended: one thread left)
      FILE *f = fopen(path, "r");
      threads = lines = 0;
      blk = 0;
      while (f && fgets(l, sizeof l, f)) {
        sscanf(l, "Threads:\t%d", &threads);
        sscanf(l, "SigBlk:\t%llx", &blk);
        lines += !strncmp(l, "SigQ:", 5) + !strncmp(l, "SigBlk:", 7) + !strncmp(l, "CapEff:", 7);
      }
      if (f) fclose(f);
      if (threads == 1) break;
      usleep(10000);
    }
    printf("led threads=%d lines=%d blk-usr2=%d\n", threads, lines, (int)((blk >> (SIGUSR2 - 1)) & 1));
    char done[256];
    snprintf(done, sizeof done, "%s.done", file);
    FILE *d = fopen(done, "w");
    if (d) fclose(d);
    return 0;
  }
  if (argv[1][0] == 'h') {
    signal(SIGUSR1, on);
    signal(SIGUSR2, SIG_IGN);
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGHUP);
    sigprocmask(SIG_BLOCK, &m, NULL);
    child = fork();
    if (!child) _exit(0);
    for (int i = 0; i < 200; i++) {  // (ended: a zombie, not waited for)
      char sp[64], l[256], st = 0;
      snprintf(sp, sizeof sp, "/proc/%d/status", child);
      FILE *z = fopen(sp, "r");
      while (z && fgets(l, sizeof l, z)) sscanf(l, "State:\t%c", &st);
      if (z) fclose(z);
      if (st == 'Z') break;
      usleep(10000);
    }
    pthread_t th;
    pthread_create(&th, NULL, worker, NULL);
    pthread_join(th, NULL);
    waitpid(child, NULL, 0);
    printf("held\n");
    return 0;
  }
  int pid = 0, tid = 0, zpid = 0;
  for (int i = 0; i < 200 && !tid; i++) {
    FILE *f = fopen(file, "r");
    if (f && fscanf(f, "%d %d %d", &pid, &tid, &zpid) != 3) tid = 0;
    if (f) fclose(f);
    if (!tid) usleep(50000);
  }
  if (!tid) { printf("no holder\n"); return 1; }
  char path[64], l[256];
  snprintf(path, sizeof path, "/proc/%d/status", pid);
  FILE *f = fopen(path, "r");
  unsigned long long blk = 0, ign = 0, cgt = 0, ceff = 0;
  int lines = 0;
  while (f && fgets(l, sizeof l, f)) {
    lines += sscanf(l, "SigBlk:\t%llx", &blk) + sscanf(l, "SigIgn:\t%llx", &ign) + sscanf(l, "SigCgt:\t%llx", &cgt) + sscanf(l, "CapEff:\t%llx", &ceff);
  }
  if (f) fclose(f);
  unsigned long long pe = 0, te = 0;
  int pr = caps(pid, &pe), tr = caps(tid, &te);
  printf("status lines=%d blk-hup=%d ign-usr2=%d cgt-usr1=%d\n", lines, (int)((blk >> (SIGHUP - 1)) & 1), (int)((ign >> (SIGUSR2 - 1)) & 1),
         (int)((cgt >> (SIGUSR1 - 1)) & 1));
  printf("capget process=%d same-as-status=%d kill=%d thread=%d kill=%d\n", pr, pe == ceff, (int)((pe >> CAP_KILL) & 1), tr, (int)((te >> CAP_KILL) & 1));
  snprintf(path, sizeof path, "/proc/%d/status", zpid);
  f = fopen(path, "r");
  char zst = 0;
  int zlines = 0;
  while (f && fgets(l, sizeof l, f)) {
    sscanf(l, "State:\t%c", &zst);
    zlines += !strncmp(l, "SigQ:", 5) + !strncmp(l, "SigBlk:", 7) + !strncmp(l, "CapEff:", 7);
  }
  if (f) fclose(f);
  printf("zombie state=%c lines=%d\n", zst ? zst : '-', zlines);
  char done[256];
  snprintf(done, sizeof done, "%s.done", file);
  FILE *d = fopen(done, "w");
  if (d) fclose(d);
  return 0;
}
