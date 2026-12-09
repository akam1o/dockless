// The container's root and its bind mounts; resolving guest paths inside them like a chroot would
// (symlinks followed by hand, a cache of directories proven to be none), and the host calls' guard
// against a symlink appearing on a resolved path (NOFOLLOW_ANY).
#include "sys.h"
#include <dockless_testing.h>

static int under(const char *path, const char *dir);
static uint64_t dc_hash(const char *s);
static uint64_t dc_word(uint64_t h, uint32_t gen);
static int dc_has(uint64_t h);
static void dc_put(uint64_t h, uint32_t gen);
static int in_any_mount(const char *host);

char root[1024];
size_t rootlen;
char self_exe[1024];
uint64_t dkl_brk_start;
static struct { char guest[1024], host[1024], inroot[2048]; int ro; } mnts[MAXMNT];
static int nmnt;

int sys_mount(const char *host, const char *guest, int ro) {
  if (nmnt == MAXMNT || guest[0] != '/' || host[0] != '/') return -1;
  strlcpy(mnts[nmnt].host, host, sizeof mnts[nmnt].host);
  strlcpy(mnts[nmnt].guest, guest, sizeof mnts[nmnt].guest);
  while (strlen(mnts[nmnt].guest) > 1 && mnts[nmnt].guest[strlen(mnts[nmnt].guest) - 1] == '/') mnts[nmnt].guest[strlen(mnts[nmnt].guest) - 1] = 0;
  snprintf(mnts[nmnt].inroot, sizeof mnts[nmnt].inroot, "%s%s", root, mnts[nmnt].guest);
  mnts[nmnt].ro = ro;
  nmnt++;
  return 0;
}
int sys_mount_count(void) { return nmnt; }
const char *sys_mount_host(int i, int *ro) { if (ro) *ro = mnts[i].ro; return mnts[i].host; }
const char *sys_mount_guest(int i) { return mnts[i].guest; }

static int under(const char *path, const char *dir) {
  size_t n = strlen(dir);
  return !strncmp(path, dir, n) && (path[n] == 0 || path[n] == '/');
}
// a write to a path inside a read-only mount
int read_only(const char *host) {
  for (int i = 0; i < nmnt; i++) if (mnts[i].ro && under(host, mnts[i].host)) return 1;
  return 0;
}

// Directories resolution has found to be no symlink, so the readlink each path component costs is
// skipped for them next time. An entry is a 64-bit hash of the host path and the generation it was
// seen in; removing or renaming anything starts a new generation, since only that can turn a
// directory into a symlink. A stale or colliding entry cannot lead outside: every host call on a
// resolved path refuses a symlink anywhere in it (see NFA below), so the worst is an ELOOP.
// One word per slot, the hash mixed with the generation, read and written whole: no torn pair.
static uint64_t dcache[DC_SIZE];
static uint32_t dc_gen_local = 1, *dcg = &dc_gen_local;
static int dc_on;  // only for a root dockless owns (a container's, a build stage's): nothing else changes it
// The generation is shared by every engine on the same root (dockless exec runs another one): it lives in
// POSIX shared memory named after the root, so a removal in one is seen by all.
int dc_wanted;
void sys_path_cache(int on) { dc_wanted = on; }  // (set up once the root is known: sys_init)
void dc_setup(void) {
  uint64_t h = 1469598103934665603ull;
  for (const char *s = root; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
  char name[40];
  snprintf(name, sizeof name, "/dkl.%016llx", (unsigned long long)h);
  int fd = shm_open(name, O_RDWR | O_CREAT, 0600);
  if (fd < 0) return;  // (no cache, rather than one the others cannot invalidate)
  struct stat st;
  if (fstat(fd, &st) || (st.st_size < 4096 && ftruncate(fd, 4096))) { close(fd); return; }
  void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) return;
  dcg = p;
  __atomic_add_fetch(dcg, 1, __ATOMIC_ACQ_REL);  // a new engine starts from a generation nobody cached in
  dc_on = 1;
}
static uint64_t dc_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull; return h; }
static uint64_t dc_word(uint64_t h, uint32_t gen) { return (h ^ ((uint64_t)gen * 0x9E3779B97F4A7C15ull)) | 1; }
static int dc_has(uint64_t h) {
  return __atomic_load_n(&dcache[h & (DC_SIZE - 1)], __ATOMIC_ACQUIRE) == dc_word(h, __atomic_load_n(&dc_gen, __ATOMIC_ACQUIRE));
}
static void dc_put(uint64_t h, uint32_t gen) { __atomic_store_n(&dcache[h & (DC_SIZE - 1)], dc_word(h, gen), __ATOMIC_RELEASE); }
void sys_dc_invalidate(void) { __atomic_add_fetch(&dc_gen, 1, __ATOMIC_ACQ_REL); }
// tests only (dockless_testing.h): no mounts and no cache, as before the first sys_init (the shared
// generation a cache mapped stays mapped; dkl_test_dc_unlink removes its name)
void dkl_test_path_reset(void) {
  nmnt = 0;
  dc_on = dc_wanted = 0;
  dcg = &dc_gen_local;
  memset(dcache, 0, sizeof dcache);
}

