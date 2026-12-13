// A container's root as two layers. The lower one is the image (sys/index.c), read only and
// never on the Mac as files; the upper one is root, the container's own directory, holding only what
// the container made or changed. A path is looked up in root first, then in the image:
//  - a whiteout in root (an empty regular file flagged UF_OPAQUE) hides the image's entry of that name;
//  - a directory in root flagged UF_OPAQUE hides the image's directory of that name and all below it.
// Whatever is changed is first copied up (made in root from the image's); calls that only read are
// answered from the image directly (stat, open, readlink, access, exec, getdents: sys/vfd.c).
// What root lacks, and which of its directories it has, is remembered (by path, with a generation
// every change to root moves, shared by every dockless on the same root): most lookups then cost no
// host call, below a directory the container wrote in too.
#include "sys.h"

#define WH_FLAG UF_OPAQUE

static int ov_on;
int sys_ov_on(void) { return ov_on; }

#define OVC_SIZE 32768
static uint64_t ovcache[OVC_SIZE];
static uint32_t ov_gen_local = 1, *ovg = &ov_gen_local;
static uint64_t ovh(const char *s, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 1099511628211ull; return h; }
// an entry: the path's hash and the generation, its low two bits what root has there
enum { OVC_NONE, OVC_ABSENT, OVC_DIR, OVC_OPAQUE };
static uint64_t ovc_word(uint64_t h, uint32_t g) { return (h ^ ((uint64_t)g * 0x9E3779B97F4A7C15ull)) & ~3ull; }
static int ovc_get(uint64_t h) {
  uint64_t w = __atomic_load_n(&ovcache[h & (OVC_SIZE - 1)], __ATOMIC_ACQUIRE);
  return (w & ~3ull) == ovc_word(h, __atomic_load_n(ovg, __ATOMIC_ACQUIRE)) ? (int)(w & 3) : OVC_NONE;
}
static void ovc_put(uint64_t h, uint32_t g, int what) { __atomic_store_n(&ovcache[h & (OVC_SIZE - 1)], ovc_word(h, g) | (uint64_t)what, __ATOMIC_RELEASE); }
// after anything in root changed (never before: a lookup between would remember the old state)
void ov_bump(void) { __atomic_add_fetch(ovg, 1, __ATOMIC_ACQ_REL); }
__thread int ov_pending;
void ov_settle(void) { if (ov_pending) { ov_pending = 0; ov_bump(); } }

static pthread_mutex_t cu_lock = PTHREAD_MUTEX_INITIALIZER;  // copies up one at a time

void ov_setup(void) {
  if (!sys_lower_path()) return;
  if (idx_setup()) { fprintf(stderr, "dockless: %s: not an image this dockless reads\n", sys_lower_path()); exit(125); }
  uint64_t h = ovh(root, rootlen);
  char name[40];
  snprintf(name, sizeof name, "/dklo.%016llx", (unsigned long long)h);
  int fd = shm_open(name, O_RDWR | O_CREAT, 0600);
  if (fd >= 0) {
    struct stat st;
    if (!fstat(fd, &st) && (st.st_size >= 4096 || !ftruncate(fd, 4096))) {
      void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (p != MAP_FAILED) ovg = p;
    }
    close(fd);
  }
  ov_bump();
  ov_on = 1;
}

static int ov_dev(const char *d) {  // the devices the engine gives itself (sys/path.c's resolve_at); the rest of /dev is the image's
  static const char *own[] = {"tty", "console", "null", "zero", "full", "random", "urandom", "stdin", "stdout", "stderr", "fd", NULL};
  for (int k = 0; own[k]; k++) if (!strcmp(d, own[k])) return 1;
  if (!strncmp(d, "pts/", 4) && d[4] && strspn(d + 4, "0123456789") == strlen(d + 4)) return 1;  // (the container's terminals)
  return !strncmp(d, "fd/", 3) && d[3] && strspn(d + 3, "0123456789") == strlen(d + 3);
}
static int ov_special(const char *g) {  // (as sys/path.c's resolve_at sees them)
  return !strcmp(g, "/proc") || !strncmp(g, "/proc/", 6) || (!strncmp(g, "/dev/", 5) && ov_dev(g + 5)) || !strncmp(g, "/sys/devices/system/cpu/", 24) ||
         (net_dir[0] && !strcmp(g, "/etc/hosts")) || !strcmp(g, "/etc/resolv.conf");
}
// "." components and repeated slashes out (a trailing slash kept: it asks for a directory)
static void ov_tidy(char *p) {
  char *w = p;
  for (const char *r = p; *r;) {
    if (r[0] == '/' && (r[1] == '/' || (r[1] == '.' && (r[2] == '/' || !r[2])))) { r += r[1] == '/' ? 1 : 2; if (!*r && w > p && w[-1] != '/') *w++ = '/'; continue; }
    *w++ = *r++;
  }
  if (w == p) *w++ = '/';
  *w = 0;
}
static int ov_mounted(const char *c, size_t n) {
  for (int k = 0; k < sys_mount_count(); k++) {
    const char *g = sys_mount_guest(k);
    size_t gl = strlen(g);
    if (gl <= n && !strncmp(c, g, gl) && (c[gl] == '/' || gl == n)) return 1;
  }
  return 0;
}
static void up_host(const char *c, size_t n, char *h) { memcpy(h, root, rootlen); if (n > 1) { memcpy(h + rootlen, c, n); h[rootlen + n] = 0; } else h[rootlen] = 0; }

