// setfattr: setting and removing extended attributes, as Linux's setxattr(2) and removexattr(2) answer, one line
// per call ("what: 0" or "what: ERRNO-NAME").
//   setfattr calls DIR IMAGEFILE   the cases, in DIR (made writable, root's), on the image's file IMAGEFILE
//                                  (copied up by the first), as root (all capabilities), without CAP_SYS_ADMIN
//                                  and CAP_SETFCAP, and as uid 1000
//   setfattr mount DIR [RODIR]     a bind mount's file DIR/f: no attribute read, listed, set or removed; RODIR
//                                  read only (EROFS)
//   setfattr set PATH NAME VALUE   one set (VALUE "-": removed)
//   setfattr caps PATH PRM EFF     PATH given file capabilities (security.capability, a v2): PRM permitted (hex), EFF
//                                  the effective bit
//   setfattr dump PATH...          each PATH's attributes, a line each: "PATH: name=value ..." (sorted, bytes outside
//                                  printable ASCII as \ooo)
//   setfattr nnp PROG [ARGS...]    PROG run with no_new_privs set
//   setfattr raw                   what this process may do with its capabilities: capget's sets, AT_SECURE, and
//                                  a raw ICMP socket (CAP_NET_RAW's)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/auxv.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static const char *en(int e) {
  switch (e) {
    case EPERM: return "EPERM"; case ENOENT: return "ENOENT"; case EBADF: return "EBADF"; case EACCES: return "EACCES";
    case EEXIST: return "EEXIST"; case EINVAL: return "EINVAL"; case ERANGE: return "ERANGE"; case E2BIG: return "E2BIG";
    case ENODATA: return "ENODATA"; case EOPNOTSUPP: return "EOPNOTSUPP"; case EROFS: return "EROFS"; case EFAULT: return "EFAULT";
    default: { static char b[16]; snprintf(b, sizeof b, "%d", e); return b; }
  }
}
static void say(const char *what, long r) {
  if (r < 0) printf("%s: %s\n", what, en(errno));
  else printf("%s: %ld\n", what, r);
}
// a value as getfattr prints one, or the error
static void show(const char *what, const char *path, const char *name) {
  char v[256];
  ssize_t n = lgetxattr(path, name, v, sizeof v);
  if (n < 0) { printf("%s: %s\n", what, en(errno)); return; }
  printf("%s: \"", what);
  for (ssize_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)v[i];
    if (c >= 0x20 && c < 0x7f) putchar(c); else printf("\\%03o", c);
  }
  printf("\"\n");
}
// the names listed, space-separated (sorted: a store's are, a Mac file's need not be)
static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void names(const char *what, const char *path) {
  char l[4096], *v[64];
  ssize_t n = llistxattr(path, l, sizeof l);
  if (n < 0) { printf("%s: %s\n", what, en(errno)); return; }
  int k = 0;
  for (char *p = l; p < l + n && k < 64; p += strlen(p) + 1) v[k++] = p;
  qsort(v, (size_t)k, sizeof *v, cmp);
  printf("%s:", what);
  for (int i = 0; i < k; i++) printf(" %s", v[i]);
  printf("\n");
}
static void dump(const char *path) {
  char l[4096], *v[64], val[256];
  ssize_t n = llistxattr(path, l, sizeof l);
  if (n < 0) { printf("%s: %s\n", path, en(errno)); return; }
  int k = 0;
  for (char *p = l; p < l + n && k < 64; p += strlen(p) + 1) v[k++] = p;
  qsort(v, (size_t)k, sizeof *v, cmp);
  printf("%s:", path);
  for (int i = 0; i < k; i++) {
    ssize_t vl = lgetxattr(path, v[i], val, sizeof val);
    printf(" %s=", v[i]);
    for (ssize_t j = 0; j < vl; j++) {
      unsigned char c = (unsigned char)val[j];
      if (c > 0x20 && c < 0x7f && c != '\\') putchar(c); else printf("\\%03o", c);
    }
  }
  printf("\n");
}
static void drop(int cap) {
  struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
  struct __user_cap_data_struct d[2];
  syscall(SYS_capget, &h, d);
  d[cap / 32].effective &= ~(1u << (cap % 32));
  d[cap / 32].permitted &= ~(1u << (cap % 32));
  if (syscall(SYS_capset, &h, d)) perror("capset");
}
static void make(const char *p, mode_t m) {
  int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, m);
  if (fd >= 0) close(fd);
  chmod(p, m);
}

