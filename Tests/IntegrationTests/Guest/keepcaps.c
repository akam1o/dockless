// keepcaps: PR_SET_KEEPCAPS and the securebits, as Linux keeps capabilities by them. Root's capabilities are
// Docker's 14 or dockless's all: what is printed is whether some are there, and whether they are the ones
// there were.
//   keepcaps        the cases
//   keepcaps exec   (run by them through execve, after setresuid with the flag set)
#define _GNU_SOURCE
#include <errno.h>
#include <linux/capability.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static long e(long r) { return r < 0 ? -errno : r; }
static void caps(unsigned long long *eff, unsigned long long *prm) {
  struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct d[2];
  memset(d, 0, sizeof d);
  syscall(SYS_capget, &h, d);
  *eff = d[0].effective | (unsigned long long)d[1].effective << 32;
  *prm = d[0].permitted | (unsigned long long)d[1].permitted << 32;
}
// a child's run of f, waited for
static void in_child(void (*f)(void)) {
  pid_t c = fork();
  if (!c) { f(); _exit(0); }
  waitpid(c, NULL, 0);
}

static unsigned long long root_prm;
static void away_without(void) {  // all three uids off 0, no flag: nothing permitted
  unsigned long long eff, prm;
  long r = e(setresuid(1000, 1000, 1000));
  caps(&eff, &prm);
  printf("without: setresuid=%ld eff=%d prm=%d keep=%ld\n", r, eff != 0, prm != 0, e(prctl(PR_GET_KEEPCAPS)));
}
static void away_with(void) {  // the flag set first: permitted kept, effective gone; an exec ends both
  unsigned long long eff, prm;
  long s = e(prctl(PR_SET_KEEPCAPS, 1));
  long r = e(setresuid(1000, 1000, 1000));
  caps(&eff, &prm);
  printf("with: set=%ld setresuid=%ld eff=%d prm-kept=%d keep=%ld bits=%ld\n", s, r, eff != 0, prm == root_prm, e(prctl(PR_GET_KEEPCAPS)),
         e(prctl(PR_GET_SECUREBITS)));
  execl("/proc/self/exe", "keepcaps", "exec", (char *)NULL);
  printf("exec failed %d\n", errno);
}
static void fork_keeps(void) {  // the flag a fork's child's too
  prctl(PR_SET_KEEPCAPS, 1);
  pid_t c = fork();
  if (!c) { printf("fork child keep=%ld\n", e(prctl(PR_GET_KEEPCAPS))); _exit(0); }
  waitpid(c, NULL, 0);
}
static void locked(void) {  // SECBIT_KEEP_CAPS with its lock (CAP_SETPCAP's): the flag not changed after
  long s = e(prctl(PR_SET_SECUREBITS, (1 << 4) | (1 << 5)));
  printf("securebits set=%ld get=%ld keep=%ld unset=%ld bad=%ld\n", s, e(prctl(PR_GET_SECUREBITS)), e(prctl(PR_GET_KEEPCAPS)), e(prctl(PR_SET_KEEPCAPS, 0)),
         e(prctl(PR_SET_KEEPCAPS, 2)));
}
static void no_fixup(void) {  // SECBIT_NO_SETUID_FIXUP: the effective ones not taken by seteuid
  unsigned long long eff, prm;
  long s = e(prctl(PR_SET_SECUREBITS, 1 << 2));
  long r = e(setresuid(-1, 1000, -1));
  caps(&eff, &prm);
  printf("no-fixup set=%ld seteuid=%ld eff-kept=%d\n", s, r, eff == root_prm);
}
static void unprivileged(void) {  // the securebits taken only with CAP_SETPCAP
  setresuid(1000, 1000, 1000);
  printf("unprivileged securebits=%ld keepcaps=%ld\n", e(prctl(PR_SET_SECUREBITS, 1 << 4)), e(prctl(PR_SET_KEEPCAPS, 1)));
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  unsigned long long eff, prm;
  caps(&eff, &prm);
  if (argc > 1) {
    printf("after exec: eff=%d prm=%d keep=%ld\n", eff != 0, prm != 0, e(prctl(PR_GET_KEEPCAPS)));
    return 0;
  }
  root_prm = prm;
  printf("root: eff=%d keep=%ld bits=%ld\n", eff == prm && prm != 0, e(prctl(PR_GET_KEEPCAPS)), e(prctl(PR_GET_SECUREBITS)));
  in_child(away_without);
  in_child(away_with);
  in_child(fork_keeps);
  in_child(locked);
  in_child(no_fixup);
  in_child(unprivileged);
  return 0;
}