// what root holds at canonical path c: 0 nothing, 1 an entry (st), 2 a whiteout
int up_get(const char *c, size_t n, struct stat *st) {
  char h[8192];
  if (n == 1) return fstatat(AT_FDCWD, root, st, 0) ? 0 : 1;
  uint64_t hh = ovh(c, n);
  if (ovc_get(hh) == OVC_ABSENT) return 0;
  uint32_t g = __atomic_load_n(ovg, __ATOMIC_ACQUIRE);
  up_host(c, n, h);
  if (fstatat(AT_FDCWD, h, st, NFA)) { if (errno == ENOENT || errno == ENOTDIR) ovc_put(hh, g, OVC_ABSENT); return 0; }
  if (S_ISDIR(st->st_mode)) ovc_put(hh, g, st->st_flags & WH_FLAG ? OVC_OPAQUE : OVC_DIR);
  if (S_ISREG(st->st_mode) && (st->st_flags & WH_FLAG) && st->st_size == 0) return 2;
  return 1;
}
// a directory on the way, as up_get has it (0, or 1 and its mode and flags in st), remembered when
// it is root's: only what a lookup goes on by, not the directory's own attributes
static int up_get_dir(const char *c, size_t n, struct stat *st) {
  int k = ovc_get(ovh(c, n));
  if (k == OVC_ABSENT) return 0;
  if (k == OVC_DIR || k == OVC_OPAQUE) { st->st_mode = S_IFDIR | 0755; st->st_flags = k == OVC_OPAQUE ? WH_FLAG : 0; return 1; }
  return up_get(c, n, st);
}
static int is_opaque(const struct stat *st) { return S_ISDIR(st->st_mode) && (st->st_flags & WH_FLAG); }
// a directory of root's emptied of its whiteouts, and of nothing else (a file made meanwhile stays,
// and the rmdir after fails as it should)
static void remove_whiteouts_noting(DIR *d, const char *h, char ***names, int *n) {  // (names: what went, to put back)
  struct dirent *de;
  while ((de = readdir(d))) {
    if (de->d_type != DT_REG) continue;
    char x[8192];
    struct stat st;
    snprintf(x, sizeof x, "%s/%s", h, de->d_name);
    if (lstat(x, &st) || !S_ISREG(st.st_mode) || !(st.st_flags & WH_FLAG) || st.st_size) continue;
    if (unlink(x) || !names) continue;
    char **m = realloc(*names, (size_t)(*n + 1) * sizeof *m);
    if (!m) continue;
    *names = m;
    m[(*n)++] = strdup(de->d_name);
  }
}
static void remove_whiteouts(DIR *d, const char *h) { remove_whiteouts_noting(d, h, NULL, NULL); }
// the whiteouts named put back in root's directory h (a rename that removed them failed)
static void put_whiteouts_back(const char *h, char **names, int n) {
  for (int i = 0; i < n; i++) {
    char x[8192];
    snprintf(x, sizeof x, "%s/%s", h, names[i]);
    int fd = open(x, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW_ANY | O_CLOEXEC, 0600);
    if (fd >= 0) { close(fd); lchflags(x, WH_FLAG); }
  }
}
uint32_t ov_gen(void) { return __atomic_load_n(ovg, __ATOMIC_ACQUIRE); }
// every whiteout in root's tree at h gone (a directory just moved: nothing of the image's below it)
static void whiteouts_below(const char *h) {
  DIR *d = opendir(h);
  if (!d) return;
  remove_whiteouts(d, h);
  rewinddir(d);
  struct dirent *de;
  while ((de = readdir(d))) {
    if (de->d_type != DT_DIR || !strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    char x[8192];
    snprintf(x, sizeof x, "%s/%s", h, de->d_name);
    whiteouts_below(x);
  }
  closedir(d);
}

// An absolute guest path through both layers. 0: o says where (also for a last component that is
// missing, its parent a directory); a negative Linux errno; 1: not the layers' (a special path, or one
// in a bind mount): the caller resolves o->canon as before (the path as far as the layers took it:
// an image's link to /proc/mounts is followed to there).
// a /proc link that is followed (a process's exe, cwd, root, fd/N): the path it names, in path
static void ov_proc_link(char *path, int follow) {
  if (strncmp(path, "/proc/", 6)) return;
  const char *p = strchr(path + 6, '/');
  if (!p) return;
  p++;
  size_t n = !strncmp(p, "exe", 3) || !strncmp(p, "cwd", 3) ? 3 : !strncmp(p, "root", 4) ? 4 : !strncmp(p, "fd/", 3) ? 3 + strspn(p + 3, "0123456789") : 0;
  if (!n || (p[n] && p[n] != '/') || (n == 3 && p[0] == 'f')) return;
  if (!p[n] && !follow) return;
  char lp[4096], host[4096], t[4096];
  size_t ll = (size_t)(p - path) + n;
  memcpy(lp, path, ll); lp[ll] = 0;
  if (proc_path(lp, host, 0)) return;
  ssize_t k = readlink(host, t, sizeof t - 1);
  if (k <= 0 || t[0] != '/') return;
  t[k] = 0;
  if (strlcat(t, path + ll, sizeof t) >= sizeof t) return;
  strcpy(path, t);
}

// /dev/fd/N (and /proc/self/fd/N) of an image's open file (no host fd behind it, so not the host's
// /dev/fd/N), as Linux's /dev/fd is a link to /proc/self/fd: followed, that very file, opened anew (an offset of its own),
// whatever has its path now (1: o says it; 2: its copy in root, at o->host); else /proc/self/fd/N in
// path (a directory: its path; not followed: the link)
static int ov_dev_fd(char *path, int follow, struct ovr *o) {
  size_t at = !strncmp(path, "/dev/fd/", 8) ? 8 : !strncmp(path, "/proc/self/fd/", 14) ? 14 : 0;
  if (!at) return 0;
  size_t k = strspn(path + at, "0123456789");
  if (!k || path[at + k]) return 0;
  int h = host_fd(atoi(path + at));
  if (h < 0 || !vfd_is(h)) return 0;
  int e = follow ? vfd_entry(h, o) : 0;
  if (e || at == 14) return e;
  char p[64];
  snprintf(p, sizeof p, "/proc/self/fd/%s", path + 8);
  strcpy(path, p);
  return 0;
}

// (ov_resolve) a path in a mount, looked up: not the layers', the caller acts on its host path h
static int ov_in_mount(struct ovr *o, const char *cur, const char *r, const char *h) {
  snprintf(o->canon, sizeof o->canon, "%s%s", cur, r);
  strlcpy(o->host, h, sizeof o->host);
  return 1;
}

int ov_resolve(const char *guest, int follow, struct ovr *o) {
  if (guest[0] != '/') return -2;
  // (a trailing slash follows the last link, unless it is the entry acted on or made)
  int entry = follow == OV_ENTRY, create = follow == OV_CREATE;
  if (follow < 0) follow = 0;
  o->host[0] = 0; o->held = 0;
  char path[4096];
  if (strlcpy(path, guest, sizeof path) >= sizeof path) return -36;
  int nmnt = sys_mount_count(), links = 0;
  char vok[4096];  // in a mount: the directories this lookup found no link already (after a link, walked
  size_t vl = 0;   // again from the root: not asked again)
restart:;
  ov_tidy(path);  // (/dev//fd/3 is /dev/fd/3)
  int df = ov_dev_fd(path, follow, o);  // (a link's target too)
  if (df) return df < 0 ? df : df == 1 ? 0 : 1;
  ov_proc_link(path, follow);
  if (ov_special(path)) { strlcpy(o->canon, path, sizeof o->canon); return 1; }
  ov_tidy(path);
  size_t gl = strlen(path);
  // the common case: a directory on the way that root lacks, every one before it a plain directory of
  // root's, so the rest of the path is the image's: one lookup (a symlink at the end, when followed,
  // then its target's). The last component counts only as remembered absent: one root has is walked
  if (gl > 1 && path[gl - 1] != '/' && !strstr(path, "/.") && (!nmnt || !ov_mounted(path, gl))) {
    struct stat st;
    const struct idx_ent *e;
    int image = 0;
    uint32_t g = ov_gen();  // (all of it seen in one generation, or walked)
    for (const char *s = strchr(path + 1, '/');; s = strchr(s + 1, '/')) {
      if (!s) { image = ovc_get(ovh(path, gl)) == OVC_ABSENT; break; }
      int us = up_get_dir(path, (size_t)(s - path), &st);
      if (us == 0) { image = 1; break; }
      if (us != 1 || !S_ISDIR(st.st_mode) || is_opaque(&st)) break;
    }
    if (image && ov_gen() != g) image = 0;
    if (image && (e = idx_find(path, gl))) {
      if (!(follow && S_ISLNK(idx_mode(e)))) {
        o->where = 2; o->e = e; o->lower_vis = 1;
        memcpy(o->canon, path, gl + 1); o->cl = gl;
        return 0;
      }
      if (++links > 40) return -40;
      size_t tl, pl = gl;
      const char *t = idx_link(e, &tl);
      while (pl && path[pl - 1] != '/') pl--;  // the link's directory, canonical: "../" in front of t goes up it
      if (pl > 1) pl--;
      if (t[0] == '/') pl = 0;
      while (tl >= 2 && t[0] == '.' && t[1] == '.' && (tl == 2 || t[2] == '/')) {
        while (pl && path[pl - 1] != '/') pl--;
        if (pl) pl--;
        t += tl == 2 ? 2 : 3; tl -= tl == 2 ? 2 : 3;
      }
      char np[4096];
      int k = snprintf(np, sizeof np, "%.*s/%.*s", (int)pl, path, (int)tl, t);
      if (k < 0 || (size_t)k >= sizeof np) return -36;
      strcpy(path, np);
      goto restart;
    }
  }
  int trail = path[0] && path[strlen(path) - 1] == '/';
  char cur[4096];
  size_t cl = 0;
  int up_alive = 1, low_alive = 1;
  uint64_t hs = IDX_HASH0;  // the hash state of cur
  char *r = path;
  for (;;) {
    while (*r == '/') r++;
    if (!*r) break;
    char *end = strchr(r, '/');
    size_t n = end ? (size_t)(end - r) : strlen(r);
    char *rest = r + n;
    while (*rest == '/') rest++;
    int last = !*rest;
    if (n == 1 && r[0] == '.') { r += n; continue; }
    if (n == 2 && r[0] == '.' && r[1] == '.') {  // the parent: walked again from the root
      while (cl && cur[cl - 1] != '/') cl--;
      if (cl) cl--;
      char np[4096];
      int k = snprintf(np, sizeof np, "%.*s/%s", (int)cl, cur, rest);
      if (k < 0 || (size_t)k >= sizeof np) return -36;
      if (trail && np[k - 1] != '/') strlcat(np, "/", sizeof np);
      strcpy(path, np);
      goto restart;
    }
    if (cl + 1 + n >= sizeof cur) return -36;
    cur[cl++] = '/';
    memcpy(cur + cl, r, n);
    hs = idx_hash_more(hs, cur + cl - 1, n + 1);
    cl += n;
    cur[cl] = 0;
    r += n;
    struct stat st;
    // in a mount: the Mac's own files, looked up as they are; ".." and links as in the layers (out of the
    // mount again by them). Not the layers' (1): the caller acts on o->host. Each entry on the way by
    // readlink, the cheapest look there is (one that is no link: a directory, as the next entry's lookup
    // proves, ENOTDIR else; looked at when ".." or a trailing slash comes after it); the last, when it is
    // not followed (no trailing slash: one follows a link, as Linux's lookup does), the call's own to find
    char mh[4096], ml[4096];
    ssize_t mk = -1;
    int inm = nmnt && ov_mounted(cur, cl);
    if (inm) {
      int e = sys_mount_path(cur, mh);
      if (e) return e;
      if (!last && vl >= cl && !memcmp(vok, cur, cl) && (vl == cl || vok[cl] == '/')) st.st_mode = S_IFDIR;
      else {
        if (last && !follow && (!trail || create)) return ov_in_mount(o, cur, r, mh);
        mk = readlink(mh, ml, sizeof ml - 1);
        if (mk < 0 && errno == ENOENT && last) return ov_in_mount(o, cur, r, mh);
        if (mk < 0 && errno != EINVAL) return -lerr(errno);
        st.st_mode = mk >= 0 ? S_IFLNK : S_IFDIR;
        size_t pl = cl;  // proven a directory: the one this entry was found in, or this one, by fstatat
        while (pl && cur[pl - 1] != '/') pl--;
        if (pl) pl--;
        int dotdot = rest[0] == '.' && rest[1] == '.' && (rest[2] == '/' || !rest[2]);
        if (mk < 0 && ((last && trail) || (!last && dotdot))) {
          if (fstatat(AT_FDCWD, mh, &st, AT_SYMLINK_NOFOLLOW)) return -lerr(errno);
          if (S_ISDIR(st.st_mode)) pl = cl;
        }
        if (pl) { memcpy(vok, cur, pl); vok[pl] = 0; vl = pl; }
      }
    }
    int us = inm ? 1 : !up_alive ? 0 : last ? up_get(cur, cl, &st) : up_get_dir(cur, cl, &st);
    const struct idx_ent *le = !inm && low_alive ? idx_find_h(cur, cl, hs) : NULL;
    int exists = us == 1 || (us == 0 && le);
    if (!exists) {
      if (!last) return -2;
      o->where = 0; o->e = le; o->lower_vis = le != NULL;
      memcpy(o->canon, cur, cl + 1); o->cl = cl;
      return 0;
    }
    uint32_t mode = us == 1 ? st.st_mode : idx_mode(le);
    if (S_ISLNK(mode) && (!last || follow || (trail && !entry && !create))) {
      if (++links > 40) return -40;
      char t[4096];
      size_t tl;
      if (us == 1) {
        char h[8192];
        ssize_t k;
        if (inm) memcpy(t, ml, (size_t)(k = mk));  // (read already)
        else { up_host(cur, cl, h); k = readlink(h, t, sizeof t - 1); }
        if (k < 0) return -lerr(errno);
        tl = (size_t)k;
      } else {
        const char *lt = idx_link(le, &tl);
        if (tl >= sizeof t) return -36;
        memcpy(t, lt, tl);
      }
      t[tl] = 0;
      while (cl && cur[cl - 1] != '/') cl--;
      if (cl) cl--;
      char np[4096];
      int k = t[0] == '/' ? snprintf(np, sizeof np, "%s/%s", t, rest) : snprintf(np, sizeof np, "%.*s/%s/%s", (int)cl, cur, t, rest);
      if (k < 0 || (size_t)k >= sizeof np) return -36;
      if (!*rest) np[k - 1] = 0;  // (no slash added after the last)
      if (trail && np[strlen(np) - 1] != '/') strlcat(np, "/", sizeof np);
      strcpy(path, np);
      goto restart;
    }
    if (!S_ISDIR(mode) && (!last || (trail && !create))) return -20;
    if (inm) {
      if (!last) continue;
      return ov_in_mount(o, cur, r, mh);
    }
    if (us == 1) {
      up_alive = S_ISDIR(st.st_mode);
      if (is_opaque(&st)) low_alive = 0;
      else low_alive = le && S_ISDIR(idx_mode(le));
    } else {
      up_alive = 0;
      low_alive = 1;
    }
    if (last) {
      o->where = us == 1 ? 1 : 2; o->e = le; o->lower_vis = le != NULL;
      if (us == 1) o->ust = st;
      memcpy(o->canon, cur, cl + 1); o->cl = cl;
      return 0;
    }
  }
  // the root itself
  o->where = 1; o->e = idx_find("/", 1); o->lower_vis = o->e != NULL;
  fstatat(AT_FDCWD, root, &o->ust, 0);
  strcpy(o->canon, "/"); o->cl = 1;
  return 0;
}

// /dev/fd/N/name: below the descriptor's directory (its buffer in a frame of its own); 2: not one
__attribute__((noinline)) static int ov_fd_dir(const char *guest, int follow, struct ovr *o) {
  char below[4096];
  int k = sys_fd_dir_path(guest, below, sizeof below);
  return k < 0 ? k : k ? ov_resolve(below, follow, o) : 2;
}

// a guest path as a call names it: relative to dirfd (AT_FDCWD: the working directory)
int ov_at(int dirfd, const char *guest, int follow, struct ovr *o) {
  if (!guest[0]) return -2;
  if (!strncmp(guest, "/dev/fd/", 8) || !strncmp(guest, "/proc/self/fd/", 14)) {
    int r = ov_fd_dir(guest, follow, o);
    if (r != 2) return r;
  }
  if (guest[0] == '/') return ov_resolve(guest, follow, o);
  char base[4096], g[4096];
  if (dirfd == -100 && dkl_gcwd && dkl_gcwd[0] == '/') strlcpy(base, dkl_gcwd, sizeof base);
  else if (dirfd == -100) {
    char cwd[4096];
    if (dkl_cwd) strlcpy(cwd, dkl_cwd, sizeof cwd);
    else if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, root);
    host_to_guest(cwd, base, sizeof base);
  } else if (vfd_is(dirfd)) {
    if (!vfd_is_dir(dirfd)) return -20;
    if (vfd_canon(dirfd, base)) return -2;  // (its entry replaced: nothing below it, as a deleted one)
  } else {
    char h[4096];
    struct stat st;
    if (fstat(dirfd, &st) || fcntl(dirfd, F_GETPATH, h) < 0) return -9;
    if (!S_ISDIR(st.st_mode)) return -20;
    sys_fd_place(dirfd, h, base, sizeof base);
  }
  if (base[0] != '/') { o->canon[0] = o->host[0] = 0; return 1; }  // (outside root and the mounts: dockless's own directories)
  int k = snprintf(g, sizeof g, "%s/%s", strcmp(base, "/") ? base : "", guest);
  if (k < 0 || (size_t)k >= sizeof g) return -36;
  return ov_resolve(g, follow, o);
}