static int calls(const char *dir, const char *img) {
  char f[512], g[512], l[512], q[512], d[512], s[512];
  snprintf(f, sizeof f, "%s/f", dir); snprintf(g, sizeof g, "%s/g", dir); snprintf(l, sizeof l, "%s/l", dir);
  snprintf(q, sizeof q, "%s/q", dir); snprintf(d, sizeof d, "%s/d", dir); snprintf(s, sizeof s, "%s/s", dir);
  make(f, 0644); make(g, 0644);
  symlink("f", l);
  mkfifo(q, 0644);
  mkdir(d, 0755);
  mkdir(s, 0777);
  chmod(s, 01777);
  // XATTR_CREATE and XATTR_REPLACE, flags, the name's and the value's limits
  say("set", setxattr(f, "user.a", "1", 1, 0));
  say("create-there", setxattr(f, "user.a", "1", 1, XATTR_CREATE));
  say("replace-none", setxattr(f, "user.b", "1", 1, XATTR_REPLACE));
  say("replace", setxattr(f, "user.a", "22", 2, XATTR_REPLACE));
  show("get", f, "user.a");
  say("flags", setxattr(f, "user.a", "1", 1, 4));
  say("empty-name", setxattr(f, "", "1", 1, 0));
  char longn[300];
  memset(longn, 'n', sizeof longn);
  memcpy(longn, "user.", 5);
  longn[256] = 0;
  say("name-256", setxattr(f, longn, "1", 1, 0));
  longn[255] = 0;
  say("name-255", setxattr(f, longn, "1", 1, 0));
  say("remove-255", removexattr(f, longn));
  static char big[65537];
  say("value-65537", setxattr(f, "user.big", big, sizeof big, 0));
  say("empty-value", setxattr(f, "user.e", "", 0, 0));
  show("get-empty", f, "user.e");
  say("bad-value", setxattr(f, "user.x", (void *)8, 4, 0));
  say("prefix-alone", setxattr(f, "user.", "1", 1, 0));
  say("no-namespace", setxattr(f, "other.a", "1", 1, 0));
  say("acl", setxattr(f, "system.posix_acl_access", "\2\0\0\0", 4, 0));
  say("system-other", setxattr(f, "system.other", "1", 1, 0));
  say("no-file", setxattr("/nonexistent", "user.a", "1", 1, 0));
  // a link (the l- form: its own; user.* none), a FIFO, a directory, trusted.*, security.*
  say("link-user", lsetxattr(l, "user.a", "1", 1, 0));
  say("link-trusted", lsetxattr(l, "trusted.l", "1", 1, 0));
  show("link-own", l, "trusted.l");
  say("followed", setxattr(l, "user.via", "1", 1, 0));
  show("target", f, "user.via");
  say("fifo-user", setxattr(q, "user.a", "1", 1, 0));
  say("fifo-trusted", setxattr(q, "trusted.a", "1", 1, 0));
  say("dir", setxattr(d, "user.a", "1", 1, 0));
  say("trusted", setxattr(f, "trusted.t", "1", 1, 0));
  say("security", setxattr(f, "security.other", "1", 1, 0));
  // security.capability: a v2, a v3 (root's: read back as the v2; another root's kept), anything else EINVAL
  unsigned char v2[20] = {1, 0, 0, 2, 0, 0x20, 0, 0}, v3[24] = {1, 0, 0, 3, 0, 0x20, 0, 0};
  say("caps-v2", setxattr(g, "security.capability", v2, sizeof v2, 0));
  say("caps-v3-size", getxattr(g, "security.capability", NULL, 0));
  say("caps-v3", setxattr(g, "security.capability", v3, sizeof v3, 0));
  show("caps-v3-root", g, "security.capability");
  v3[21] = 3;  // (root uid 768)
  say("caps-v3-other", setxattr(g, "security.capability", v3, sizeof v3, 0));
  say("caps-v3-other-size", getxattr(g, "security.capability", NULL, 0));
  // given to a file open for writing already: the next write through that descriptor takes them
  char w[512];
  snprintf(w, sizeof w, "%s/w", dir);
  make(w, 0755);
  int wfd = open(w, O_WRONLY | O_APPEND);
  setxattr(w, "security.capability", v2, sizeof v2, 0);
  say("caps-write-fd", write(wfd, "x", 1));
  close(wfd);
  say("caps-written", getxattr(w, "security.capability", NULL, 0));
  say("caps-v1", setxattr(g, "security.capability", v2, 12, 0));
  v2[3] = 3;
  say("caps-bad-rev", setxattr(g, "security.capability", v2, sizeof v2, 0));
  // NTFS metadata (ntfs-3g's forms): set by the owner, never removed
  say("ntfs-attrib", setxattr(g, "system.ntfs_attrib", "\x20\0\0\0", 4, 0));
  show("ntfs-get", g, "system.ntfs_attrib");
  say("ntfs-attrib-size", setxattr(g, "system.ntfs_attrib", "\x20\0\0", 3, 0));
  say("ntfs-crtime-size", setxattr(g, "system.ntfs_crtime", "\0\0\0\0", 4, 0));
  say("ntfs-remove", removexattr(g, "system.ntfs_attrib"));
  names("listed", g);
  // removal
  say("remove", removexattr(f, "user.a"));
  say("remove-again", removexattr(f, "user.a"));
  say("remove-acl", removexattr(f, "system.posix_acl_access"));
  say("remove-other", removexattr(f, "other.a"));
  say("lremove", lremovexattr(l, "trusted.l"));
  names("left", f);
  // descriptors: one open to read sets as well; O_PATH none
  int fd = open(f, O_RDONLY), pfd = open(f, O_PATH);
  say("fset", fsetxattr(fd, "user.fd", "1", 1, 0));
  say("fset-create", fsetxattr(fd, "user.fd", "1", 1, XATTR_CREATE));
  say("fremove", fremovexattr(fd, "user.fd"));
  say("fset-opath", fsetxattr(pfd, "user.fd", "1", 1, 0));
  say("fremove-opath", fremovexattr(pfd, "user.fd"));
  say("fset-badfd", fsetxattr(999, "user.fd", "1", 1, 0));
  close(fd); close(pfd);
  // a directory removed while open: its inode still, as Linux keeps it till the last close (a directory with
  // no link, its attributes read, set and removed)
  char rd[4096];
  snprintf(rd, sizeof rd, "%s/rd", dir);
  mkdir(rd, 0750);
  int dfd = open(rd, O_RDONLY | O_DIRECTORY);
  struct stat ds;
  say("rmdir-fset", fsetxattr(dfd, "user.d", "1", 1, 0));
  say("rmdir", rmdir(rd));
  fstat(dfd, &ds);
  printf("rmdir-fstat: %o %lu\n", (unsigned)ds.st_mode, (unsigned long)ds.st_nlink);
  say("rmdir-fget", fgetxattr(dfd, "user.d", NULL, 0));
  say("rmdir-fset-after", fsetxattr(dfd, "user.e", "22", 2, 0));
  say("rmdir-fremove", fremovexattr(dfd, "user.d"));
  char dl[256];
  ssize_t dn = flistxattr(dfd, dl, sizeof dl);
  printf("rmdir-flist: %s\n", dn > 0 ? dl : dn == 0 ? "" : en(errno));
  close(dfd);
  // the change's ctime, and IN_ATTRIB to a watch
  struct stat a, b;
  stat(f, &a);
  nanosleep(&(struct timespec){0, 20000000}, NULL);
  int in = inotify_init1(IN_NONBLOCK);
  inotify_add_watch(in, f, IN_ATTRIB);
  setxattr(f, "user.t", "1", 1, 0);
  stat(f, &b);
  char ev[256];
  struct pollfd pf = {in, POLLIN, 0};
  poll(&pf, 1, 2000);  // (told after the call returns)
  ssize_t en_ = read(in, ev, sizeof ev);
  printf("ctime-changed: %d\n", a.st_ctim.tv_sec != b.st_ctim.tv_sec || a.st_ctim.tv_nsec != b.st_ctim.tv_nsec);
  printf("in-attrib: %d\n", en_ > 0 && (((struct inotify_event *)ev)->mask & IN_ATTRIB) != 0);
  removexattr(f, "user.t");
  close(in);
  // the image's file: copied up, its contents kept; through a descriptor opened before, the copy's
  struct stat i1, i2;  // (a change that fails copies nothing up)
  stat(img, &i1);
  say("image-remove-none", removexattr(img, "user.none"));
  say("image-replace-none", setxattr(img, "user.none", "1", 1, XATTR_REPLACE));
  stat(img, &i2);
  printf("image-not-copied: %d\n", i1.st_ino == i2.st_ino && i1.st_ctim.tv_sec == i2.st_ctim.tv_sec && i1.st_ctim.tv_nsec == i2.st_ctim.tv_nsec);
  int ifd = open(img, O_RDONLY);
  char head[8] = {0};
  pread(ifd, head, 4, 0);
  say("image", setxattr(img, "user.new", "n", 1, 0));
  names("image-listed", img);
  char head2[8] = {0};
  pread(ifd, head2, 4, 0);
  printf("image-contents-kept: %d\n", !strcmp(head, head2));
  say("image-fd-get", fgetxattr(ifd, "user.new", NULL, 0));
  say("image-fd-set", fsetxattr(ifd, "user.fd", "1", 1, 0));
  names("image-listed-fd", img);
  close(ifd);
  // without CAP_SYS_ADMIN and CAP_SETFCAP
  drop(CAP_SYS_ADMIN);
  drop(CAP_SETFCAP);
  say("noadmin-trusted", setxattr(f, "trusted.n", "1", 1, 0));
  say("noadmin-trusted-remove", removexattr(f, "trusted.t"));
  say("noadmin-trusted-get", getxattr(f, "trusted.t", NULL, 0));
  say("noadmin-security", setxattr(f, "security.n", "1", 1, 0));
  v2[3] = 2;
  say("nosetfcap-caps", setxattr(f, "security.capability", v2, sizeof v2, 0));
  say("nosetfcap-caps-remove", removexattr(g, "security.capability"));
  names("noadmin-listed", f);
  say("noadmin-user", setxattr(f, "user.r", "1", 1, 0));
  // as uid 1000: user.* by write permission, a sticky directory's by its owner, NTFS metadata by the owner
  char own[512], ownd[512], hid[512];
  snprintf(own, sizeof own, "%s/own", dir); snprintf(ownd, sizeof ownd, "%s/ownd", s); snprintf(hid, sizeof hid, "%s/hid/f", dir);
  make(own, 0644); chown(own, 1000, 1000);
  *strrchr(hid, '/') = 0;
  mkdir(hid, 0700);
  strcat(hid, "/f");
  chmod(dir, 0777);
  if (setgid(1000) || setuid(1000)) { perror("setuid"); return 1; }
  mkdir(ownd, 0755);
  say("user-not-writable", setxattr(f, "user.u", "1", 1, 0));
  say("user-not-writable-remove", removexattr(f, "user.r"));
  say("user-own", setxattr(own, "user.u", "1", 1, 0));
  say("user-sticky-other", setxattr(s, "user.u", "1", 1, 0));
  say("user-sticky-below", setxattr(ownd, "user.u", "1", 1, 0));
  say("ntfs-other", setxattr(f, "system.ntfs_attrib", "\x20\0\0\0", 4, 0));
  say("ntfs-own", setxattr(own, "system.ntfs_attrib", "\x20\0\0\0", 4, 0));
  say("caps-unprivileged", setxattr(own, "security.capability", v2, sizeof v2, 0));
  say("flags-unsearchable", setxattr(hid, "user.u", "1", 1, 4));  // (the arguments first, as Linux copies them)
  say("unsearchable", setxattr(hid, "user.u", "1", 1, 0));
  return 0;
}

