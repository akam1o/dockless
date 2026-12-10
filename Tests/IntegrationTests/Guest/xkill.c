// a signal from another engine's process on the same root (docker exec's): what it carries. "wait FILE":
// its pid into FILE, then a SIGUSR1 waited for, its si_code and sender into FILE.out; "send FILE": that
// pid sent SIGUSR1, its own pid printed
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

static volatile int code = 99, from = -1;
static void on(int s, siginfo_t *i, void *u) { (void)s; (void)u; code = i->si_code; from = i->si_pid; }

int main(int argc, char **argv) {
  if (argc < 3) return 2;
  char out[256];
  snprintf(out, sizeof out, "%s.out", argv[2]);
  if (!strcmp(argv[1], "wait")) {
    struct sigaction a = {0};
    a.sa_sigaction = on; a.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &a, NULL);
    setpriority(PRIO_PROCESS, 0, 7);  // (its nice, for the other engine's getpriority)
    FILE *f = fopen(argv[2], "w");
    fprintf(f, "%d\n", getpid());
    fclose(f);
    for (int i = 0; i < 200 && from < 0; i++) usleep(50000);
    f = fopen(out, "w");
    fprintf(f, "%d %d\n", code, from);
    fclose(f);
    return 0;
  }
  int pid = 0;
  for (int i = 0; i < 200 && !pid; i++) {
    FILE *f = fopen(argv[2], "r");
    if (f) { if (fscanf(f, "%d", &pid) != 1) pid = 0; fclose(f); }
    if (!pid) usleep(50000);
  }
  errno = 0;
  int nice = getpriority(PRIO_PROCESS, pid);
  printf("nice=%d %s\n", nice, errno ? strerror(errno) : "");
  if (kill(pid, SIGUSR1)) { perror("kill"); return 1; }
  printf("%d\n", getpid());
  return 0;
}