// ---- copying up
static int copy_meta(const char *h, const struct idx_ent *e) {
  struct lstat l;
  idx_stat(e, &l);
  if (!S_ISLNK(l.mode)) {
    if ((l.uid || l.gid) && set_owner(h, -1, l.uid, l.gid)) return -1;
    if (set_mode(h, -1, l.mode & 07777)) return -1;
  }
  struct timespec ts[2] = {{l.atime, l.atime_ns}, {l.mtime, l.mtime_ns}};
  utimensat(AT_FDCWD, h, ts, AT_SYMLINK_NOFOLLOW);
  return 0;
}
static int copy_up_locked(const char *c, size_t n) {
  struct stat st;
  int us = up_get(c, n, &st);
  if (us == 1) return 0;
  if (us == 2) return -2;
  const struct idx_ent *e = idx_find(c, n);
  if (!e) return -2;
  if (n > 1) {
    size_t pl = n;
    while (pl && c[pl - 1] != '/') pl--;
    if (pl > 1) pl--;
    char pc[4096];
    memcpy(pc, c, pl); pc[pl] = 0;
    int r = copy_up_locked(pc, pl);
    if (r) return r;
  }
  char h[8192];
  up_host(c, n, h);
  uint32_t mode = idx_mode(e);
  int r = 0;
  if (S_ISDIR(mode)) r = mkdir(h, 0700) && errno != EEXIST ? -lerr(errno) : 0;
  else if (S_ISREG(mode)) {  // made whole aside (dockless's private directory: the same volume), then put in place
    char tmp[1100];
    const char *pd = sys_private_dir();
    snprintf(tmp, sizeof tmp, "%s/copyup.XXXXXX", pd ? pd : "/nonexistent");
    int fd = mkstemp(tmp);
    if (fd < 0) r = -lerr(errno);
    else {
      static __thread char buf[1 << 16];
      uint64_t off = 0;
      ssize_t k;
      while ((k = idx_pread(e, buf, sizeof buf, off)) > 0) {
        if (write(fd, buf, (size_t)k) != k) { r = -lerr(errno); break; }
        off += (uint64_t)k;
      }
      if (k < 0) r = -5;
      close(fd);
      if (!r) {
        copy_meta(tmp, e);
        char o[24];  // which of the image's files this is a copy of: an open of it reads this from now on
        snprintf(o, sizeof o, "%llx", (unsigned long long)e->st.ino);
        setxattr(tmp, ORIGIN_XATTR, o, strlen(o), 0, XATTR_NOFOLLOW_ANY);
        if (renamex_np(tmp, h, RENAME_EXCL)) r = errno == EEXIST ? 0 : -lerr(errno);  // (EEXIST: copied up meanwhile, by another)
      }
      unlink(tmp);  // (gone once renamed)
      ov_bump();
      return r;
    }
  } else if (S_ISLNK(mode)) {
    size_t tl;
    const char *t = idx_link(e, &tl);
    char tb[4096];
    memcpy(tb, t, tl < sizeof tb - 1 ? tl : sizeof tb - 1); tb[tl < sizeof tb - 1 ? tl : sizeof tb - 1] = 0;
    r = symlink(tb, h) ? -lerr(errno) : 0;
  } else if (S_ISFIFO(mode)) r = mkfifo(h, 0600) ? -lerr(errno) : 0;
  else r = -1;  // EPERM: a device or a socket cannot be made on the Mac
  if (!r) copy_meta(h, e);
  ov_bump();
  return r;
}
int ov_copy_up(const char *c, size_t n) {
  pthread_mutex_lock(&cu_lock);
  int r = copy_up_locked(c, n);
  pthread_mutex_unlock(&cu_lock);
  return r;
}
static int parent_up(const char *c, size_t n) {
  size_t pl = n;
  while (pl && c[pl - 1] != '/') pl--;
  if (pl > 1) pl--;
  if (pl <= 1) return 0;
  char pc[4096];
  memcpy(pc, c, pl); pc[pl] = 0;
  return ov_copy_up(pc, pl);
}
// a whole tree into root (renaming a directory of the image's moves it all; its whiteouts go once it
// has moved: nothing of the image's is below it then to hide)
static int copy_up_tree(const char *c, size_t n) {
  int r = ov_copy_up(c, n);
  if (r) return r;
  struct ov_dent *l; int k;
  struct stat st;
  if (up_get(c, n, &st) != 1 || !S_ISDIR(st.st_mode)) return 0;
  if ((r = ov_list(c, n, &l, &k))) return r;
  for (int i = 0; i < k && !r; i++) {
    char cc[4096];
    int m = snprintf(cc, sizeof cc, "%s/%s", n > 1 ? c : "", l[i].name);
    if (m < 0 || (size_t)m >= sizeof cc) { r = -36; break; }
    r = copy_up_tree(cc, (size_t)m);
  }
  free(l);
  ov_bump();
  return r;
}

