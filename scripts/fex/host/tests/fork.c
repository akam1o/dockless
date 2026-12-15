#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int value = 7;
int main(void) {
  pid_t child = fork();
  if (child < 0) return 1;
  if (!child) {
    value = 42;
    execl("/a", "a", "child", (char *)0);
    _exit(2);
  }
  int status;
  if (waitpid(child, &status, 0) != child || status || value != 7) return 3;
  printf("wait=0 parent=%d\n", value);
}
