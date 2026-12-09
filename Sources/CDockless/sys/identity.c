// Identities and ownership: the guest's uids and gids, and the owner and mode dockless records beside a
// file in extended attributes (and remembers by ctime), turned into Linux stat structures.
#include "sys.h"

static void ids_spec(char *out, size_t n);
static int dk_xattrs(const struct stat *st, const char *path, int fd);
static int dk_xattrs_list(const char *path, int fd);
static void host_ids_init(void);
static void guest_owner_m(const struct stat *st, const char *path, int fd, uint32_t *u, uint32_t *g, int have);
static int needs_record(mode_t m, int dir);
static mode_t host_mode(mode_t m, int dir);
static uint32_t guest_mode_m(const struct stat *st, const char *path, int fd, int have);

// guest identities (see below); in a VM each process has its own set (dkl_ids_cur)
struct dkl_ids ids_global;
__thread struct dkl_ids *dkl_ids_cur;
struct dkl_ids *sys_ids(void) { return &ids_global; }

void sys_set_ids(const char *spec) {
  sscanf(spec, "%u:%u:%u:%u:%u:%u", &ruid, &euid, &suid, &rgid, &egid, &sgid);
}
static void ids_spec(char *out, size_t n) { snprintf(out, n, "%u:%u:%u:%u:%u:%u", ruid, euid, suid, rgid, egid, sgid); }

// the owner a guest sees: the recorded one, else root for what the Mac user owns
// which of dockless's attributes a file carries (1: owner, 2: mode). Asking APFS for an attribute a file
// lacks costs ~8 us; listing its attributes ~1 us, and most files have none of ours.
// Which files carry dockless's attributes, remembered by identity: adding or removing an attribute moves the
// file's ctime, so an entry with the same ctime still holds. Listing the attributes is the costliest
// part of a stat inside the sandbox (~3 us); most files are stat'ed again and again.
static struct { uint64_t dev, ino; int64_t cs, cns; int have, used; } xcache[XC_SIZE];
static os_unfair_lock xc_lock = OS_UNFAIR_LOCK_INIT;
static int dk_xattrs(const struct stat *st, const char *path, int fd) {
  if (S_ISLNK(st->st_mode)) return 0;  // none on a symlink: dockless's calls refuse to set one there (NOFOLLOW_ANY)
  unsigned h = (unsigned)((st->st_ino * 0x9E3779B97F4A7C15ull ^ (uint64_t)st->st_dev) >> 50) & (XC_SIZE - 1);
  os_unfair_lock_lock(&xc_lock);
  int hit = xcache[h].used && xcache[h].ino == st->st_ino && xcache[h].dev == (uint64_t)st->st_dev &&
            xcache[h].cs == st->st_ctimespec.tv_sec && xcache[h].cns == st->st_ctimespec.tv_nsec;
  int have = xcache[h].have;
  os_unfair_lock_unlock(&xc_lock);
  if (hit) return have;
  have = dk_xattrs_list(path, fd);
  if (have == 3) return have;  // (a listing that failed is not remembered)
  if (path) {  // a path may name another file by now: remembered only if it is still the one stat'ed
    struct stat again;
    if (fstatat(AT_FDCWD, path, &again, AT_SYMLINK_NOFOLLOW_ANY) || again.st_ino != st->st_ino || again.st_dev != st->st_dev ||
        again.st_ctimespec.tv_sec != st->st_ctimespec.tv_sec || again.st_ctimespec.tv_nsec != st->st_ctimespec.tv_nsec) return have;
  }
  os_unfair_lock_lock(&xc_lock);
  xcache[h].dev = st->st_dev; xcache[h].ino = st->st_ino; xcache[h].cs = st->st_ctimespec.tv_sec; xcache[h].cns = st->st_ctimespec.tv_nsec;
  xcache[h].have = have; xcache[h].used = 1;
  os_unfair_lock_unlock(&xc_lock);
  return have;
}
static int dk_xattrs_list(const char *path, int fd) {
  char names[2048];
  ssize_t n = path ? listxattr(path, names, sizeof names, XATTR_NOFOLLOW_ANY) : flistxattr(fd, names, sizeof names, 0);
  if (n < 0) return 3;  // no listing (too long, or refused): ask for each, as before
  int m = 0;
  for (ssize_t k = 0; k < n; k += strlen(names + k) + 1) {
    if (!strcmp(names + k, "dev.tnayuki.dockless.owner")) m |= 1;
    else if (!strcmp(names + k, "dev.tnayuki.dockless.mode")) m |= 2;
  }
  return m;
}

