// paths relative to the working directory, on an image's directories (no host directory behind them):
// chdir from one to another, statfs, and a program run by a relative path, as coreutils' mkdir -p and a
// ./program do; the program's /proc/self/exe absolute, its .. gone, as Linux's d_path has it
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/statfs.h>
#include <unistd.h>
int main(void) {
  struct statfs sf;
  char b[256];
  setvbuf(stdout, NULL, _IONBF, 0);
  if (chdir("/usr")) { printf("chdir /usr: %s\n", strerror(errno)); return 1; }
  if (chdir("lib")) { printf("chdir lib: %s\n", strerror(errno)); return 1; }
  printf("%s\n", getcwd(b, sizeof b));
  if (statfs("../bin", &sf)) { printf("statfs ../bin: %s\n", strerror(errno)); return 1; }
  if (chdir("/usr")) return 1;
  char *av[] = {"./../bin/busybox", "readlink", "/proc/self/exe", NULL};
  execv("./../bin/busybox", av);
  printf("exec ./busybox: %s\n", strerror(errno));
  return 1;
}
