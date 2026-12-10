// an image's (empty) directory DIR and file FILE open, then each replaced by a rename (a directory, a file
// made in /tmp): the directory's descriptor is a deleted one's, nothing below it (renamed on, still), and
// /proc/self/fd says so; the file's reads what it had
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static void where(int fd) {
  char l[64], b[4096];
  snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(l, b, sizeof b - 1);
  b[n > 0 ? n : 0] = 0;
  printf("%s\n", b);
}
int main(int c, char **v) {
  if (c < 4) return 2;
  int d = open(v[1], O_RDONLY | O_DIRECTORY), f = open(v[2], O_RDONLY);
  if (d < 0 || f < 0) { perror("open"); return 1; }
  char was[16] = {0}, now[16] = {0};
  pread(f, was, sizeof was - 1, 0);
  mkdir("/tmp/repl", 0755);
  close(open("/tmp/repl/inside", O_CREAT | O_WRONLY, 0644));
  if (rename("/tmp/repl", v[1])) { perror("rename dir"); return 1; }
  printf("%s\n", faccessat(d, "inside", F_OK, 0) ? "nothing-below" : "found-newcomer");
  where(d);
  if (rename(v[1], v[3])) { perror("rename on"); return 1; }
  printf("%s\n", faccessat(d, "inside", F_OK, 0) ? "nothing-below" : "found-newcomer");
  int w = open("/tmp/newfile", O_CREAT | O_WRONLY | O_TRUNC, 0644);
  write(w, "replaced\n", 9);
  close(w);
  if (rename("/tmp/newfile", v[2])) { perror("rename file"); return 1; }
  pread(f, now, sizeof now - 1, 0);
  printf("%s\n", !strcmp(was, now) ? "file-kept" : "file-changed");
  where(f);
  // an image's (empty) directory RM open, removed, made anew with a file in it, the new one renamed (to
  // RMTO): the descriptor stays a deleted one's, never the new one's
  if (c > 5) {
    int r = open(v[4], O_RDONLY | O_DIRECTORY);
    if (r < 0 || rmdir(v[4]) || mkdir(v[4], 0755)) { perror("rmdir"); return 1; }
    char x[4096];
    snprintf(x, sizeof x, "%s/inside", v[4]);
    close(open(x, O_CREAT | O_WRONLY, 0644));
    if (rename(v[4], v[5])) { perror("rename new"); return 1; }
    printf("%s\n", faccessat(r, "inside", F_OK, 0) ? "removed-stays" : "followed-newcomer");
  }
  // an image's file COPIED open to read, written through another open (copied up), then removed: the
  // reader reads what was written, and has no link
  if (c > 6) {
    int rd = open(v[6], O_RDONLY), wr = open(v[6], O_WRONLY | O_TRUNC);
    if (rd < 0 || wr < 0 || write(wr, "written\n", 8) != 8) { perror("copied"); return 1; }
    close(wr);
    if (unlink(v[6])) { perror("unlink"); return 1; }
    char got[16] = {0};
    pread(rd, got, sizeof got - 1, 0);
    struct stat st;
    printf("%s %s\n", !strcmp(got, "written\n") ? "copy-read" : "image-read", !fstat(rd, &st) && st.st_nlink == 0 ? "no-link" : "linked");
  }
  return 0;
}