static uid_t me_u;
static gid_t me_g;
static void host_ids_init(void) { me_u = getuid(); me_g = getgid(); }
static void guest_owner_m(const struct stat *st, const char *path, int fd, uint32_t *u, uint32_t *g, int have) {
  char v[64];
  ssize_t n = !(have & 1) ? -1 : path ? getxattr(path, OWNER_XATTR, v, sizeof v - 1, 0, XATTR_NOFOLLOW_ANY) : fgetxattr(fd, OWNER_XATTR, v, sizeof v - 1, 0, 0);
  if (n > 0) { v[n] = 0; if (sscanf(v, "%u:%u", u, g) == 2) return; }
  static pthread_once_t once = PTHREAD_ONCE_INIT;  // ours: asked once (a system call each time otherwise)
  pthread_once(&once, host_ids_init);
  *u = st->st_uid == me_u ? 0 : st->st_uid;
  *g = st->st_gid == me_g ? 0 : st->st_gid;
}
void guest_owner(const struct stat *st, const char *path, int fd, uint32_t *u, uint32_t *g) {
  guest_owner_m(st, path, fd, u, g, dk_xattrs(st, path, fd));
}
int set_owner(const char *path, int fd, int64_t u, int64_t g) {
  struct stat st;
  if (path ? lstat(path, &st) : fstat(fd, &st)) return -1;
  uint32_t cu, cg;
  guest_owner(&st, path, fd, &cu, &cg);
  if (u != -1 && (uint32_t)u != 0xffffffff) cu = (uint32_t)u;
  if (g != -1 && (uint32_t)g != 0xffffffff) cg = (uint32_t)g;
  char v[64];
  snprintf(v, sizeof v, "%u:%u", cu, cg);
  if (cu == 0 && cg == 0) return path ? (removexattr(path, OWNER_XATTR, XATTR_NOFOLLOW_ANY), 0) : (fremovexattr(fd, OWNER_XATTR, 0), 0);
  return path ? setxattr(path, OWNER_XATTR, v, strlen(v), 0, XATTR_NOFOLLOW_ANY) : fsetxattr(fd, OWNER_XATTR, v, strlen(v), 0, 0);
}
void owned_by_creator(const char *path, int fd) {
  if (euid || egid) set_owner(path, fd, euid, egid);
}

// Modes the Mac user could not work with (a 0444 file, a 0555 directory) are kept writable on the
// host and the guest's mode is recorded beside the owner; stat reports the recorded one.
static int needs_record(mode_t m, int dir) { return dir ? (m & 0700) != 0700 : (m & 0600) != 0600; }
static mode_t host_mode(mode_t m, int dir) { return m | (dir ? 0700 : 0600); }

static uint32_t guest_mode_m(const struct stat *st, const char *path, int fd, int have) {
  char v[16];
  ssize_t n = !(have & 2) ? -1 : path ? getxattr(path, MODE_XATTR, v, sizeof v - 1, 0, XATTR_NOFOLLOW_ANY) : fgetxattr(fd, MODE_XATTR, v, sizeof v - 1, 0, 0);
  if (n <= 0) return st->st_mode;
  v[n] = 0;
  return (st->st_mode & S_IFMT) | ((uint32_t)strtoul(v, NULL, 8) & 07777);
}
uint32_t guest_mode(const struct stat *st, const char *path, int fd) { return guest_mode_m(st, path, fd, dk_xattrs(st, path, fd)); }

// chmod as the guest asked, keeping the host side usable
int set_mode(const char *path, int fd, mode_t m) {
  struct stat st;
  if (path ? lstat(path, &st) : fstat(fd, &st)) return -1;
  int dir = S_ISDIR(st.st_mode);
  m &= 07777;
  if (needs_record(m, dir)) {
    char v[16];
    snprintf(v, sizeof v, "%o", m);
    if (path ? setxattr(path, MODE_XATTR, v, strlen(v), 0, XATTR_NOFOLLOW_ANY) : fsetxattr(fd, MODE_XATTR, v, strlen(v), 0, 0)) return -1;
    m = host_mode(m, dir);
  } else if (path) removexattr(path, MODE_XATTR, XATTR_NOFOLLOW_ANY);
  else fremovexattr(fd, MODE_XATTR, 0);
  return path ? fchmodat(AT_FDCWD, path, m, AT_SYMLINK_NOFOLLOW_ANY) : fchmod(fd, m);
}

void stat_d2l(const struct stat *s, struct lstat *l, const char *path, int fd) {
  memset(l, 0, sizeof *l);
  int have = dk_xattrs(s, path, fd);  // one listing for both
  l->dev = dev_d2l(s->st_dev); l->ino = s->st_ino; l->mode = guest_mode_m(s, path, fd, have); l->nlink = s->st_nlink;
  guest_owner_m(s, path, fd, &l->uid, &l->gid, have); l->rdev = rdev_d2l64(s->st_rdev); l->size = s->st_size;
  l->blksize = s->st_blksize; l->blocks = s->st_blocks;
  l->atime = s->st_atimespec.tv_sec; l->atime_ns = s->st_atimespec.tv_nsec;
  l->mtime = s->st_mtimespec.tv_sec; l->mtime_ns = s->st_mtimespec.tv_nsec;
  l->ctime = s->st_ctimespec.tv_sec; l->ctime_ns = s->st_ctimespec.tv_nsec;
}

// the container's host name (--hostname, as Docker gives each container its own; else the Mac's)
static char hostname[65];
void sys_set_hostname(const char *h) { strlcpy(hostname, h, sizeof hostname); }
void sys_hostname(char *out, size_t n) { if (hostname[0]) strlcpy(out, hostname, n); else if (gethostname(out, n)) strlcpy(out, "localhost", n); }
