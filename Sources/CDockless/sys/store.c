// A tree whose names Linux keeps, on a Mac whose names APFS keeps its own way: names, inodes and attributes
// in SQLite (names.db), a file's contents a host object of its own (data/xx/<id>). docs/storage.md is the
// specification (tables, write order, crashes, xattrs); the tables below are its authority, and a change to
// them changes NS_FORMAT and that page together.
#include "sys.h"
#include <dockless_store.h>
#include <sqlite3.h>

#define NS_FORMAT "1"

struct nstore {
  sqlite3 *db;
  pthread_mutex_t mu;
  char dir[1024];
  sqlite3_stmt *st[32];
  nstore *tree[NS_TREES];  // the stores mounted in this one's tree (ns_attach), by number; [0] unused
  char prefix[1024];       // a mounted store's: its place in the tree it is mounted in
  int ro;                  // a mounted store's: read-only there
  void (*notify)(const struct ns_event *e);  // ns_set_notify's
};
enum {
  Q_LOOK, Q_INO_GET, Q_INO_INS, Q_ENT_INS, Q_ENT_DEL, Q_ENT_MV, Q_NL_ADD, Q_INO_DEL, Q_X_DEL_ALL, Q_LIST, Q_ANY_CHILD,
  Q_TIMES_DIR, Q_SET_MODE, Q_SET_OWNER, Q_SET_TIMES, Q_SET_CTIME, Q_SET_FLAGS, Q_SET_PARENT, Q_X_GET, Q_X_SET, Q_X_DEL, Q_X_LIST,
  Q_BEGIN, Q_COMMIT, Q_ROLLBACK, Q_N
};
static const char *QS[Q_N] = {
  [Q_LOOK] = "SELECT ino FROM dirent WHERE parent=?1 AND name=?2",
  [Q_INO_GET] = "SELECT mode, uid, gid, nlink, rdev, flags, parent, data, ctime, mtime, atime, length(target) FROM inode WHERE ino=?1",
  [Q_INO_INS] = "INSERT INTO inode(mode, uid, gid, nlink, rdev, flags, parent, data, ctime, mtime, atime, target) VALUES(?1,?2,?3,?4,?5,?10,?6,?7,?8,?8,?8,?9)",
  [Q_ENT_INS] = "INSERT OR REPLACE INTO dirent(parent, name, ino) VALUES(?1,?2,?3)",
  [Q_ENT_DEL] = "DELETE FROM dirent WHERE parent=?1 AND name=?2",
  [Q_ENT_MV] = "UPDATE dirent SET parent=?3, name=?4 WHERE parent=?1 AND name=?2",
  [Q_NL_ADD] = "UPDATE inode SET nlink=nlink+?2 WHERE ino=?1",
  [Q_INO_DEL] = "DELETE FROM inode WHERE ino=?1",
  [Q_X_DEL_ALL] = "DELETE FROM xattr WHERE ino=?1",
  [Q_LIST] = "SELECT d.name, d.ino, i.mode FROM dirent d LEFT JOIN inode i ON i.ino=d.ino WHERE d.parent=?1 ORDER BY d.name",
  [Q_ANY_CHILD] = "SELECT 1 FROM dirent WHERE parent=?1 AND ino!=0 LIMIT 1",
  [Q_TIMES_DIR] = "UPDATE inode SET mtime=?2, ctime=?2 WHERE ino=?1",
  [Q_SET_MODE] = "UPDATE inode SET mode=(mode & 61440) | (?2 & 4095), ctime=?3 WHERE ino=?1",
  [Q_SET_OWNER] = "UPDATE inode SET uid=?2, gid=?3, ctime=?4 WHERE ino=?1",
  [Q_SET_TIMES] = "UPDATE inode SET atime=?2, mtime=?3, ctime=?4 WHERE ino=?1",
  [Q_SET_CTIME] = "UPDATE inode SET ctime=?2 WHERE ino=?1",
  [Q_SET_FLAGS] = "UPDATE inode SET flags=?2 WHERE ino=?1",
  [Q_SET_PARENT] = "UPDATE inode SET parent=?2 WHERE ino=?1",
  [Q_X_GET] = "SELECT value FROM xattr WHERE ino=?1 AND name=?2",
  [Q_X_SET] = "INSERT OR REPLACE INTO xattr(ino, name, value) VALUES(?1,?2,?3)",
  [Q_X_DEL] = "DELETE FROM xattr WHERE ino=?1 AND name=?2",
  [Q_X_LIST] = "SELECT name FROM xattr WHERE ino=?1 ORDER BY name",
  [Q_BEGIN] = "BEGIN IMMEDIATE",
  [Q_COMMIT] = "COMMIT",
  [Q_ROLLBACK] = "ROLLBACK",
};
static const char *SCHEMA =
  "CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT) WITHOUT ROWID;"
  "CREATE TABLE IF NOT EXISTS inode(ino INTEGER PRIMARY KEY AUTOINCREMENT, mode INTEGER NOT NULL, uid INTEGER NOT NULL,"
  " gid INTEGER NOT NULL, nlink INTEGER NOT NULL, rdev INTEGER NOT NULL, flags INTEGER NOT NULL, parent INTEGER NOT NULL,"
  " data INTEGER NOT NULL, ctime INTEGER NOT NULL, mtime INTEGER NOT NULL, atime INTEGER NOT NULL, target BLOB);"
  "CREATE TABLE IF NOT EXISTS dirent(parent INTEGER NOT NULL, name BLOB NOT NULL, ino INTEGER NOT NULL,"
  " PRIMARY KEY(parent, name)) WITHOUT ROWID;"
  "CREATE INDEX IF NOT EXISTS dirent_ino ON dirent(ino);"
  "CREATE TABLE IF NOT EXISTS xattr(ino INTEGER NOT NULL, name BLOB NOT NULL, value BLOB NOT NULL,"
  " PRIMARY KEY(ino, name)) WITHOUT ROWID;";

static int64_t ns_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }
static sqlite3_stmt *Q(nstore *s, int q) { sqlite3_reset(s->st[q]); sqlite3_clear_bindings(s->st[q]); return s->st[q]; }
static int run(sqlite3_stmt *x) { int r = sqlite3_step(x); sqlite3_reset(x); return r == SQLITE_DONE || r == SQLITE_ROW ? 0 : -5; }
static void bname(sqlite3_stmt *x, int i, const char *name, size_t n) { sqlite3_bind_blob(x, i, n ? name : "", (int)n, SQLITE_TRANSIENT); }
static int begin(nstore *s) {
  for (;;) {
    int r = sqlite3_step(Q(s, Q_BEGIN));
    sqlite3_reset(s->st[Q_BEGIN]);
    if (r == SQLITE_DONE) return 0;
    if (r != SQLITE_BUSY) return -5;  // EIO (busy_timeout has waited already: another dockless holding on)
  }
}
static int commit(nstore *s) { return run(Q(s, Q_COMMIT)); }
static void rollback(nstore *s) { run(Q(s, Q_ROLLBACK)); }
// a name a directory can hold: 1 to 255 bytes, no slash or NUL, not . or ..
static int name_ok(const char *name, size_t n) {
  if (!n || n > 255) return n ? -36 : -2;  // ENAMETOOLONG, ENOENT (an empty name names nothing)
  if (memchr(name, '/', n) || memchr(name, 0, n)) return -22;
  if ((n == 1 && name[0] == '.') || (n == 2 && name[0] == '.' && name[1] == '.')) return -22;
  return 0;
}