// Resolve a guest path to a host path inside root, following symlinks like a chroot would.
static int in_any_mount(const char *host) { for (int k = 0; k < nmnt; k++) if (under(host, mnts[k].host)) return 1; return 0; }
int resolve_at(const char *base_host, const char *guest, char *out, int follow, int depth) {
  if (depth > 40) return -40;
  if (!guest[0]) return -2;  // ENOENT: an empty path names nothing (AT_EMPTY_PATH is the caller's to handle)
  char cur[4096];
  if (guest[0] == '/') { memcpy(cur, root, rootlen + 1); }
  else strlcpy(cur, base_host, sizeof cur);
  // special host passthroughs
  if (net_dir[0] && !strcmp(guest, "/etc/hosts")) { snprintf(out, 4096, "%s/%s", net_dir, net_hosts); return 0; }
  if (!strcmp(guest, "/etc/resolv.conf")) return resolv_path(out);  // as Docker provides it
  if (guest[0] == '/' && (!strncmp(guest, "/proc/", 6) || !strcmp(guest, "/proc"))) return proc_path(guest, out, follow);
  if (!strncmp(guest, "/sys/devices/system/cpu/", 24)) return sys_cpu_path(guest + 24, out);
  if (guest[0] == '/' && !strncmp(guest, "/dev/", 5)) {  // a fixed set of host devices; the rest of /dev is the image's
    static const char *pass[] = {"null", "zero", "full", "random", "urandom", NULL};
    const char *d = guest + 5;
    // the terminal (-t), by its own names. Without one, /dev/tty is still there (the Mac's, which
    // openat refuses with ENXIO, as for a process with no controlling terminal); the others, ENXIO
    if (!strcmp(d, "tty") || !strcmp(d, "pts/0") || !strcmp(d, "console")) {
      if (!dkl_tty_path() && d[0] == 't') { strlcpy(out, "/dev/tty", 4096); return 0; }
      if (!dkl_tty_path()) return -6;
      strlcpy(out, dkl_tty_path(), 4096);
      return 0;
    }
    for (int k = 0; pass[k]; k++) if (!strcmp(d, pass[k])) { snprintf(out, 4096, "/dev/%s", d); return 0; }
    if (!strcmp(d, "stdin") || !strcmp(d, "stdout") || !strcmp(d, "stderr")) { snprintf(out, 4096, "/dev/fd/%d", host_fd(d[3] == 'i' ? 0 : d[3] == 'o' ? 1 : 2)); return 0; }
    if (!strncmp(d, "fd/", 3) && d[3] && strspn(d + 3, "0123456789") == strlen(d + 3)) { snprintf(out, 4096, "/dev/fd/%d", host_fd(atoi(d + 3))); return 0; }
    if (!strcmp(d, "fd")) { strlcpy(out, "/dev/fd", 4096); return 0; }
  }
  char buf[4096];
  strlcpy(buf, guest, sizeof buf);
  char *save, *p = strtok_r(buf, "/", &save);
  int gone = 0;  // a component on the way is missing: nothing below it can be a symlink to follow
  uint64_t pend_h = 0;  // a component that answered as no symlink, until the next one proves it a directory
  uint32_t pend_gen = 0;
  while (p) {
    char *next = strtok_r(NULL, "/", &save);
    if (!strcmp(p, ".")) { p = next; continue; }
    if (!strcmp(p, "..")) {
      if (gone) return -2;  // ENOENT: a missing directory has no parent to go back to, as Linux sees it
      int k;
      for (k = 0; k < nmnt; k++) if (!strcmp(cur, mnts[k].host)) break;
      if (k < nmnt) {  // out of a mount: to the parent of its place in the container
        strlcpy(cur, mnts[k].inroot, sizeof cur);
        char *s = strrchr(cur, '/'); if (s && s - cur >= (long)rootlen) *s = 0; if (strlen(cur) < rootlen) cur[rootlen] = 0;
      } else if (!under(cur, root) && !({ int in = 0; for (int q = 0; q < nmnt; q++) in |= under(cur, mnts[q].host); in; })) {
        strcpy(cur, root);  // a base outside both (a synthetic /proc directory): its parent is not the host's
      } else {
        int in_mount = 0;
        for (k = 0; k < nmnt; k++) if (under(cur, mnts[k].host)) in_mount = 1;
        if (in_mount || strlen(cur) > rootlen) { char *s = strrchr(cur, '/'); if (s && (in_mount || s - cur >= (long)rootlen)) *s = 0; if (!in_mount && strlen(cur) < rootlen) cur[rootlen] = 0; }
      }
      if (cur[0] == 0) strcpy(cur, root);
      p = next;
      continue;
    }
    size_t l = strlen(cur);
    if (l + 1 + strlen(p) >= sizeof cur) return -36;
    if (cur[l - 1] != '/') cur[l++] = '/';
    strcpy(cur + l, p);
    for (int k = 0; k < nmnt; k++) if (!strcmp(cur, mnts[k].inroot)) { strlcpy(cur, mnts[k].host, sizeof cur); l = 0; break; }  // into a mount
    uint64_t dh = 0;
    if (gone && l) { p = next; continue; }  // (".." still walks back above, by name, as before)
    if (next && l && dc_on && !(nmnt && in_any_mount(cur))) {  // a directory on the way: known to be none? (not
      // under a bind mount: the Mac can change those behind this process's back)
      dh = dc_hash(cur);
      if (dc_has(dh)) { if (pend_h) { dc_put(pend_h, pend_gen); pend_h = 0; } p = next; continue; }
    }
    if ((next || follow) && l) {
      char link[4096];
      uint32_t gen = __atomic_load_n(&dc_gen, __ATOMIC_ACQUIRE);
      ssize_t n = readlink(cur, link, sizeof link - 1);
      // this component exists: the one before it is a directory, then, and is remembered (with the
      // generation read before its own lookup); this one waits for the same proof (readlink's EINVAL
      // is no proof by itself: a regular file answers it too)
      if ((n >= 0 || errno == EINVAL) && pend_h) { dc_put(pend_h, pend_gen); pend_h = 0; }
      if (n < 0 && errno == EINVAL && dh) { pend_h = dh; pend_gen = gen; }
      if (n < 0 && errno == ENOENT) gone = 1;
      if (n >= 0) {
        link[n] = 0;
        cur[l ? l - 1 : 0] = 0;  // parent
        if (l - 1 < rootlen) strcpy(cur, root);
        char rest[4096];
        strlcpy(rest, link, sizeof rest);
        // append the remaining components
        if (next) { strlcat(rest, "/", sizeof rest); strlcat(rest, next, sizeof rest);
          char *q; while ((q = strtok_r(NULL, "/", &save))) { strlcat(rest, "/", sizeof rest); strlcat(rest, q, sizeof rest); } }
        return resolve_at(cur, rest, out, follow, depth + 1);
      }
    }
    p = next;
  }
  strlcpy(out, cur, 4096);
  return 0;
}

