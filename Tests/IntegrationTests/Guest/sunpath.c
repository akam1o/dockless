// sunpath: a unix socket's path is the bytes addrlen gives, not a C string: bind and connect with an
// address whose path has no NUL within addrlen (offsetof(sun_path) + strlen, as many programs pass it)
// and other bytes after it in the structure, which must not become part of the path
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static socklen_t addr(struct sockaddr_un *u, const char *path) {
  memset(u, 'X', sizeof *u);  // (no NUL after the path)
  u->sun_family = AF_UNIX;
  memcpy(u->sun_path, path, strlen(path));
  return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path));
}

int main(int argc, char **argv) {
  const char *path = argc > 1 ? argv[1] : "/tmp/sunpath.sock";  // (a short host directory mounted: a socket path is short)
  if (strlen(path) > sizeof ((struct sockaddr_un *)0)->sun_path) { printf("path too long\n"); return 1; }
  unlink(path);
  struct sockaddr_un u;
  socklen_t ul = addr(&u, path);
  int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
  if (bind(s, (struct sockaddr *)&u, ul) || listen(s, 1)) { printf("bind %s\n", strerror(errno)); return 1; }
  struct stat st;
  printf("bound %s\n", !stat(path, &st) && S_ISSOCK(st.st_mode) ? "exact" : "elsewhere");
  ul = addr(&u, path);
  printf("connect %s\n", connect(c, (struct sockaddr *)&u, ul) ? strerror(errno) : "ok");
  unlink(path);
  return 0;
}
