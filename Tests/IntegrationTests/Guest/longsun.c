// unix sockets at paths up to Linux's 108 bytes, whatever the host path under them is: bind, listen,
// connect, a datagram sent to one, and the names getsockname, getpeername and accept give back
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static socklen_t at(struct sockaddr_un *u, const char *p) {
  memset(u, 0, sizeof *u);
  u->sun_family = AF_UNIX;
  strncpy(u->sun_path, p, sizeof u->sun_path);
  return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(p) + 1);
}

static void one(int len) {
  char dir[128] = "/tmp/", path[128];
  // a directory whose socket's path is len + 24 bytes (Linux takes up to 107 and the NUL)
  memset(dir + 5, 'd', len);
  dir[5 + len] = 0;
  mkdir(dir, 0755);
  snprintf(path, sizeof path, "%s/%s", dir, "sock-xxxxxxxxxxxxx");
  struct sockaddr_un u, g;
  socklen_t ul = at(&u, path), gl;
  int l = socket(AF_UNIX, SOCK_STREAM, 0);
  int b = bind(l, (void *)&u, ul);
  printf("bind %zu %s\n", strlen(path), b ? strerror(errno) : "ok");
  listen(l, 1);
  gl = sizeof g;
  getsockname(l, (void *)&g, &gl);
  printf("getsockname %s\n", !strcmp(g.sun_path, path) ? "same" : g.sun_path);
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  int r = connect(c, (void *)&u, ul);
  printf("connect %s\n", r ? strerror(errno) : "ok");
  gl = sizeof g;
  getpeername(c, (void *)&g, &gl);
  printf("getpeername %s\n", !strcmp(g.sun_path, path) ? "same" : g.sun_path);
  int a = accept(l, NULL, NULL);
  write(c, "hi", 2);
  char buf[4] = {0};
  read(a, buf, 2);
  printf("stream %s\n", buf);
  // a datagram socket bound there, sent to by its path
  char dpath[128];
  snprintf(dpath, sizeof dpath, "%s/%s", dir, "dgram-xxxxxxxxxxxx");
  int d = socket(AF_UNIX, SOCK_DGRAM, 0), s = socket(AF_UNIX, SOCK_DGRAM, 0);
  ul = at(&u, dpath);
  printf("dgram bind %s\n", bind(d, (void *)&u, ul) ? strerror(errno) : "ok");
  printf("sendto %zd\n", sendto(s, "yo", 2, 0, (void *)&u, ul));
  struct sockaddr_un from;
  socklen_t fl = sizeof from;
  memset(buf, 0, sizeof buf);
  recvfrom(d, buf, 2, MSG_DONTWAIT, (void *)&from, &fl);
  printf("recvfrom %s\n", buf);
  unlink(path); unlink(dpath);
  rmdir(dir);
  close(l); close(c); close(a); close(d); close(s);
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  one(10);
  one(80);
  return 0;
}
