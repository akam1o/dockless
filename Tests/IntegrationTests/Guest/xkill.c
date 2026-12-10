// a signal from another engine's process on the same root (docker exec's): what it carries. "wait FILE":
// its pid into FILE, then a SIGUSR1 waited for, its si_code and sender into FILE.out; "send FILE": that
// pid sent SIGUSR1, its own pid printed
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <dirent.h>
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
    chdir("/run/xk");  // (its cwd, for the other engine's /proc)
    sigset_t two;  // (a signal pending here, blocked: the other engine's SigQ counts it, the same user's)
    sigemptyset(&two); sigaddset(&two, SIGUSR2);
    sigprocmask(SIG_BLOCK, &two, NULL);
    raise(SIGUSR2);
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
  // its /proc entries only its engine knows, and its priority changed from here
  char p[128], t[256] = "";
  snprintf(p, sizeof p, "/proc/%d/cwd", pid);
  ssize_t tl = readlink(p, t, sizeof t - 1);
  if (tl > 0) t[tl] = 0;
  int env = 0, maps = 0, fds = 0, tasks = 0;
  char b[65536];
  snprintf(p, sizeof p, "/proc/%d/environ", pid);
  FILE *f = fopen(p, "r");
  size_t n = f ? fread(b, 1, sizeof b - 1, f) : 0;
  if (f) fclose(f);
  for (size_t i = 0; i + 5 < n; i++) if (!memcmp(b + i, "HOME=", 5)) env = 1;
  snprintf(p, sizeof p, "/proc/%d/maps", pid);
  f = fopen(p, "r");
  n = f ? fread(b, 1, sizeof b - 1, f) : 0;
  if (f) fclose(f);
  b[n] = 0;
  maps = strstr(b, "xkill") != NULL;
  snprintf(p, sizeof p, "/proc/%d/fd", pid);
  DIR *d = opendir(p);
  struct dirent *e;
  while (d && (e = readdir(d))) if (e->d_name[0] != '.') fds++;
  if (d) closedir(d);
  snprintf(p, sizeof p, "/proc/%d/task", pid);
  d = opendir(p);
  while (d && (e = readdir(d))) if (e->d_name[0] != '.') tasks++;
  if (d) closedir(d);
  int set = setpriority(PRIO_PROCESS, pid, 9);
  f = fopen("/proc/self/status", "r");
  int sigq = -1;
  while (f && fgets(b, sizeof b, f)) if (!strncmp(b, "SigQ:", 5)) sigq = atoi(b + 5);
  if (f) fclose(f);
  printf("sigq=%d\n", sigq);
  printf("cwd=%s environ=%d maps=%d fds=%d tasks=%d set=%d nice=%d\n", t, env, maps, fds >= 3, tasks, set, getpriority(PRIO_PROCESS, pid));
  if (kill(pid, SIGUSR1)) { perror("kill"); return 1; }
  printf("%d\n", getpid());
  return 0;
}
