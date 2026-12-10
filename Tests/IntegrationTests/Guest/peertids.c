// peertids: a thread of a process reached from another engine on the root (docker exec's), by its tid.
//   peertids hold F  a thread but the first writes "pid tid" to F and waits for SIGUSR1 (tgkill) and SIGUSR2
//                    (tkill) at it; says which it got, at it
//   peertids send F  tgkill and tkill at the thread F names, and a tgkill naming another process for it; its
//                    priority set and asked (dockless: ESRCH, another engine's thread not changed from here,
//                    rather than a set that does nothing; Linux: 0)
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sys/resource.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile int tid, got1, got2;
static void on(int sig) {
  if (syscall(SYS_gettid) != tid) return;  // (at another thread: not counted)
  if (sig == SIGUSR1) got1 = 1; else got2 = 1;
}
static const char *file;
static void *worker(void *a) {
  (void)a;
  tid = (int)syscall(SYS_gettid);
  char tmp[256];
  snprintf(tmp, sizeof tmp, "%s.tmp", file);
  FILE *f = fopen(tmp, "w");
  if (!f) return NULL;
  fprintf(f, "%d %d\n", getpid(), tid);
  fclose(f);
  rename(tmp, file);
  for (int i = 0; i < 300 && !(got1 && got2); i++) usleep(50000);
  return NULL;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc != 3) return 2;
  file = argv[2];
  if (argv[1][0] == 'h') {
    signal(SIGUSR1, on);
    signal(SIGUSR2, on);
    pthread_t th;
    if (pthread_create(&th, NULL, worker, NULL)) return 1;
    printf("ready\n");
    pthread_join(th, NULL);
    printf("thread usr1=%d usr2=%d first=%d\n", got1, got2, tid != getpid());
    return 0;
  }
  int pid = 0, t = 0;
  for (int i = 0; i < 200; i++) {
    FILE *f = fopen(file, "r");
    if (f && fscanf(f, "%d %d", &pid, &t) == 2) { fclose(f); break; }
    if (f) fclose(f);
    usleep(50000);
  }
  if (!t) { printf("no thread\n"); return 1; }
  // (its priority first, while the holder is surely there: the two signals end it, and a pid gone is ESRCH
  // whatever the call does)
  int sp = syscall(SYS_setpriority, PRIO_PROCESS, pid, 5) ? -errno : 0;
  int gp = syscall(SYS_getpriority, PRIO_PROCESS, pid) < 0 ? -errno : 0;
  int wrong = syscall(SYS_tgkill, getpid(), t, 0) ? -errno : 0;
  int r1 = syscall(SYS_tgkill, pid, t, SIGUSR1) ? -errno : 0;
  int r2 = syscall(SYS_tkill, t, SIGUSR2) ? -errno : 0;
  printf("tgkill=%d tkill=%d wrong=%d\n", r1, r2, wrong);
  printf("priority set=%d get=%d\n", sp, gp);
  return 0;
}