// a guest path in a mount (canonical: no link, "." or ".." in it): its host path, the innermost mount's
int sys_mount_path(const char *g, char *out) {
  int b = -1;
  for (int k = 0; k < nmnt; k++) if (under(g, mnts[k].guest) && (b < 0 || strlen(mnts[k].guest) > strlen(mnts[b].guest))) b = k;
  if (b < 0) return -2;
  int n = snprintf(out, 4096, "%s%s", mnts[b].host, g + strlen(mnts[b].guest));
  return n < 0 || n >= 4096 ? -36 : 0;
}

__thread const char *dkl_cwd;  // in a VM: the host path of the current process's working directory

int sys_resolve(const char *guest, char *out, int follow) {
  if (sys_ov_on()) { int r = ov_host_path(-100, guest, follow, 0, out); if (r != 1) return r; }
  char cwd[4096];
  if (dkl_cwd) strlcpy(cwd, dkl_cwd, sizeof cwd);
  else if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, root);
  return resolve_at(cwd, guest, out, follow, 0);
}

int sys_resolve_w(const char *guest, char *out, int follow) {
  if (sys_ov_on()) { int r = ov_host_path(-100, guest, follow, 1, out); if (r != 1) return r; }
  return sys_resolve(guest, out, follow);
}

// For *at calls: AT_FDCWD or absolute → resolve; relative to a dirfd → resolve against that dir's path.
// With the layers (sys/overlay.c): what the image has there copied up first.
static int at_path_ov(int dirfd, const char *guest, char *out, int follow, int write) {
  int r = ov_host_path(dirfd, guest, follow, write, out);
  if (r != 1) return r;
  if (vfd_is(dirfd)) {  // (a relative path from an image's directory into a mount)
    char g[4096];
    snprintf(g, sizeof g, "%s/%s", vfd_canon(dirfd), guest);
    return sys_resolve(g, out, follow);
  }
  return 2;
}
int at_path(int dirfd, const char *guest, char *out, int follow) {
  if (sys_ov_on()) { int r = at_path_ov(dirfd, guest, out, follow, 0); if (r != 2) return r; }
  if (guest[0] == '/' || dirfd == -100) return sys_resolve(guest, out, follow);
  char base[4096];
  struct stat st;
  if (fstat(dirfd, &st) || fcntl(dirfd, F_GETPATH, base) < 0) return -9;
  if (!S_ISDIR(st.st_mode)) return -20;  // ENOTDIR, as Linux: a file's path is no base
  return resolve_at(base, guest, out, follow, 0);
}
// The resolved path is checked once and used later by the host call: a guest thread could swap a
// directory on it for a symlink in between. Every host call on a resolved path therefore refuses a
// symlink anywhere in it (resolution already followed the guest's own links, and the root, the
// mounts and dockless's directories are real paths); the few calls without such a flag go through
// their parent directory, opened the same way.
int parent_fd(const char *path, const char **base) {
  char dir[4096];
  const char *s = strrchr(path, '/');
  if (!s) { errno = ENOENT; return -1; }
  size_t n = s == path ? 1 : (size_t)(s - path);
  if (n >= sizeof dir) { errno = ENAMETOOLONG; return -1; }
  memcpy(dir, path, n); dir[n] = 0;
  *base = s + 1;
  return open(dir, O_SEARCH | O_NOFOLLOW_ANY | O_CLOEXEC);  // search only: making an entry needs no listing
}
// the root and the mount points have their parent outside the sandbox: they exist, and are no links
int top_exists(const char *p) { struct stat st; return !fstatat(AT_FDCWD, p, &st, NFA) && !S_ISLNK(st.st_mode); }
int mkdir_nfa(const char *p, mode_t m) { const char *b; int d = parent_fd(p, &b); if (d < 0) { if (top_exists(p)) errno = EEXIST; return -1; } int r = mkdirat(d, b, m), e = errno; close(d); errno = e; return r; }
int symlink_nfa(const char *t, const char *p) { const char *b; int d = parent_fd(p, &b); if (d < 0) { if (top_exists(p)) errno = EEXIST; return -1; } int r = symlinkat(t, d, b), e = errno; close(d); errno = e; return r; }
ssize_t readlink_nfa(const char *p, char *buf, size_t n) { const char *b; int d = parent_fd(p, &b); if (d < 0) { if (top_exists(p)) errno = EINVAL; return -1; } ssize_t r = readlinkat(d, b, buf, n); int e = errno; close(d); errno = e; return r; }
int truncate_nfa(const char *p, off_t len) {
  int fd = open(p, O_WRONLY | O_NONBLOCK | O_NOFOLLOW_ANY | O_CLOEXEC);  // (a FIFO must not block the open)
  if (fd < 0) return errno == ENXIO ? (errno = EINVAL, -1) : -1;
  struct stat st;
  int r = fstat(fd, &st) ? -1 : !S_ISREG(st.st_mode) ? (errno = EINVAL, -1) : ftruncate(fd, len), e = errno;
  close(fd); errno = e; return r;
}