int ov_whiteout(const char *c, size_t n) {
  int r = parent_up(c, n);
  if (r) return r;
  char h[8192];
  up_host(c, n, h);
  int fd = open(h, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW_ANY | O_CLOEXEC, 0600);
  if (fd < 0) return -lerr(errno);
  close(fd);
  r = lchflags(h, WH_FLAG) ? -lerr(errno) : 0;
  ov_bump();
  return r;
}
static void ov_unwhite(const char *c, size_t n) {
  struct stat st;
  if (up_get(c, n, &st) != 2) return;
  char h[8192];
  up_host(c, n, h);
  unlink(h);
  ov_bump();
}

// an image's file held (/dev/fd/N reopening it): whether its path still names it, or its copy in root,
// so a write there is to it, not to a file put in its place
static int ov_still(const struct ovr *h) {
  struct ovr c;
  if (ov_resolve(h->canon, 0, &c) || (c.where == 2 && c.e != h->e)) return 0;
  if (c.where == 2) return 1;
  if (c.where != 1) return 0;
  char p[8192], o[24] = "", want[24];
  up_host(c.canon, c.cl, p);
  ssize_t n = getxattr(p, ORIGIN_XATTR, o, sizeof o - 1, 0, XATTR_NOFOLLOW);
  snprintf(want, sizeof want, "%llx", (unsigned long long)h->e->st.ino);
  return n > 0 && (o[n] = 0, !strcmp(o, want));
}