int ns_is_store(const char *dir) {
  char p[1100];
  snprintf(p, sizeof p, "%s/names.db", dir);
  int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) return 0;
  char id[4];
  ssize_t n = pread(fd, id, sizeof id, 68);  // SQLite's application_id, big endian
  close(fd);
  return n == sizeof id && !memcmp(id, "dkln", sizeof id);
}

int ns_open(const char *dir, int create, nstore **out) {
  *out = NULL;
  if (strlen(dir) >= 1024) return -36;
  if (!create && !ns_is_store(dir)) return -2;
  if (create) { mkdir(dir, 0755); char d[1100]; snprintf(d, sizeof d, "%s/data", dir); mkdir(d, 0700); }
  nstore *s = calloc(1, sizeof *s);
  if (!s) return -12;
  strlcpy(s->dir, dir, sizeof s->dir);
  pthread_mutex_init(&s->mu, NULL);
  char p[1100];
  snprintf(p, sizeof p, "%s/names.db", dir);
  if (sqlite3_open_v2(p, &s->db, SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0) | SQLITE_OPEN_NOMUTEX, NULL) != SQLITE_OK) goto fail;
  sqlite3_busy_timeout(s->db, 30000);
  if (create && sqlite3_exec(s->db, "PRAGMA application_id=0x646b6c6e", NULL, NULL, NULL) != SQLITE_OK) goto fail;  // dkln, in the file before WAL
  if (sqlite3_exec(s->db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", NULL, NULL, NULL) != SQLITE_OK) goto fail;
  if (create) {
    if (sqlite3_exec(s->db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) goto fail;
    if (sqlite3_exec(s->db, SCHEMA, NULL, NULL, NULL) != SQLITE_OK) { sqlite3_exec(s->db, "ROLLBACK", NULL, NULL, NULL); goto fail; }
    char ins[400];
    int64_t t = ns_now();
    snprintf(ins, sizeof ins,
             "INSERT OR IGNORE INTO meta VALUES('format', '" NS_FORMAT "');"
             "INSERT OR IGNORE INTO inode(ino, mode, uid, gid, nlink, rdev, flags, parent, data, ctime, mtime, atime) VALUES(1, %d, 0, 0, 2, 0, 0, 1, 0, %lld, %lld, %lld);",
             040755, (long long)t, (long long)t, (long long)t);
    if (sqlite3_exec(s->db, ins, NULL, NULL, NULL) != SQLITE_OK || sqlite3_exec(s->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
      sqlite3_exec(s->db, "ROLLBACK", NULL, NULL, NULL);
      goto fail;
    }
  }
  sqlite3_stmt *f = NULL;  // (a store of a format this dockless does not know: not used)
  int known = sqlite3_prepare_v2(s->db, "SELECT value FROM meta WHERE key='format'", -1, &f, NULL) == SQLITE_OK && sqlite3_step(f) == SQLITE_ROW &&
              !strcmp((const char *)sqlite3_column_text(f, 0), NS_FORMAT);
  sqlite3_finalize(f);
  if (!known) goto fail;
  // Existing format 1 stores need the same index for ns_gc as new stores.
  if (sqlite3_exec(s->db, "CREATE INDEX IF NOT EXISTS inode_data ON inode(data)", NULL, NULL, NULL) != SQLITE_OK) goto fail;
  for (int q = 0; q < Q_N; q++)
    if (sqlite3_prepare_v3(s->db, QS[q], -1, SQLITE_PREPARE_PERSISTENT, &s->st[q], NULL) != SQLITE_OK) goto fail;
  *out = s;
  return 0;
fail:
  ns_close(s);
  return -5;
}

void ns_close(nstore *s) {
  if (!s) return;
  for (int q = 0; q < Q_N; q++) if (s->st[q]) sqlite3_finalize(s->st[q]);
  for (int t = 1; t < NS_TREES; t++) ns_close(s->tree[t]);
  if (s->db) sqlite3_close(s->db);
  pthread_mutex_destroy(&s->mu);
  free(s);
}

// ---- host objects: data/xx/<16 hex>
void ns_data_path(nstore *s, uint64_t id, char *out, size_t n) { snprintf(out, n, "%s/data/%02llx/%016llx", s->dir, (unsigned long long)(id >> 56), (unsigned long long)id); }
// a data/xx directory 0.4.0 made under the guest's umask (0777: 0000), its user's to search no more: its
// user's again; 1 when mended
static int data_dir_mend(const char *d) {
  struct stat st;
  if (lstat(d, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0700) == 0700) return 0;
  return !fchmodat(AT_FDCWD, d, 0700, AT_SYMLINK_NOFOLLOW_ANY);
}
// a new id and its host path (its directory made): the caller makes the object there (open O_EXCL, mkfifo,
// bind), then names it (ns_make with data=id); removes it if that fails
int ns_data_new(nstore *s, uint64_t *id, char *out, size_t n) {
  uint64_t v = 0;
  while (!v) arc4random_buf(&v, sizeof v);
  *id = v;
  char d[1100];
  snprintf(d, sizeof d, "%s/data/%02llx", s->dir, (unsigned long long)(v >> 56));
  if (mkdir(d, 0700)) { if (errno != EEXIST) return -lerr(errno); data_dir_mend(d); }
  ns_data_path(s, v, out, n);
  return 0;
}

// ---- lookups
static int look_locked(nstore *s, uint64_t parent, const char *name, size_t n, uint64_t *ino) {
  sqlite3_stmt *x = Q(s, Q_LOOK);
  sqlite3_bind_int64(x, 1, (int64_t)parent);
  bname(x, 2, name, n);
  int r = sqlite3_step(x);
  if (r == SQLITE_ROW) { *ino = (uint64_t)sqlite3_column_int64(x, 0); sqlite3_reset(x); return *ino ? 0 : 1; }
  sqlite3_reset(x);
  return r == SQLITE_DONE ? -2 : -5;
}
// 0: found (*ino), 1: a whiteout, -2: none
static int t_lookup(nstore *s, uint64_t parent, const char *name, size_t n, uint64_t *ino) {
  *ino = 0;
  int e = name_ok(name, n);
  if (e) return e;
  pthread_mutex_lock(&s->mu);
  int r = look_locked(s, parent, name, n, ino);
  pthread_mutex_unlock(&s->mu);
  return r;
}
static int get_locked(nstore *s, uint64_t ino, struct ns_attr *a) {
  sqlite3_stmt *x = Q(s, Q_INO_GET);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  int r = sqlite3_step(x);
  if (r != SQLITE_ROW) { sqlite3_reset(x); return r == SQLITE_DONE ? -2 : -5; }
  memset(a, 0, sizeof *a);
  a->ino = ino;
  a->mode = (uint32_t)sqlite3_column_int(x, 0);
  a->uid = (uint32_t)sqlite3_column_int64(x, 1);
  a->gid = (uint32_t)sqlite3_column_int64(x, 2);
  a->nlink = (uint32_t)sqlite3_column_int(x, 3);
  a->rdev = (uint64_t)sqlite3_column_int64(x, 4);
  a->flags = (uint32_t)sqlite3_column_int(x, 5);
  a->parent = (uint64_t)sqlite3_column_int64(x, 6);
  a->data = (uint64_t)sqlite3_column_int64(x, 7);
  a->ctime = sqlite3_column_int64(x, 8);
  a->mtime = sqlite3_column_int64(x, 9);
  a->atime = sqlite3_column_int64(x, 10);
  if (S_ISLNK(a->mode)) a->size = (uint64_t)sqlite3_column_int64(x, 11);  // (a symlink's: its target's length)
  else if (S_ISDIR(a->mode)) { a->size = 4096; a->blocks = 8; }  // (as ext4 gives a small directory)
  sqlite3_reset(x);
  return 0;
}
// an inode's attributes; a regular file's size, mtime and atime are its host file's (and ctime the later)
static int t_getattr(nstore *s, uint64_t ino, struct ns_attr *a) {
  pthread_mutex_lock(&s->mu);
  int r = get_locked(s, ino, a);
  pthread_mutex_unlock(&s->mu);
  if (r || !S_ISREG(a->mode) || !a->data) return r;
  char h[1200];
  struct stat st;
  ns_data_path(s, a->data, h, sizeof h);
  if (stat(h, &st)) {  // (gone: the inode a descriptor still had, its size from fstat)
    if (errno != EACCES) return 0;
    char d[1200];
    strlcpy(d, h, sizeof d);
    char *sl = strrchr(d, '/');
    if (sl) *sl = 0;
    data_dir_mend(d);  // (its directory 0.4.0 left 0000; mended by another meanwhile, as well)
    if (stat(h, &st)) return 0;
  }
  // 0.4.0 made data files under the guest's umask (0777: 0000, 0377: 0400), its user's to open no more.
  // The store knows the inode even where the Mac refused its attribute (the guest's mode stays the store's).
  if ((st.st_mode & 0600) != 0600 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
      !fchmodat(AT_FDCWD, h, 0600, AT_SYMLINK_NOFOLLOW_ANY)) ns_mark(h, ino);
  a->size = (uint64_t)st.st_size;
  a->blocks = (uint64_t)st.st_blocks;
  a->mtime = (int64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec;
  a->atime = (int64_t)st.st_atimespec.tv_sec * 1000000000 + st.st_atimespec.tv_nsec;
  int64_t hc = (int64_t)st.st_ctimespec.tv_sec * 1000000000 + st.st_ctimespec.tv_nsec;
  if (hc > a->ctime) a->ctime = hc;
  return 0;
}
static int64_t t_readlink(nstore *s, uint64_t ino, char *out, size_t n) {
  pthread_mutex_lock(&s->mu);
  sqlite3_stmt *x = NULL;
  int64_t r = -22;  // EINVAL: no symlink
  if (sqlite3_prepare_v2(s->db, "SELECT mode, target FROM inode WHERE ino=?1", -1, &x, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    if (sqlite3_step(x) == SQLITE_ROW) {
      if (S_ISLNK(sqlite3_column_int(x, 0))) {
        size_t k = (size_t)sqlite3_column_bytes(x, 1);
        if (k > n) k = n;
        memcpy(out, sqlite3_column_blob(x, 1), k);
        r = (int64_t)k;
      }
    } else r = -2;
  }
  sqlite3_finalize(x);
  pthread_mutex_unlock(&s->mu);
  return r;
}

// ---- changes
static int dir_touch(nstore *s, uint64_t dir, int64_t t) {
  sqlite3_stmt *x = Q(s, Q_TIMES_DIR);
  sqlite3_bind_int64(x, 1, (int64_t)dir);
  sqlite3_bind_int64(x, 2, t);
  return run(x);
}
static int nl_add(nstore *s, uint64_t ino, int d) {
  sqlite3_stmt *x = Q(s, Q_NL_ADD);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  sqlite3_bind_int(x, 2, d);
  return run(x);
}
static int ent_put(nstore *s, uint64_t parent, const char *name, size_t n, uint64_t ino) {
  sqlite3_stmt *x = Q(s, Q_ENT_INS);
  sqlite3_bind_int64(x, 1, (int64_t)parent);
  bname(x, 2, name, n);
  sqlite3_bind_int64(x, 3, (int64_t)ino);
  return run(x);
}
static int ent_del(nstore *s, uint64_t parent, const char *name, size_t n) {
  sqlite3_stmt *x = Q(s, Q_ENT_DEL);
  sqlite3_bind_int64(x, 1, (int64_t)parent);
  bname(x, 2, name, n);
  return run(x);
}
static int has_children(nstore *s, uint64_t dir) {
  sqlite3_stmt *x = Q(s, Q_ANY_CHILD);
  sqlite3_bind_int64(x, 1, (int64_t)dir);
  int r = sqlite3_step(x) == SQLITE_ROW;
  sqlite3_reset(x);
  return r;
}
// a directory that can take a new name: exists, is a directory, has a name itself (not removed)
static int dir_ok(nstore *s, uint64_t dir, struct ns_attr *d) {
  int r = get_locked(s, dir, d);
  if (r) return r;
  if (!S_ISDIR(d->mode)) return -20;  // ENOTDIR
  if (!d->nlink) return -2;  // (removed, a descriptor or a working directory still on it)
  return 0;
}
// an inode a name less: one with no name left keeps its row (a descriptor may still use it: ns_gc takes it)
// and gives up its host object, which the caller removes after the commit (*gone)
static int unname(nstore *s, uint64_t ino, const struct ns_attr *a, uint64_t *gone) {
  int r = nl_add(s, ino, S_ISDIR(a->mode) ? -(int)a->nlink : -1);
  if (r) return r;
  if ((S_ISDIR(a->mode) || a->nlink <= 1) && a->data) *gone = a->data;
  sqlite3_stmt *x = Q(s, Q_SET_CTIME);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  sqlite3_bind_int64(x, 2, ns_now());
  return run(x);
}
static void data_gone(nstore *s, uint64_t id) {
  if (!id) return;
  char h[1200];
  ns_data_path(s, id, h, sizeof h);
  unlink(h);
}

// a new name for a new inode: a directory, a symlink (target), or a file, FIFO or socket whose host object
// is data (ns_data_new's id, made already; 0 for none), with its extended attributes xa (none: NULL). EEXIST
// when the name is taken (a whiteout is replaced)
static int t_make(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t rdev, uint64_t data,
            const char *target, size_t tl, const struct ns_xattr *xa, size_t nxa, uint64_t *ino) {
  int e = name_ok(name, n);
  if (e) return e;
  if (S_ISLNK(mode) && (!tl || tl >= 4096)) return tl ? -36 : -2;
  for (size_t k = 0; k < nxa; k++) {  // (Linux's limits, as t_setxattr's)
    size_t xl = strlen(xa[k].name);
    if (!xl || xl > 255) return -34;
    if (xa[k].size > 65536) return -7;
  }
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (r) goto out;
  struct ns_attr d;
  uint64_t old;
  if ((r = dir_ok(s, parent, &d))) goto undo;
  int k = look_locked(s, parent, name, n, &old);
  if (k == 0) { r = -17; goto undo; }  // EEXIST
  if (k < -2) { r = k; goto undo; }
  int64_t t = ns_now();
  sqlite3_stmt *x = Q(s, Q_INO_INS);
  sqlite3_bind_int(x, 1, (int)mode);
  sqlite3_bind_int64(x, 2, uid);
  sqlite3_bind_int64(x, 3, gid);
  sqlite3_bind_int(x, 4, S_ISDIR(mode) ? 2 : 1);
  sqlite3_bind_int64(x, 5, (int64_t)rdev);
  sqlite3_bind_int64(x, 6, S_ISDIR(mode) ? (int64_t)parent : 0);
  sqlite3_bind_int64(x, 7, (int64_t)data);
  sqlite3_bind_int64(x, 8, t);
  if (S_ISLNK(mode)) sqlite3_bind_blob(x, 9, target, (int)tl, SQLITE_TRANSIENT); else sqlite3_bind_null(x, 9);
  // Replacing a whiteout must keep the image's children hidden from the first lookup.
  sqlite3_bind_int(x, 10, k == 1 && S_ISDIR(mode) ? NS_OPAQUE : 0);
  if ((r = run(x))) goto undo;
  uint64_t i = (uint64_t)sqlite3_last_insert_rowid(s->db);
  if ((r = ent_put(s, parent, name, n, i)) || (S_ISDIR(mode) && (r = nl_add(s, parent, 1))) || (r = dir_touch(s, parent, t))) goto undo;
  for (size_t k = 0; k < nxa; k++) {
    x = Q(s, Q_X_SET);
    sqlite3_bind_int64(x, 1, (int64_t)i);
    bname(x, 2, xa[k].name, strlen(xa[k].name));
    sqlite3_bind_blob(x, 3, xa[k].size ? xa[k].value : "", (int)xa[k].size, SQLITE_TRANSIENT);
    if ((r = run(x))) goto undo;
  }
  if ((r = commit(s))) goto undo;
  if (ino) *ino = i;
  goto out;
undo:
  rollback(s);
out:
  pthread_mutex_unlock(&s->mu);
  return r;
}

// another name for a file (not a directory: EPERM, as Linux)
static int t_link(nstore *s, uint64_t ino, uint64_t parent, const char *name, size_t n) {
  int e = name_ok(name, n);
  if (e) return e;
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (r) goto out;
  struct ns_attr a, d;
  uint64_t old;
  if ((r = get_locked(s, ino, &a))) goto undo;
  if (S_ISDIR(a.mode)) { r = -1; goto undo; }
  if (!a.nlink) { r = -2; goto undo; }  // (a file removed already: ENOENT, as Linux for one with no name left)
  if ((r = dir_ok(s, parent, &d))) goto undo;
  int k = look_locked(s, parent, name, n, &old);
  if (k == 0) { r = -17; goto undo; }
  int64_t t = ns_now();
  sqlite3_stmt *x = Q(s, Q_SET_CTIME);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  sqlite3_bind_int64(x, 2, t);
  if ((r = ent_put(s, parent, name, n, ino)) || (r = nl_add(s, ino, 1)) || (r = run(x)) || (r = dir_touch(s, parent, t))) goto undo;
  r = commit(s);
  if (!r) goto out;
undo:
  rollback(s);
out:
  pthread_mutex_unlock(&s->mu);
  return r;
}

// a name gone: unlink (dir 0: not a directory, EISDIR) or rmdir (dir 1: an empty directory; ENOTDIR,
// ENOTEMPTY). whiteout: the name left as a whiteout (the overlay's, for an entry the image has too)
static int t_unlink(nstore *s, uint64_t parent, const char *name, size_t n, int dir, int whiteout) {
  int e = name_ok(name, n);
  if (e) return e;
  pthread_mutex_lock(&s->mu);
  uint64_t gone = 0, ino;
  int r = begin(s);
  if (r) goto out;
  struct ns_attr a;
  int k = look_locked(s, parent, name, n, &ino);
  if (k) { r = k == 1 ? -2 : k; goto undo; }
  if ((r = get_locked(s, ino, &a))) goto undo;
  if (dir && !S_ISDIR(a.mode)) { r = -20; goto undo; }
  if (!dir && S_ISDIR(a.mode)) { r = -21; goto undo; }  // EISDIR
  if (dir && has_children(s, ino)) { r = -39; goto undo; }  // ENOTEMPTY
  if (dir) {  // (its whiteouts go with it)
    sqlite3_stmt *x = NULL;
    if (sqlite3_prepare_v2(s->db, "DELETE FROM dirent WHERE parent=?1", -1, &x, NULL) != SQLITE_OK) { r = -5; goto undo; }
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    r = sqlite3_step(x) == SQLITE_DONE ? 0 : -5;
    sqlite3_finalize(x);
    if (r) goto undo;
  }
  if ((r = whiteout ? ent_put(s, parent, name, n, 0) : ent_del(s, parent, name, n))) goto undo;
  if ((r = unname(s, ino, &a, &gone)) || (dir && (r = nl_add(s, parent, -1))) || (r = dir_touch(s, parent, ns_now()))) goto undo;
  if ((r = commit(s))) goto undo;
  goto out;
undo:
  rollback(s);
  gone = 0;
out:
  pthread_mutex_unlock(&s->mu);
  data_gone(s, gone);
  return r;
}

// d below a (a itself too)? A directory's parents up to the root
static int is_below(nstore *s, uint64_t d, uint64_t a) {
  for (int k = 0; k < 4096; k++) {
    if (d == a) return 1;
    if (d == 1) return 0;
    struct ns_attr x;
    if (get_locked(s, d, &x)) return 0;
    d = x.parent;
  }
  return 1;  // (a loop: refused as if it were)
}

// rename(2) and renameat2's flags: NS_NOREPLACE (EEXIST when the new name is taken), NS_EXCHANGE (both must
// exist), NS_WHITEOUT (the old name left a whiteout: the overlay's)
static int t_rename(nstore *s, uint64_t p1, const char *n1, size_t l1, uint64_t p2, const char *n2, size_t l2, unsigned fl) {
  int e = name_ok(n1, l1);
  if (!e) e = name_ok(n2, l2);
  if (e) return e;
  if ((fl & NS_EXCHANGE) && (fl & (NS_NOREPLACE | NS_WHITEOUT))) return -22;
  pthread_mutex_lock(&s->mu);
  uint64_t gone = 0, i1, i2 = 0;
  int r = begin(s);
  if (r) goto out;
  struct ns_attr a1, a2, d2;
  int k = look_locked(s, p1, n1, l1, &i1);
  if (k) { r = k == 1 ? -2 : k; goto undo; }
  if ((r = get_locked(s, i1, &a1)) || (r = dir_ok(s, p2, &d2))) goto undo;
  k = look_locked(s, p2, n2, l2, &i2);
  if (k < -2) { r = k; goto undo; }
  int have2 = k == 0;
  if (!have2) i2 = 0;
  if ((fl & NS_NOREPLACE) && have2) { r = -17; goto undo; }
  if ((fl & NS_EXCHANGE) && !have2) { r = -2; goto undo; }
  if (have2 && i1 == i2) {  // the same file under both names: nothing happens (Linux's)
    if ((r = commit(s))) goto undo;
    goto out;
  }
  if (have2 && (r = get_locked(s, i2, &a2))) goto undo;
  // a directory into itself or below it: EINVAL (either way, for an exchange)
  if (S_ISDIR(a1.mode) && p1 != p2 && is_below(s, p2, i1)) { r = -22; goto undo; }
  if ((fl & NS_EXCHANGE) && have2 && S_ISDIR(a2.mode) && p1 != p2 && is_below(s, p1, i2)) { r = -22; goto undo; }
  if (have2 && !(fl & NS_EXCHANGE)) {
    if (S_ISDIR(a1.mode) && !S_ISDIR(a2.mode)) { r = -20; goto undo; }
    if (!S_ISDIR(a1.mode) && S_ISDIR(a2.mode)) { r = -21; goto undo; }
    if (S_ISDIR(a2.mode) && has_children(s, i2)) { r = -39; goto undo; }
  }
  int64_t t = ns_now();
  if (fl & NS_EXCHANGE) {
    if ((r = ent_put(s, p1, n1, l1, i2)) || (r = ent_put(s, p2, n2, l2, i1))) goto undo;
    if (p1 != p2) {
      int d1 = S_ISDIR(a1.mode), dd2 = S_ISDIR(a2.mode);
      if (d1 != dd2 && ((r = nl_add(s, p1, dd2 - d1)) || (r = nl_add(s, p2, d1 - dd2)))) goto undo;
    }
  } else {
    if (have2) {
      if (S_ISDIR(a2.mode)) {  // (an empty directory replaced: its whiteouts go with it)
        sqlite3_stmt *x = NULL;
        if (sqlite3_prepare_v2(s->db, "DELETE FROM dirent WHERE parent=?1", -1, &x, NULL) != SQLITE_OK) { r = -5; goto undo; }
        sqlite3_bind_int64(x, 1, (int64_t)i2);
        r = sqlite3_step(x) == SQLITE_DONE ? 0 : -5;
        sqlite3_finalize(x);
        if (r) goto undo;
        if ((r = nl_add(s, p2, -1))) goto undo;
      }
      if ((r = unname(s, i2, &a2, &gone))) goto undo;
    }
    if ((r = ent_put(s, p2, n2, l2, i1))) goto undo;
    if ((r = (fl & NS_WHITEOUT) ? ent_put(s, p1, n1, l1, 0) : ent_del(s, p1, n1, l1))) goto undo;
    if (S_ISDIR(a1.mode) && p1 != p2 && ((r = nl_add(s, p1, -1)) || (r = nl_add(s, p2, 1)))) goto undo;
  }
  // a directory moved: its parent (an exchanged one's too)
  sqlite3_stmt *x;
  if (S_ISDIR(a1.mode) && p1 != p2) { x = Q(s, Q_SET_PARENT); sqlite3_bind_int64(x, 1, (int64_t)i1); sqlite3_bind_int64(x, 2, (int64_t)p2); if ((r = run(x))) goto undo; }
  if ((fl & NS_EXCHANGE) && S_ISDIR(a2.mode) && p1 != p2) { x = Q(s, Q_SET_PARENT); sqlite3_bind_int64(x, 1, (int64_t)i2); sqlite3_bind_int64(x, 2, (int64_t)p1); if ((r = run(x))) goto undo; }
  x = Q(s, Q_SET_CTIME);
  sqlite3_bind_int64(x, 1, (int64_t)i1);
  sqlite3_bind_int64(x, 2, t);
  if ((r = run(x)) || (r = dir_touch(s, p1, t)) || (p1 != p2 && (r = dir_touch(s, p2, t)))) goto undo;
  if ((r = commit(s))) goto undo;
  goto out;
undo:
  rollback(s);
  gone = 0;
out:
  pthread_mutex_unlock(&s->mu);
  data_gone(s, gone);
  return r;
}

// one row of inode changed, in a transaction of its own: q with ino as ?1 and up to three values after it
// (ENOENT when no inode has that number)
static int set1(nstore *s, int q, uint64_t ino, int nv, int64_t v1, int64_t v2, int64_t v3) {
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (!r) {
    sqlite3_stmt *x = Q(s, q);
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    if (nv > 0) sqlite3_bind_int64(x, 2, v1);
    if (nv > 1) sqlite3_bind_int64(x, 3, v2);
    if (nv > 2) sqlite3_bind_int64(x, 4, v3);
    r = run(x);
    if (!r && !sqlite3_changes(s->db)) r = -2;
    if (r || (r = commit(s))) rollback(s);
  }
  pthread_mutex_unlock(&s->mu);
  return r;
}
static int t_chmod(nstore *s, uint64_t ino, uint32_t mode) { return set1(s, Q_SET_MODE, ino, 2, mode & 07777, ns_now(), 0); }
static int t_chown(nstore *s, uint64_t ino, uint32_t uid, uint32_t gid) { return set1(s, Q_SET_OWNER, ino, 3, uid, gid, ns_now()); }
// times of what is not a regular file (a regular file's are its host file's: utimensat there)
static int t_utimes(nstore *s, uint64_t ino, int64_t atime, int64_t mtime) { return set1(s, Q_SET_TIMES, ino, 3, atime, mtime, ns_now()); }
static int t_set_flags(nstore *s, uint64_t ino, uint32_t flags) { return set1(s, Q_SET_FLAGS, ino, 1, flags, 0, 0); }

// a whiteout at a name nothing has (EEXIST when an entry has it; one there already: nothing to do)
static int t_whiteout(nstore *s, uint64_t parent, const char *name, size_t n) {
  int e = name_ok(name, n);
  if (e) return e;
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (r) goto out;
  struct ns_attr d;
  uint64_t old;
  if ((r = dir_ok(s, parent, &d))) goto undo;
  int k = look_locked(s, parent, name, n, &old);
  if (k == 0) { r = -17; goto undo; }
  if (k == 1) { r = commit(s); if (r) goto undo; goto out; }
  if (k != -2) { r = k; goto undo; }
  if ((r = ent_put(s, parent, name, n, 0)) || (r = commit(s))) goto undo;
  goto out;
undo:
  rollback(s);
out:
  pthread_mutex_unlock(&s->mu);
  return r;
}
// a whiteout gone (nothing else at the name touched)
static int t_unwhite(nstore *s, uint64_t parent, const char *name, size_t n) {
  int e = name_ok(name, n);
  if (e) return e;
  pthread_mutex_lock(&s->mu);
  sqlite3_stmt *x = NULL;
  int r = -5;
  if (sqlite3_prepare_v2(s->db, "DELETE FROM dirent WHERE parent=?1 AND name=?2 AND ino=0", -1, &x, NULL) == SQLITE_OK) {
    sqlite3_bind_int64(x, 1, (int64_t)parent);
    bname(x, 2, name, n);
    r = sqlite3_step(x) == SQLITE_DONE ? 0 : -5;
  }
  sqlite3_finalize(x);
  pthread_mutex_unlock(&s->mu);
  return r;
}
// every whiteout in the tree below directory dir gone (a directory moved: nothing of the image's is below it there)
static int t_drop_whiteouts(nstore *s, uint64_t dir) {
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (!r) {
    sqlite3_stmt *x = NULL;
    char q[400];
    snprintf(q, sizeof q,
             "WITH RECURSIVE t(d) AS (SELECT %lld UNION SELECT e.ino FROM dirent e JOIN inode i ON i.ino=e.ino JOIN t ON e.parent=t.d"
             " WHERE (i.mode & 61440)=16384) DELETE FROM dirent WHERE ino=0 AND parent IN t",
             (long long)dir);
    if (!r && sqlite3_prepare_v2(s->db, q, -1, &x, NULL) == SQLITE_OK) r = sqlite3_step(x) == SQLITE_DONE ? 0 : -5;
    else r = -5;
    sqlite3_finalize(x);
    if (r || (r = commit(s))) rollback(s);
  }
  pthread_mutex_unlock(&s->mu);
  return r;
}
// a path of inode ino from the root (one of its names; a directory's only one): its length, or -ENOENT for an
// inode no name has now
static int t_path(nstore *s, uint64_t ino, char *out, size_t n) {
  char buf[4096];
  size_t at = sizeof buf - 1;
  buf[at] = 0;
  int r = 0;
  pthread_mutex_lock(&s->mu);
  sqlite3_stmt *x = NULL;
  if (sqlite3_prepare_v2(s->db, "SELECT parent, name FROM dirent WHERE ino=?1 LIMIT 1", -1, &x, NULL) != SQLITE_OK) r = -5;
  for (int k = 0; !r && ino != 1; k++) {
    if (k > 2048) { r = -40; break; }
    sqlite3_reset(x);
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    if (sqlite3_step(x) != SQLITE_ROW) { r = -2; break; }
    size_t l = (size_t)sqlite3_column_bytes(x, 1);
    if (l + 1 > at) { r = -36; break; }
    at -= l;
    memcpy(buf + at, sqlite3_column_blob(x, 1), l);
    buf[--at] = '/';
    ino = (uint64_t)sqlite3_column_int64(x, 0);
  }
  sqlite3_finalize(x);
  pthread_mutex_unlock(&s->mu);
  if (r) return r;
  if (at == sizeof buf - 1) buf[--at] = '/';
  size_t len = sizeof buf - 1 - at;
  if (len >= n) return -36;
  memcpy(out, buf + at, len + 1);
  return (int)len;
}

// ---- a directory's entries, by name (whiteouts too when asked: ino 0, type 0)
static int t_list(nstore *s, uint64_t dir, int whiteouts, struct ns_dent **out, int *count) {
  *out = NULL; *count = 0;
  pthread_mutex_lock(&s->mu);
  struct ns_attr d;
  int r = get_locked(s, dir, &d);
  if (!r && !S_ISDIR(d.mode)) r = -20;
  if (r) { pthread_mutex_unlock(&s->mu); return r; }
  sqlite3_stmt *x = Q(s, Q_LIST);
  sqlite3_bind_int64(x, 1, (int64_t)dir);
  int cap = 0, n = 0;
  struct ns_dent *v = NULL;
  int k;
  while ((k = sqlite3_step(x)) == SQLITE_ROW) {
    uint64_t ino = (uint64_t)sqlite3_column_int64(x, 1);
    if (!ino && !whiteouts) continue;
    if (n == cap) {
      struct ns_dent *nv = realloc(v, sizeof *v * (size_t)(cap = cap ? cap * 2 : 32));
      if (!nv) { r = -12; break; }
      v = nv;
    }
    size_t l = (size_t)sqlite3_column_bytes(x, 0);
    if (l > 255) l = 255;
    memcpy(v[n].name, sqlite3_column_blob(x, 0), l);
    v[n].name[l] = 0;
    v[n].len = (uint8_t)l;
    v[n].ino = ino;
    v[n].mode = ino ? (uint32_t)sqlite3_column_int(x, 2) : 0;
    n++;
  }
  if (!r && k != SQLITE_DONE) r = -5;
  sqlite3_reset(x);
  pthread_mutex_unlock(&s->mu);
  if (r) { free(v); return r; }
  *out = v; *count = n;
  return 0;
}

// ---- extended attributes (Linux's limits: names to 255 bytes, values to 64 KB)
static int64_t t_getxattr(nstore *s, uint64_t ino, const char *name, void *out, size_t n) {
  size_t nl = strlen(name);
  if (!nl || nl > 255) return -34;  // ERANGE
  pthread_mutex_lock(&s->mu);
  sqlite3_stmt *x = Q(s, Q_X_GET);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  bname(x, 2, name, nl);
  int64_t r = -61;  // ENODATA
  if (sqlite3_step(x) == SQLITE_ROW) {
    size_t k = (size_t)sqlite3_column_bytes(x, 0);
    if (!n) r = (int64_t)k;
    else if (k > n) r = -34;
    else { memcpy(out, sqlite3_column_blob(x, 0), k); r = (int64_t)k; }
  }
  sqlite3_reset(x);
  pthread_mutex_unlock(&s->mu);
  return r;
}
// (in a transaction) name set (flags: Linux's XATTR_CREATE, 1: EEXIST when there, and XATTR_REPLACE, 2: ENODATA
// when not) or removed (ENODATA when not there), the inode's ctime the change's
static int x_change_in(nstore *s, uint64_t ino, int remove, const char *name, size_t nl, const void *v, size_t n, int flags) {
  sqlite3_stmt *x;
  int r;
  if (remove) {
    x = Q(s, Q_X_DEL);
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    bname(x, 2, name, nl);
    if ((r = run(x))) return r;
    if (!sqlite3_changes(s->db)) return -61;
  } else {
    x = Q(s, Q_X_GET);
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    bname(x, 2, name, nl);
    int have = sqlite3_step(x) == SQLITE_ROW;
    sqlite3_reset(x);
    if ((flags & 1) && have) return -17;
    if ((flags & 2) && !have) return -61;
    x = Q(s, Q_X_SET);
    sqlite3_bind_int64(x, 1, (int64_t)ino);
    bname(x, 2, name, nl);
    sqlite3_bind_blob(x, 3, n ? v : "", (int)n, SQLITE_TRANSIENT);
    if ((r = run(x))) return r;
  }
  x = Q(s, Q_SET_CTIME);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  sqlite3_bind_int64(x, 2, ns_now());
  return run(x);
}
// an extended attribute set or removed (name NULL: neither), in one transaction with what comes first while the
// inode lacks flag mark (0: nothing): the attributes seed set on it and mark added. A change that fails
// leaves neither
static int t_xattr_change(nstore *s, uint64_t ino, const struct ns_xattr *seed, size_t nseed, uint32_t mark, int remove, const char *name,
                          const void *v, size_t n, int flags) {
  size_t nl = name ? strlen(name) : 0;
  if (name && (!nl || nl > 255)) return -34;
  if (n > 65536) return -7;  // E2BIG
  pthread_mutex_lock(&s->mu);
  int r = begin(s);
  if (r) goto out;
  struct ns_attr a;
  if ((r = get_locked(s, ino, &a))) goto undo;
  if (mark && !(a.flags & mark)) {
    for (size_t k = 0; k < nseed && !r; k++) {
      sqlite3_stmt *x = Q(s, Q_X_SET);
      sqlite3_bind_int64(x, 1, (int64_t)ino);
      bname(x, 2, seed[k].name, strlen(seed[k].name));
      sqlite3_bind_blob(x, 3, seed[k].size ? seed[k].value : "", (int)seed[k].size, SQLITE_TRANSIENT);
      r = run(x);
    }
    sqlite3_stmt *f = Q(s, Q_SET_FLAGS);
    sqlite3_bind_int64(f, 1, (int64_t)ino);
    sqlite3_bind_int64(f, 2, a.flags | mark);
    if (r || (r = run(f))) goto undo;
  }
  if (name && (r = x_change_in(s, ino, remove, name, nl, v, n, flags))) goto undo;
  if (!(r = commit(s))) goto out;
undo:
  rollback(s);
out:
  pthread_mutex_unlock(&s->mu);
  return r;
}
static int t_setxattr(nstore *s, uint64_t ino, const char *name, const void *v, size_t n, int flags) {
  return t_xattr_change(s, ino, NULL, 0, 0, 0, name, v, n, flags);
}
static int t_removexattr(nstore *s, uint64_t ino, const char *name) { return t_xattr_change(s, ino, NULL, 0, 0, 1, name, NULL, 0, 0); }
// the names, each NUL-terminated, as listxattr(2) gives them (n 0: the size wanted)
static int64_t t_listxattr(nstore *s, uint64_t ino, char *out, size_t n) {
  pthread_mutex_lock(&s->mu);
  sqlite3_stmt *x = Q(s, Q_X_LIST);
  sqlite3_bind_int64(x, 1, (int64_t)ino);
  size_t used = 0;
  int64_t r = 0;
  while (sqlite3_step(x) == SQLITE_ROW) {
    size_t k = (size_t)sqlite3_column_bytes(x, 0);
    if (n && used + k + 1 > n) { r = -34; break; }
    if (n) { memcpy(out + used, sqlite3_column_blob(x, 0), k); out[used + k] = 0; }
    used += k + 1;
  }
  sqlite3_reset(x);
  pthread_mutex_unlock(&s->mu);
  return r ? r : (int64_t)used;
}

// a host file's inode in the store, recorded on it at its making
void ns_mark(const char *hp, uint64_t ino) {
  char v[24];
  snprintf(v, sizeof v, "%llx", (unsigned long long)(ino & ((1ull << NS_TSHIFT) - 1)));
  setxattr(hp, INO_XATTR, v, strlen(v), 0, XATTR_NOFOLLOW);
}

// ---- a store no dockless uses (before a container starts): the inodes no name has, and the host
// objects no inode has, removed; each host object's inode attribute set where a crash left it unset.
// The number of host objects removed
int ns_gc(nstore *s) {
  pthread_mutex_lock(&s->mu);
  int gone = 0;
  if (begin(s)) { pthread_mutex_unlock(&s->mu); return -5; }
  int ok = sqlite3_exec(s->db,
                        "DELETE FROM xattr WHERE ino IN (SELECT ino FROM inode WHERE nlink<=0 AND ino!=1);"
                        "DELETE FROM inode WHERE nlink<=0 AND ino!=1;",
                        NULL, NULL, NULL) == SQLITE_OK;
  if (!ok || commit(s)) { rollback(s); pthread_mutex_unlock(&s->mu); return -5; }
  sqlite3_stmt *x = NULL;
  ok = sqlite3_prepare_v2(s->db, "SELECT ino FROM inode WHERE data=?1 LIMIT 1", -1, &x, NULL) == SQLITE_OK;
  char d[1100];
  snprintf(d, sizeof d, "%s/data", s->dir);
  DIR *top = ok ? opendir(d) : NULL;
  struct dirent *e;
  while (ok && top && (e = readdir(top))) {
    if (e->d_name[0] == '.') continue;
    char sub[1400];
    snprintf(sub, sizeof sub, "%s/%s", d, e->d_name);
    DIR *in = opendir(sub);
    struct dirent *f;
    while (in && (f = readdir(in))) {
      if (f->d_name[0] == '.') continue;
      char *end;
      unsigned long long id = strtoull(f->d_name, &end, 16);
      if (*end || !id) continue;
      if (sqlite3_reset(x) != SQLITE_OK || sqlite3_bind_int64(x, 1, (int64_t)id) != SQLITE_OK) { ok = 0; break; }
      int rc = sqlite3_step(x);
      if (rc != SQLITE_ROW && rc != SQLITE_DONE) { ok = 0; break; }
      char h[1800];
      snprintf(h, sizeof h, "%s/%s", sub, f->d_name);
      if (rc == SQLITE_DONE) { if (!unlink(h)) gone++; continue; }
      // (named: its inode on it, as a descriptor's calls find it; a crash after the row and before this left none)
      char want[24], have[24];
      snprintf(want, sizeof want, "%llx", (unsigned long long)sqlite3_column_int64(x, 0));
      ssize_t k = getxattr(h, INO_XATTR, have, sizeof have - 1, 0, XATTR_NOFOLLOW);
      if (k < 0 || (have[k] = 0, strcmp(have, want))) setxattr(h, INO_XATTR, want, strlen(want), 0, XATTR_NOFOLLOW);
    }
    if (in) closedir(in);
  }
  if (top) closedir(top);
  sqlite3_finalize(x);
  pthread_mutex_unlock(&s->mu);
  return ok ? gone : -5;
}

// ---- stores mounted in a store's tree (a container's volumes in its root): an inode of mounted store t is
// t << NS_TSHIFT | its own number, the calls on it that store's; one call across stores is EXDEV
int ns_attach(nstore *s, int t, nstore *sub, const char *prefix, int ro) {
  if (t <= 0 || t >= NS_TREES || s->tree[t] || strlen(prefix) >= sizeof sub->prefix) return -22;
  strlcpy(sub->prefix, prefix, sizeof sub->prefix);
  sub->ro = ro;
  s->tree[t] = sub;
  return 0;
}
nstore *ns_tree(nstore *s, uint64_t ino) {
  unsigned t = (unsigned)(ino >> NS_TSHIFT);
  return !t ? s : t < NS_TREES ? s->tree[t] : NULL;
}
#define TMASK ((1ull << NS_TSHIFT) - 1)
#define TG(v) ((v) >> NS_TSHIFT)
#define ROUTE(v) nstore *s_ = ns_tree(s, v); uint64_t tg_ = TG(v) << NS_TSHIFT; if (!s_) return -2; (void)tg_
#define RAW(v) ((v) & TMASK)
#define TAG(v) ((v) ? (v) | tg_ : 0)
#define RW() if (s_->ro) return -30
void ns_set_notify(nstore *s, void (*fn)(const struct ns_event *e)) { s->notify = fn; }
static void tell(nstore *s, uint32_t mask, uint64_t dir, const char *name, size_t nl, uint64_t ino, uint32_t mode, int last, uint32_t cookie) {
  struct ns_event e = {mask, cookie, mode, last, dir, ino, name, nl};
  s->notify(&e);
}
// (before a change, what it changes: an entry's inode, mode and whether this is its last name; 0 for none)
static uint64_t entry_of(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t *mode, int *last) {
  uint64_t i = 0;
  struct ns_attr a;
  *mode = 0; *last = 0;
  if (ns_lookup(s, parent, name, n, &i) || !i || ns_getattr(s, i, &a)) return 0;
  *mode = a.mode; *last = S_ISDIR(a.mode) || a.nlink <= 1;
  return i;
}
int ns_parent(nstore *s, uint64_t ino, uint64_t *dir, char *name, size_t n) {
  ROUTE(ino);
  pthread_mutex_lock(&s_->mu);
  sqlite3_stmt *x = NULL;
  int r = sqlite3_prepare_v2(s_->db, "SELECT parent, name FROM dirent WHERE ino=?1 LIMIT 1", -1, &x, NULL) == SQLITE_OK ? 0 : -5;
  if (!r) {
    sqlite3_bind_int64(x, 1, (int64_t)RAW(ino));
    if (sqlite3_step(x) != SQLITE_ROW) r = -2;
    else {
      size_t l = (size_t)sqlite3_column_bytes(x, 1);
      if (l >= n) r = -36;
      else { memcpy(name, sqlite3_column_blob(x, 1), l); name[l] = 0; *dir = TAG((uint64_t)sqlite3_column_int64(x, 0)); }
    }
  }
  sqlite3_finalize(x);
  pthread_mutex_unlock(&s_->mu);
  return r;
}
int ns_lookup(nstore *s, uint64_t parent, const char *name, size_t n, uint64_t *ino) {
  ROUTE(parent);
  int r = t_lookup(s_, RAW(parent), name, n, ino);
  *ino = TAG(*ino);
  return r;
}
int ns_getattr(nstore *s, uint64_t ino, struct ns_attr *a) {
  ROUTE(ino);
  int r = t_getattr(s_, RAW(ino), a);
  if (!r) { a->ino = TAG(a->ino); a->parent = TAG(a->parent); }
  return r;
}
int64_t ns_readlink(nstore *s, uint64_t ino, char *out, size_t n) { ROUTE(ino); return t_readlink(s_, RAW(ino), out, n); }
int ns_make(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t rdev, uint64_t data,
            const char *target, size_t tl, uint64_t *ino) {
  return ns_make_x(s, parent, name, n, mode, uid, gid, rdev, data, target, tl, NULL, 0, ino);
}
int ns_make_x(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t rdev, uint64_t data,
              const char *target, size_t tl, const struct ns_xattr *xa, size_t nxa, uint64_t *ino) {
  ROUTE(parent);
  RW();
  uint64_t i = 0;
  int r = t_make(s_, RAW(parent), name, n, mode, uid, gid, rdev, data, target, tl, xa, nxa, &i);
  if (r) return r;
  if (ino) *ino = TAG(i);
  if (s->notify) tell(s, 0x100, parent, name, n, TAG(i), mode, 0, 0);
  return 0;
}
int ns_link(nstore *s, uint64_t ino, uint64_t parent, const char *name, size_t n) {
  ROUTE(parent);
  RW();
  if (TG(ino) != TG(parent)) return -18;
  int r = t_link(s_, RAW(ino), RAW(parent), name, n);
  if (!r && s->notify) {
    struct ns_attr a;
    uint32_t m = ns_getattr(s, ino, &a) ? 0 : a.mode;
    tell(s, 0x100, parent, name, n, ino, m, 0, 0);
    tell(s, 0x4, 0, NULL, 0, ino, m, 0, 0);
  }
  return r;
}
int ns_unlink(nstore *s, uint64_t parent, const char *name, size_t n, int dir, int whiteout) {
  ROUTE(parent);
  RW();
  uint32_t m = 0;
  int last = 0;
  uint64_t i = s->notify ? entry_of(s, parent, name, n, &m, &last) : 0;
  int r = t_unlink(s_, RAW(parent), name, n, dir, whiteout);
  if (!r && s->notify) tell(s, 0x200, parent, name, n, i, m, last, 0);
  return r;
}
int ns_rename(nstore *s, uint64_t p1, const char *n1, size_t l1, uint64_t p2, const char *n2, size_t l2, unsigned fl) {
  ROUTE(p1);
  RW();
  if (TG(p1) != TG(p2)) return -18;
  uint32_t m1 = 0, m2 = 0;
  int last1 = 0, last2 = 0;
  uint64_t i1 = s->notify ? entry_of(s, p1, n1, l1, &m1, &last1) : 0, i2 = s->notify ? entry_of(s, p2, n2, l2, &m2, &last2) : 0;
  int r = t_rename(s_, RAW(p1), n1, l1, RAW(p2), n2, l2, fl);
  if (r || !s->notify) return r;
  uint32_t c = 0;
  while (!c) arc4random_buf(&c, sizeof c);
  tell(s, 0x40, p1, n1, l1, i1, m1, 0, c);
  tell(s, 0x80, p2, n2, l2, i1, m1, 0, c);
  if (i2 && (fl & NS_EXCHANGE)) {
    uint32_t c2 = 0;
    while (!c2) arc4random_buf(&c2, sizeof c2);
    tell(s, 0x40, p2, n2, l2, i2, m2, 0, c2);
    tell(s, 0x80, p1, n1, l1, i2, m2, 0, c2);
  } else if (i2 && i2 != i1) tell(s, 0x200, 0, NULL, 0, i2, m2, last2, 0);  // (replaced: its name gone)
  return 0;
}
#define ATTRIB(call) do { int r_ = (call); if (!r_ && s->notify) tell(s, 0x4, 0, NULL, 0, ino, 0, 0, 0); return r_; } while (0)
int ns_chmod(nstore *s, uint64_t ino, uint32_t mode) { ROUTE(ino); RW(); ATTRIB(t_chmod(s_, RAW(ino), mode)); }
int ns_chown(nstore *s, uint64_t ino, uint32_t uid, uint32_t gid) { ROUTE(ino); RW(); ATTRIB(t_chown(s_, RAW(ino), uid, gid)); }
int ns_utimes(nstore *s, uint64_t ino, int64_t atime, int64_t mtime) { ROUTE(ino); RW(); ATTRIB(t_utimes(s_, RAW(ino), atime, mtime)); }
int ns_set_flags(nstore *s, uint64_t ino, uint32_t flags) { ROUTE(ino); RW(); return t_set_flags(s_, RAW(ino), flags); }
int ns_list(nstore *s, uint64_t dir, int whiteouts, struct ns_dent **out, int *count) {
  ROUTE(dir);
  int r = t_list(s_, RAW(dir), whiteouts, out, count);
  if (!r && tg_) for (int i = 0; i < *count; i++) (*out)[i].ino = TAG((*out)[i].ino);
  return r;
}
int64_t ns_getxattr(nstore *s, uint64_t ino, const char *name, void *out, size_t n) { ROUTE(ino); return t_getxattr(s_, RAW(ino), name, out, n); }
int ns_setxattr(nstore *s, uint64_t ino, const char *name, const void *v, size_t n, int flags) { ROUTE(ino); RW(); ATTRIB(t_setxattr(s_, RAW(ino), name, v, n, flags)); }
int ns_removexattr(nstore *s, uint64_t ino, const char *name) { ROUTE(ino); RW(); ATTRIB(t_removexattr(s_, RAW(ino), name)); }
int ns_xattr_change(nstore *s, uint64_t ino, const struct ns_xattr *seed, size_t nseed, uint32_t mark, int remove, const char *name, const void *v,
                    size_t n, int flags) {
  ROUTE(ino);
  RW();
  ATTRIB(t_xattr_change(s_, RAW(ino), seed, nseed, mark, remove, name, v, n, flags));
}
int64_t ns_listxattr(nstore *s, uint64_t ino, char *out, size_t n) { ROUTE(ino); return t_listxattr(s_, RAW(ino), out, n); }
int ns_whiteout(nstore *s, uint64_t parent, const char *name, size_t n) { ROUTE(parent); RW(); return t_whiteout(s_, RAW(parent), name, n); }
int ns_unwhite(nstore *s, uint64_t parent, const char *name, size_t n) { ROUTE(parent); RW(); return t_unwhite(s_, RAW(parent), name, n); }
int ns_drop_whiteouts(nstore *s, uint64_t dir) { ROUTE(dir); RW(); return t_drop_whiteouts(s_, RAW(dir)); }
// (a mounted store's inode: its path in the tree it is mounted in)
int ns_path(nstore *s, uint64_t ino, char *out, size_t n) {
  ROUTE(ino);
  if (!tg_) return t_path(s_, RAW(ino), out, n);
  char p[4096];
  int r = t_path(s_, RAW(ino), p, sizeof p);
  if (r < 0) return r;
  int k = snprintf(out, n, "%s%s", s_->prefix, strcmp(p, "/") ? p : "");
  return k < 0 || (size_t)k >= n ? -36 : k;
}