// a change through a descriptor whose file sits in a read-only mount
int fd_read_only(int fd) {
  if (!nmnt) return 0;
  char h[4096];
  return fcntl(fd, F_GETPATH, h) >= 0 && read_only(h);
}
// the same, for a call that changes what it names: EROFS inside a read-only mount
int at_path_w(int dirfd, const char *guest, char *out, int follow) {
  int r = sys_ov_on() ? at_path_ov(dirfd, guest, out, follow, 1) : 2;
  if (r == 2) r = at_path(dirfd, guest, out, follow);
  return r ? r : read_only(out) ? -30 : 0;
}

// guest view of a host path (strip root)
void host_to_guest(const char *host, char *out, size_t n) {
  for (int i = 0; i < nmnt; i++)
    if (under(host, mnts[i].host)) { snprintf(out, n, "%s%s", mnts[i].guest, host + strlen(mnts[i].host)); return; }
  if (!strncmp(host, root, rootlen) && (host[rootlen] == '/' || host[rootlen] == 0)) strlcpy(out, host[rootlen] ? host + rootlen : "/", n);
  else strlcpy(out, host, n);
}

void sys_host_to_guest(const char *host, char *out, size_t n) {
  if (dkl_tty_path() && !strcmp(host, dkl_tty_path())) { strlcpy(out, "/dev/pts/0", n); return; }  // the terminal's name inside, as Docker's
  host_to_guest(host, out, n);
}
