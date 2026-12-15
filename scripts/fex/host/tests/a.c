#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  if (argc != 2 || !getenv("MESSAGE"))
    return 1;
  char *p = malloc(100000), *q = malloc(100000);
  if (!p || !q)
    return 2;
  memset(p, 'X', 99999);
  p[99999] = 0;
  size_t n = strlen(p);
  memcpy(q, p, n + 1);
  snprintf(q + 99000, 1000, "%s %s", getenv("MESSAGE"), argv[1]);
  if (memcmp(p, q, 99000) || n != 99999)
    return 3;
  printf("%s (%zu, %zu)\n", q + 99000, n, strlen(q));
  free(p);
  free(q);
  return 0;
}