// A path for the calls that act on the host: what the image has there copied up first. write: the
// call may make the entry (its parent made in root, a whiteout of its name removed). 1: not the
// layers' (the caller resolves it as before).
int ov_host_path(int dirfd, const char *guest, int follow, int write, char *out) {
  struct ovr o;
  int r = ov_at(dirfd, guest, follow, &o);
  if (r == 1 && o.host[0]) { strlcpy(out, o.host, 4096); return 0; }  // (in a mount, walked already)
  if (r == 1 && o.canon[0] == '/') return resolve_at(root, o.canon, out, follow, 0);
  if (r) return r;
  if (o.held == 3 || (o.held && !ov_still(&o))) return -2;  // (gone: no path to write it at)  // (an image's file reopened by its descriptor, gone from its path)
  if (o.where == 2 && (r = ov_copy_up(o.canon, o.cl))) return r;
  if (o.where == 0) {
    struct stat st;
    if (write) {
      if ((r = parent_up(o.canon, o.cl))) return r;
      ov_unwhite(o.canon, o.cl);
    } else if (up_get(o.canon, o.cl, &st) == 2) return -2;
  }
  if (write) ov_pending = 1;
  up_host(o.canon, o.cl, out);
  return 0;
}

// a directory just made at host path h: one the image has under that name stays hidden
void ov_made_dir(const char *h) {
  char g[4096];
  host_to_guest(h, g, sizeof g);
  if (g[0] == '/' && idx_find(g, strlen(g))) lchflags(h, WH_FLAG);
}

