// A child spinning on a linked branch must take a pending signal.
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  int ready[2], status;
  if (pipe(ready)) return 1;
  pid_t child = fork();
  if (child < 0) return 2;
  if (!child) {
    close(ready[0]);
    if (write(ready[1], "!", 1) != 1) _exit(3);
    for (;;) __asm__ volatile("" ::: "memory");
  }
  close(ready[1]);
  char ch;
  if (read(ready[0], &ch, 1) != 1) return 4;
  usleep(10000);
  if (kill(child, SIGKILL) || waitpid(child, &status, 0) != child) return 5;
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) return 6;
  puts("kick");
}
