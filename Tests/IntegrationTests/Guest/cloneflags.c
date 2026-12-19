// clone's flags Linux refuses together: a thread without shared handlers, handlers without a shared address
// space (EINVAL each, nothing made), many times over (none may leave an address space behind)
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void) {
  int bad = 0;
  for (int i = 0; i < 70000; i++) {
    long a = syscall(SYS_clone, CLONE_THREAD | CLONE_VM, 0, 0, 0, 0);
    int ea = errno;
    long b = syscall(SYS_clone, CLONE_SIGHAND, 0, 0, 0, 0);
    int eb = errno;
    if (a != -1 || ea != EINVAL || b != -1 || eb != EINVAL) { bad = 1; break; }
  }
  printf("cloneflags %s\n", bad ? "accepted" : "einval");
  return 0;
}