static int mount_(const char *dir, const char *ro) {
  char f[512], r[512], d[512];
  snprintf(f, sizeof f, "%s/f", dir); snprintf(d, sizeof d, "%s/d", dir);
  names("listed-first", f);
  say("set", setxattr(f, "user.m", "v", 1, 0));
  say("create-there", setxattr(f, "user.m", "v", 1, XATTR_CREATE));
  say("replace-none", setxattr(f, "user.none", "v", 1, XATTR_REPLACE));
  show("get", f, "user.m");
  say("get-mac", getxattr(f, "com.apple.test", NULL, 0));
  say("trusted", setxattr(f, "trusted.m", "v", 1, 0));
  say("security", setxattr(f, "security.capability", "\1\0\0\2\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20, 0));
  say("set-mac", setxattr(f, "com.apple.x", "v", 1, 0));
  mkdir(d, 0755);
  say("dir", setxattr(d, "user.d", "v", 1, 0));
  int fd = open(f, O_RDONLY);
  say("fset", fsetxattr(fd, "user.fd", "v", 1, 0));
  say("fremove", fremovexattr(fd, "user.fd"));
  close(fd);
  names("listed", f);
  char l[512];
  snprintf(l, sizeof l, "%s/l", dir);
  symlink("f", l);
  say("link-list", llistxattr(l, NULL, 0));
  say("remove", removexattr(f, "user.m"));
  say("remove-again", removexattr(f, "user.m"));
  if (ro) {
    snprintf(r, sizeof r, "%s/f", ro);
    say("ro-set", setxattr(r, "user.m", "v", 1, 0));
    say("ro-remove", removexattr(r, "user.m"));
    int rfd = open(r, O_RDONLY);
    say("ro-fset", fsetxattr(rfd, "user.m", "v", 1, 0));
    close(rfd);
  }
  return 0;
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (argc == 4 && !strcmp(argv[1], "calls")) return calls(argv[2], argv[3]);
  if ((argc == 3 || argc == 4) && !strcmp(argv[1], "mount")) return mount_(argv[2], argc == 4 ? argv[3] : NULL);
  if (argc == 5 && !strcmp(argv[1], "set")) {
    long r = strcmp(argv[4], "-") ? setxattr(argv[2], argv[3], argv[4], strlen(argv[4]), 0) : removexattr(argv[2], argv[3]);
    if (r) { fprintf(stderr, "%s: %s: %s\n", argv[2], argv[3], strerror(errno)); return 1; }
    return 0;
  }
  if (argc == 5 && !strcmp(argv[1], "caps")) {
    unsigned long long prm = strtoull(argv[3], NULL, 16);
    unsigned char v[20] = {atoi(argv[4]) ? 1 : 0, 0, 0, 2};
    for (int k = 0; k < 2; k++)
      for (int i = 0; i < 4; i++) v[4 + 8 * k + i] = (unsigned char)(prm >> (32 * k + 8 * i));
    if (setxattr(argv[2], "security.capability", v, sizeof v, 0)) { perror(argv[2]); return 1; }
    return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "dump")) {
    for (int i = 2; i < argc; i++) dump(argv[i]);
    return 0;
  }
  if (argc >= 3 && !strcmp(argv[1], "nnp")) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) { perror("prctl"); return 1; }
    execv(argv[2], argv + 2);
    perror(argv[2]);
    return 1;
  }
  if (argc == 2 && !strcmp(argv[1], "raw")) {
    struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct d[2];
    syscall(SYS_capget, &h, d);
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    printf("eff=%llx prm=%llx secure=%lu raw=%s\n", d[0].effective | (unsigned long long)d[1].effective << 32,
           d[0].permitted | (unsigned long long)d[1].permitted << 32, getauxval(AT_SECURE), fd >= 0 ? "0" : en(errno));
    return 0;
  }
  fprintf(stderr, "usage: setfattr calls DIR IMAGEFILE | mount DIR [RODIR] | set PATH NAME VALUE | caps PATH PRM EFF | dump PATH... | nnp PROG [ARGS...] | raw\n");
  return 2;
}
