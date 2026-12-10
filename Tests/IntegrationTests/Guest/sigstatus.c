// /proc/self/status's signal lines, as Linux shows them: SIGUSR1 ignored, SIGUSR2 and SIGQUIT caught,
// SIGTERM and SIGHUP blocked, SIGTERM and SIGHUP pending on the thread (raise), SIGHUP on the process (kill);
// /proc/thread-self/status in another thread, SIGINT blocked there too: that thread's; two threads reading
// theirs at once each read its own
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static void on(int s) { (void)s; }

// another thread, SIGINT blocked too: /proc/thread-self/status shows its own mask
static void *other(void *arg) {
  (void)arg;
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGINT);
  pthread_sigmask(SIG_BLOCK, &s, NULL);
  FILE *f = fopen("/proc/thread-self/status", "r");
  char line[256];
  int pid = 0, tgid = 0;
  while (f && fgets(line, sizeof line, f)) {
    if (!strncmp(line, "SigBlk:", 7)) printf("Thread%s", line);
    sscanf(line, "Pid:\t%d", &pid);
    sscanf(line, "Tgid:\t%d", &tgid);
  }
  printf("ThreadPid:\t%d,%d\n", pid == (int)syscall(SYS_gettid), tgid == getpid());
  if (f) fclose(f);
  return NULL;
}

// two threads reading /proc/thread-self/status at once, each 200 times: each its own Pid, every time
static int wrong;
static void *reader(void *arg) {
  (void)arg;
  int tid = (int)syscall(SYS_gettid);
  for (int n = 0; n < 200; n++) {
    FILE *f = fopen("/proc/thread-self/status", "r");
    char line[256];
    int pid = -1;
    while (f && fgets(line, sizeof line, f)) sscanf(line, "Pid:\t%d", &pid);
    if (f) fclose(f);
    if (pid != tid) __atomic_add_fetch(&wrong, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

int main(void) {
  signal(SIGUSR1, SIG_IGN);
  signal(SIGUSR2, on);
  signal(SIGQUIT, on);
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGTERM);
  sigaddset(&s, SIGHUP);
  sigprocmask(SIG_BLOCK, &s, NULL);
  raise(SIGTERM);
  kill(getpid(), SIGHUP);
  raise(SIGHUP);  // the same signal on the thread too: queued twice (SigQ counts both)
  FILE *f = fopen("/proc/self/status", "r");
  char line[256];
  while (f && fgets(line, sizeof line, f)) {
    if (!strncmp(line, "SigQ:", 5)) { char *slash = strchr(line, '/'); if (slash) strcpy(slash, "\n"); }  // the limit is the system's
    if (!strncmp(line, "Sig", 3) || !strncmp(line, "ShdPnd", 6)) fputs(line, stdout);
  }
  pthread_t t, r1, r2;
  pthread_create(&t, NULL, other, NULL);
  pthread_join(t, NULL);
  pthread_create(&r1, NULL, reader, NULL);
  pthread_create(&r2, NULL, reader, NULL);
  pthread_join(r1, NULL);
  pthread_join(r2, NULL);
  printf("ThreadRace:\t%d\n", wrong);
  return 0;
}