// a directory of both layers keeps the image's identity (its number, links and size: the guest saw
// those before root had it), root's mode, owner and times (copied up from the image's; / all the image's)
void ov_merged_stat(const char *c, size_t n, const struct stat *ust, struct lstat *l) {
  if (!S_ISDIR(ust->st_mode) || is_opaque(ust)) return;
  const struct idx_ent *e = idx_find(c, n);
  if (!e || !S_ISDIR(idx_mode(e)) || !ov_lower_visible(c, n)) return;
  struct lstat il;
  idx_stat(e, &il);
  if (n == 1) { uint64_t dev = l->dev; *l = il; l->dev = dev; return; }  // the root: root's directory is the container's, not a copy of the image's
  l->ino = il.ino; l->nlink = il.nlink; l->size = il.size; l->blocks = il.blocks;
}

// ---- listing a directory of both layers: root's entries, then the image's that root neither has
// nor hides
static int dent_cmp(const void *a, const void *b) { return strcmp(((const struct ov_dent *)a)->name, ((const struct ov_dent *)b)->name); }
int ov_list(const char *c, size_t n, struct ov_dent **out, int *count) {
  struct ov_dent *l = NULL;
  int k = 0, cap = 0;
  struct stat st;
  int us = up_get(c, n, &st), opaque = us == 1 && is_opaque(&st);
  char (*wh)[256] = NULL;
  int nwh = 0;
  if (us == 1 && S_ISDIR(st.st_mode)) {
    char h[8192];
    up_host(c, n, h);
    DIR *d = opendir(h);
    if (d) {
      struct dirent *de;
      while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (de->d_type == DT_REG) {
          char x[8192];
          struct stat xs;
          snprintf(x, sizeof x, "%s/%s", h, de->d_name);
          if (!lstat(x, &xs) && (xs.st_flags & WH_FLAG) && xs.st_size == 0) {
            wh = realloc(wh, (nwh + 1) * sizeof *wh);
            strlcpy(wh[nwh++], de->d_name, 256);
            continue;
          }
        }
        if (k == cap) { cap = cap ? cap * 2 : 64; l = realloc(l, cap * sizeof *l); }
        strlcpy(l[k].name, de->d_name, sizeof l[k].name);
        l[k].type = de->d_type; l[k].ino = de->d_ino;
        k++;
      }
      closedir(d);
    }
  }
  int nup = k;
  if (nup > 1) qsort(l, nup, sizeof *l, dent_cmp);
  const struct idx_ent *e = opaque ? NULL : idx_find(c, n);
  if (e && S_ISDIR(idx_mode(e)) && us != 2 && (us == 1 || ov_lower_visible(c, n))) {
    uint32_t m = idx_nchildren(e);
    for (uint32_t i = 0; i < m; i++) {
      const struct idx_ent *ch = idx_child(e, i);
      size_t nl;
      const char *nm = idx_name(ch, &nl);
      struct ov_dent key;
      if (nl >= sizeof key.name) continue;
      memcpy(key.name, nm, nl); key.name[nl] = 0;
      if (nup && bsearch(&key, l, nup, sizeof *l, dent_cmp)) continue;
      int gone = 0;
      for (int w = 0; w < nwh && !gone; w++) gone = !strcmp(wh[w], key.name);
      if (gone) continue;
      if (k == cap) { cap = cap ? cap * 2 : 64; l = realloc(l, cap * sizeof *l); }
      l[k] = key;
      struct lstat ls;
      idx_stat(ch, &ls);
      l[k].type = (uint8_t)((ls.mode >> 12) & 15); l[k].ino = ls.ino;
      k++;
    }
  }
  free(wh);
  *out = l; *count = k;
  return 0;
}
// whether the image's entry at c shows (no directory of root above it hides the image)
int ov_lower_visible(const char *c, size_t n) {
  if (!idx_find(c, n)) return 0;
  for (size_t i = 1; i < n; i++) {
    if (c[i] != '/') continue;
    struct stat st;
    int us = up_get(c, i, &st);
    if (us == 2 || (us == 1 && is_opaque(&st))) return 0;
    if (us == 0) return 1;  // (nothing of root below: nothing to hide it)
  }
  return 1;
}

