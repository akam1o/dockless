// who owns what a process makes, by each way of making it (run as 1000:1000): uid:gid and mode, one line
// each, compared with Docker's on arm64 Linux
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void show(const char *what, const char *p) {
  struct stat st;
  if (lstat(p, &st)) { printf("%-10s missing\n", what); return; }
  printf("%-10s %u:%u %o\n", what, st.st_uid, st.st_gid, st.st_mode & 07777);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  umask(022);
  const char *base = argc > 1 ? argv[1] : "/tmp/ow";  // (a directory made there, worked in)
  mkdir(base, 0777);
  chdir(base);
  close(open("file", O_CREAT | O_WRONLY, 0644)); show("open", "file");
  mkdir("dir", 0755); show("mkdir", "dir");
  symlink("file", "sym"); show("symlink", "sym");
  symlinkat("file", AT_FDCWD, "sym2"); show("symlinkat", "sym2");
  mkfifo("fifo", 0644); show("mkfifo", "fifo");
  mknod("fifo2", S_IFIFO | 02755, 0); show("mknod-sgid", "fifo2");
  mknod("fifo3", S_IFIFO | 04755, 0); show("mknod-suid", "fifo3");
  mknod("reg", S_IFREG | 0640, 0); show("mknod-reg", "reg");
  struct sockaddr_un u = {.sun_family = AF_UNIX};
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  snprintf(u.sun_path, sizeof u.sun_path, "%s/abs.sock", base);
  bind(s, (void *)&u, sizeof u); show("bind-abs", "abs.sock");
  int s2 = socket(AF_UNIX, SOCK_STREAM, 0);
  strcpy(u.sun_path, "rel.sock");
  bind(s2, (void *)&u, sizeof u); show("bind-rel", "rel.sock");
  close(open("tmpf", O_CREAT | O_WRONLY, 0600));
  rename("tmpf", "moved"); show("renamed", "moved");
  link("file", "hard"); show("link", "hard");
  int d = open(".", O_RDONLY | O_DIRECTORY);
  close(openat(d, "at", O_CREAT | O_WRONLY, 0640)); show("openat", "at");
  mkdirat(d, "dirat", 0700); show("mkdirat", "dirat");
  return 0;
}
