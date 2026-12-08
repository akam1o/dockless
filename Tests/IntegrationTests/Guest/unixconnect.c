// unixconnect PATH: connects to a unix socket, says ping and prints the reply, or why it could not
// connect (the shared sockets a container is given: docker.sock, an ssh-agent's).
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  struct sockaddr_un u = {.sun_family = AF_UNIX};
  strncpy(u.sun_path, argv[1], sizeof u.sun_path - 1);
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (connect(s, (struct sockaddr *)&u, sizeof u)) { printf("refused %s\n", strerror(errno)); return 1; }
  if (write(s, "ping", 4) != 4) { printf("write %s\n", strerror(errno)); return 1; }
  char b[64];
  ssize_t n = read(s, b, sizeof b - 1);
  if (n < 0) { printf("read %s\n", strerror(errno)); return 1; }
  b[n] = 0;
  printf("%s\n", b);
  return 0;
}