static pthread_rwlock_t ov_names = PTHREAD_RWLOCK_INITIALIZER;
void ov_names_lock(int write) { if (write) pthread_rwlock_wrlock(&ov_names); else pthread_rwlock_rdlock(&ov_names); }
void ov_names_unlock(void) { pthread_rwlock_unlock(&ov_names); }

// ---- removing: rmdir and unlink of what the image has leave a whiteout
int ov_unlink(int dirfd, const char *guest, int dir) {
  struct ovr o;
  int r = ov_at(dirfd, guest, OV_ENTRY, &o);
  if (r) return r;
  if (o.where == 0) return -2;
  uint32_t mode = o.where == 1 ? o.ust.st_mode : idx_mode(o.e);
  if (dir && !S_ISDIR(mode)) return -20;
  if (!dir && S_ISDIR(mode)) return -21;
  if (o.cl == 1) return -16;  // EBUSY: the root
  if (dir) {
    struct ov_dent *l; int k;
    if ((r = ov_list(o.canon, o.cl, &l, &k))) return r;
    free(l);
    if (k) return -39;
  }
  char h[8192];
  up_host(o.canon, o.cl, h);
  ov_names_lock(1);  // (the removal and its open files' bookkeeping: no lookup's vfd between them)
  vfd_pin(o.canon);  // (an open file copied up meanwhile: reading that copy still)
  if (o.where == 1) {
    if (dir) {  // its whiteouts first: the directory is empty as the guest sees it
      DIR *d = opendir(h);
      if (d) { remove_whiteouts(d, h); closedir(d); }
    }
    if (unlinkat(AT_FDCWD, h, (dir ? AT_REMOVEDIR : 0) | NFA)) { r = -lerr(errno); ov_bump(); ov_names_unlock(); return r; }
  }
  if (o.lower_vis && ov_lower_visible(o.canon, o.cl)) r = ov_whiteout(o.canon, o.cl);
  if (!r) vfd_removed(o.canon);  // (the image's open files of it: at no path now)
  ov_bump();  // (before the lock goes: no lookup after it finds what was here)
  if (dir) sys_dc_invalidate();
  ov_names_unlock();
  return r;
}

