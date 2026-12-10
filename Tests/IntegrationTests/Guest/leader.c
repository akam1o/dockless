// a process whose first thread ended (pthread_exit) while another runs on: what its status, its task list and
// capget of the first thread say, and an exec from the other thread (which takes the process's pid as its tid)
#define _GNU_SOURCE
#include <linux/capability.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <unistd.h>

static pid_t pid;
static void line(const char *file, const char *key) {
  FILE *f = fopen(file, "r");
  char b[256];
  while (f && fgets(b, sizeof b, f)) if (!strncmp(b, key, strlen(key))) { printf("%s", b); break; }
  if (f) fclose(f);
}
static void *other(void *x) {
  char **argv = x;
  usleep(200000);  // (the first thread gone by now)
  char p[64];
  snprintf(p, sizeof p, "/proc/%d/status", pid);
  line(p, "State:");
  line(p, "Threads:");
  int n = 0;
  snprintf(p, sizeof p, "/proc/%d/task", pid);
  DIR *d = opendir(p);
  struct dirent *e;
  while (d && (e = readdir(d))) if (e->d_name[0] != '.') n++;
  if (d) closedir(d);
  printf("tasks %d\n", n);
  snprintf(p, sizeof p, "/proc/%d/task/%d/status", pid, pid);
  line(p, "State:");
  struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, pid};
  struct __user_cap_data_struct c[2];
  long r = syscall(SYS_capget, &h, c);
  printf("capget-leader %ld some=%d\n", r, !r && c[0].effective != 0);  // (Docker's set is not all of them)
  fflush(stdout);
  execl(argv[0], argv[0], "after", (char *)NULL);
  return NULL;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (argc > 1) {
    printf("after exec tid==pid %d\n", (int)syscall(SYS_gettid) == getpid());
    line("/proc/self/status", "Threads:");
    return 0;
  }
  pid = getpid();
  pthread_t t;
  pthread_create(&t, NULL, other, argv);
  pthread_exit(NULL);
}
