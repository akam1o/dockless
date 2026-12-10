// /proc's files opened relative to an open /proc directory are made fresh, as a lookup by their whole path
// makes them: /proc/self/status after the signal mask changed (as status, ./status, and self/status from
// /proc), /proc/sys/kernel's hostname from that directory opened before any other look at /proc
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void sigblk(int dir, const char *name, char *out) {
  char b[4096] = {0};
  int f = openat(dir, name, O_RDONLY);
  read(f, b, sizeof b - 1);
  close(f);
  char *s = strstr(b, "SigBlk:\t");
  out[0] = 0;
  if (s) sscanf(s + 8, "%16s", out);
}

int main(void) {
  int k = open("/proc/sys/kernel", O_RDONLY | O_DIRECTORY);  // first, before any other look at /proc
  char h1[256] = {0}, h2[256] = {0};
  int f = openat(k, "hostname", O_RDONLY);
  read(f, h1, sizeof h1 - 1);
  f = open("/proc/sys/kernel/hostname", O_RDONLY);
  read(f, h2, sizeof h2 - 1);
  int self = open("/proc/self", O_RDONLY | O_DIRECTORY);
  char before[32], after[32];
  sigblk(self, "status", before);
  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR1);
  sigprocmask(SIG_BLOCK, &s, NULL);
  sigblk(self, "status", after);
  char dot[32], viaproc[32];  // the same by other spellings: ./status, and self/status from /proc
  sigaddset(&s, SIGUSR2);
  sigprocmask(SIG_BLOCK, &s, NULL);
  sigblk(self, "./status", dot);
  int proc = open("/proc", O_RDONLY | O_DIRECTORY);
  sigaddset(&s, SIGTERM);
  sigprocmask(SIG_BLOCK, &s, NULL);
  sigblk(proc, "self/status", viaproc);
  int st = openat(self, "status", O_RDONLY);  // Linux's errors still: not a directory, a part not there
  int e1 = openat(st, "../status", O_RDONLY) == -1 && errno == ENOTDIR;
  int e2 = openat(self, "missing/../status", O_RDONLY) == -1 && errno == ENOENT;
  int e3 = openat(self, "status/", O_RDONLY) == -1 && errno == ENOTDIR;
  int e4 = openat(self, "status/.", O_RDONLY) == -1 && errno == ENOTDIR;
  int fdd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);  // .. from a directory of procfs's: valid
  char up[32];
  sigblk(fdd, "../status", up);
  printf("status=%s,%s,%s,%s,%s hostname=%d errors=%d,%d,%d,%d\n", before, after, dot, viaproc, up, h1[0] && !strcmp(h1, h2), e1, e2, e3, e4);
  return 0;
}