// rename: what moves is copied up first (a directory, with all below it); the old name, if the image
// has it, leaves a whiteout; a directory put where the image has one hides the image's
int ov_rename(int fd1, const char *g1, int fd2, const char *g2, unsigned fl) {
  struct ovr a, b;
  int r = ov_at(fd1, g1, OV_ENTRY, &a), r2 = ov_at(fd2, g2, OV_ENTRY, &b);
  if (r < 0) return r;
  if (r2 < 0) return r2;
  if (r != r2) return -18;  // EXDEV: one in the layers, one in a mount (or a special place), as across Linux mounts
  if (r) return r;
  if (a.where == 0) return -2;
  if ((fl & 2) && b.where == 0) return -2;  // RENAME_EXCHANGE: both must be
  if ((fl & 1) && b.where != 0) return -17;
  if (a.cl == b.cl && !strcmp(a.canon, b.canon)) return 0;  // (the same entry: nothing to do)
  uint32_t am = a.where == 1 ? a.ust.st_mode : idx_mode(a.e);
  size_t l2 = strlen(g2);
  if (!(fl & 2) && l2 && g2[l2 - 1] == '/' && !S_ISDIR(am)) return -20;  // ENOTDIR: "x/" names a directory, what moves is none
  // (an exchange's "x/" asks only that x be one: its lookup, OV_ENTRY, says so)
  if (b.where) {
    uint32_t bm = b.where == 1 ? b.ust.st_mode : idx_mode(b.e);
    if (!(fl & 2)) {
      if (S_ISDIR(am) && !S_ISDIR(bm)) return -20;
      if (!S_ISDIR(am) && S_ISDIR(bm)) return -21;
      if (S_ISDIR(bm)) { struct ov_dent *l; int k; if ((r = ov_list(b.canon, b.cl, &l, &k))) return r; free(l); if (k) return -39; }
    }
  }
  int b_whiteout = 0, ngone = 0;
  char **gone = NULL;
  if ((r = copy_up_tree(a.canon, a.cl))) return r;
  if (fl & 2) { if ((r = copy_up_tree(b.canon, b.cl))) return r; }
  else {
    if ((r = parent_up(b.canon, b.cl))) return r;
    struct stat ws;
    b_whiteout = up_get(b.canon, b.cl, &ws) == 2;  // (put back if the rename fails)
    ov_unwhite(b.canon, b.cl);
    if (b.where == 2 && S_ISDIR(am)) { if ((r = ov_copy_up(b.canon, b.cl))) return r; }  // (an empty directory of the image's: replaced)
    if (b.where == 1 && S_ISDIR(b.ust.st_mode)) {  // root's directory there holds only whiteouts: they go (back, if the rename fails)
      char h[8192]; up_host(b.canon, b.cl, h);
      DIR *d = opendir(h);
      if (d) { remove_whiteouts_noting(d, h, &gone, &ngone); closedir(d); }
    }
  }
  char h1[8192], h2[8192];
  up_host(a.canon, a.cl, h1);
  up_host(b.canon, b.cl, h2);
  ov_names_lock(1);  // (the move and its open files' bookkeeping: no lookup's vfd between them)
  struct ovr now;  // (what is at the destination now, under the lock: another rename may have put it there)
  int replaced = !(fl & 2) && !ov_at(fd2, g2, OV_ENTRY, &now) && now.where != 0;
  if (replaced) vfd_pin(b.canon);
  if (renameatx_np(AT_FDCWD, h1, AT_FDCWD, h2, (fl ? ((fl & 1) ? RENAME_EXCL : RENAME_SWAP) : 0) | RENAME_NOFOLLOW_ANY)) {
    ov_names_unlock();
    r = -lerr(errno);
    if (b_whiteout) ov_whiteout(b.canon, b.cl);
    if (ngone) put_whiteouts_back(h2, gone, ngone);
    for (int i = 0; i < ngone; i++) free(gone[i]);
    free(gone);
    ov_bump();
    return r;
  }
  for (int i = 0; i < ngone; i++) free(gone[i]);
  free(gone);
  if (S_ISDIR(am)) whiteouts_below(h2);
  if ((fl & 2) && b.where && S_ISDIR(b.where == 1 ? b.ust.st_mode : idx_mode(b.e))) whiteouts_below(h1);
  if (S_ISDIR(am) && idx_find(b.canon, b.cl)) lchflags(h2, WH_FLAG);
  if ((fl & 2) && b.where && S_ISDIR(b.where == 1 ? b.ust.st_mode : idx_mode(b.e)) && idx_find(a.canon, a.cl)) lchflags(h1, WH_FLAG);
  if (!(fl & 2) && a.lower_vis && ov_lower_visible(a.canon, a.cl)) r = ov_whiteout(a.canon, a.cl);
  vfd_renamed(a.canon, b.canon, (fl & 2) != 0, replaced);  // (the image's open files below what moved: there now)
  ov_bump();  // (before the lock goes: no lookup after it finds what was there)
  sys_dc_invalidate();
  ov_names_unlock();
  return r;
}

// a bind mount's place: made in root, the image's directories on the way copied up
int ov_mount_point(const char *guest, int dir) {
  char g[4096];
  strlcpy(g, guest, sizeof g);
  for (char *s = g + 1;; s++) {
    if (*s != '/' && *s) continue;
    char c = *s;
    *s = 0;
    size_t n = strlen(g);
    if (idx_find(g, n)) { int r = ov_copy_up(g, n); if (r) return r; }
    else {
      char h[8192];
      up_host(g, n, h);
      struct stat st;
      if (lstat(h, &st)) {
        if (c || dir) mkdir(h, 0755);
        else { int fd = open(h, O_CREAT | O_WRONLY, 0644); if (fd >= 0) close(fd); }
      }
    }
    if (!c) break;
    *s = '/';
  }
  ov_bump();
  return 0;
}
