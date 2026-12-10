// uids are a thread's own, as Linux keeps them: a raw setuid (the system call alone) in one thread changes
// that thread's (its effective capabilities going with them), not the others'; libc's setuid makes every
// thread's call, so all of them change. One line each, compared with Docker's on arm64 Linux
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static long euid(void) { return syscall(SYS_geteuid); }
static void status_uid(const char *file, char *out) {
  FILE *f = fopen(file, "r");
  char b[256];
  out[0] = 0;
  while (f && fgets(b, sizeof b, f)) if (!strncmp(b, "Uid:", 4)) { b[strcspn(b, "\n")] = 0; strcpy(out, b + 5); }
  if (f) fclose(f);
}
static volatile int step;
static volatile long other_euid, mine_tid;
static void *changer(void *x) {
  (void)x;
  mine_tid = syscall(SYS_gettid);
  long r = syscall(SYS_setuid, 1000);  // this thread's alone
  printf("raw setuid=%ld thread-euid=%ld\n", r, euid());
  step = 1;
  while (step != 2) usleep(1000);
  char p[64], u[128];
  snprintf(p, sizeof p, "/proc/self/task/%ld/status", mine_tid);
  status_uid(p, u);
  printf("changer status Uid %s\n", u);
  return NULL;
}

static volatile long sleeper_tid;
static volatile int done;
static void *sleeper(void *x) {
  (void)x;
  sleeper_tid = syscall(SYS_gettid);
  while (!done) usleep(1000);
  return NULL;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  pthread_t t;
  pthread_create(&t, NULL, changer, NULL);
  while (!step) usleep(1000);
  char u[128];
  printf("first-thread euid=%ld\n", euid());
  status_uid("/proc/self/status", u);
  printf("process status Uid %s\n", u);
  step = 2;
  pthread_join(t, NULL);
  // libc's: every thread's call (another thread alive meanwhile: its own changes too)
  pthread_create(&t, NULL, sleeper, NULL);
  while (!sleeper_tid) usleep(1000);
  int r = setuid(1000);
  char p[64];
  snprintf(p, sizeof p, "/proc/self/task/%ld/status", sleeper_tid);
  status_uid(p, u);
  printf("libc setuid=%d first-thread euid=%ld other Uid %s\n", r, euid(), u);
  done = 1;
  pthread_join(t, NULL);
  return 0;
}
