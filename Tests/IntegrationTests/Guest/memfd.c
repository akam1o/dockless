// a memfd closed, or left open as the process exits: either way its host file gone with the engine
#define _GNU_SOURCE
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv) {
  int fd = memfd_create("cleanup", 0);
  if (fd < 0 || argc != 2) return 1;
  if (!strcmp(argv[1], "close")) return close(fd) != 0;
  return strcmp(argv[1], "exit") != 0;  // (left open: the engine's to unlink)
}
