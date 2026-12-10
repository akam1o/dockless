// stackperm: its own stack's permissions, as /proc/self/maps says them. Built three ways (Fixture.swift):
// PT_GNU_STACK without X (the default), with X (-z execstack), none (-z nognustack). "stackperm rie PROG"
// sets personality's READ_IMPLIES_EXEC and runs PROG, whose stack then follows Linux's rule: X when its
// PT_GNU_STACK asks, none when it says no X, the personality's when it has none.
#include <stdio.h>
#include <string.h>
#include <sys/personality.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "rie")) {
    personality(READ_IMPLIES_EXEC);
    execl(argv[2], argv[2], (char *)NULL);
    return 1;
  }
  char line[256], perms[8] = "none";
  FILE *f = fopen("/proc/self/maps", "r");
  while (f && fgets(line, sizeof line, f)) if (strstr(line, "[stack]")) sscanf(line, "%*s %4s", perms);
  if (f) fclose(f);
  printf("%s\n", perms);
  return 0;
}
