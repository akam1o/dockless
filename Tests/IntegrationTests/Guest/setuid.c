// setuid: the identities a program starts with, and whether the loader was told to be careful
// (AT_SECURE), as a setuid copy of it shows them. "setuid nnp PROGRAM" sets no_new_privs first and
// runs PROGRAM, which then starts as its caller.
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "nnp")) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return 1;
    execl(argv[2], argv[2], (char *)NULL);
    return 2;
  }
  uid_t r, e, s;
  getresuid(&r, &e, &s);
  printf("r=%u e=%u s=%u aux=%lu,%lu secure=%lu\n", r, e, s, getauxval(AT_UID), getauxval(AT_EUID), getauxval(AT_SECURE));
  return 0;
}
