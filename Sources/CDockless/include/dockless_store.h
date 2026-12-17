// A store (sys/store.c): a tree whose names, inodes and their Linux attributes are kept in SQLite
// (names.db), a regular file's contents (a FIFO's, a socket's host object) as a host file data/xx/<id>.
// Names are bytes, as Linux keeps them: case and Unicode forms apart, up to 255 bytes. Errors are
// negative Linux errnos.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nstore nstore;

// an inode as the store has it. Times in ns since the epoch; a regular file's size, blocks, mtime and
// atime are its host file's, its ctime the later of both
struct ns_attr {
  uint64_t ino;
  uint32_t mode, uid, gid, nlink, flags;
  uint64_t rdev;
  uint64_t parent;  // a directory's own
  uint64_t data;    // its host object's id (ns_data_path), 0 for none
  uint64_t size, blocks;
  int64_t ctime, mtime, atime;
};
#define NS_OPAQUE 1u  // flags: a directory that hides the image's of the same name (the overlay's)
#define NS_XATTRS 2u  // flags: the root, given the image's root's extended attributes (its own since)

// a directory's entry; ino 0 (and mode 0) a whiteout
struct ns_dent {
  char name[256];
  uint8_t len;
  uint64_t ino;
  uint32_t mode;
};

#define NS_NOREPLACE 1u  // renameat2's
#define NS_EXCHANGE 2u
#define NS_WHITEOUT 4u

#define NS_ROOT 1  // the root directory's inode

int ns_is_store(const char *dir);
int ns_open(const char *dir, int create, nstore **out);
void ns_close(nstore *s);

void ns_data_path(nstore *s, uint64_t id, char *out, size_t n);
int ns_data_new(nstore *s, uint64_t *id, char *out, size_t n);

int ns_lookup(nstore *s, uint64_t parent, const char *name, size_t n, uint64_t *ino);
int ns_getattr(nstore *s, uint64_t ino, struct ns_attr *a);
int64_t ns_readlink(nstore *s, uint64_t ino, char *out, size_t n);

int ns_make(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t rdev, uint64_t data,
            const char *target, size_t tl, uint64_t *ino);
// ns_make with the new inode's extended attributes (a copy-up's: the image entry's), set in the same transaction
struct ns_xattr { const char *name; const void *value; size_t size; };
int ns_make_x(nstore *s, uint64_t parent, const char *name, size_t n, uint32_t mode, uint32_t uid, uint32_t gid, uint64_t rdev, uint64_t data,
              const char *target, size_t tl, const struct ns_xattr *xa, size_t nxa, uint64_t *ino);
int ns_link(nstore *s, uint64_t ino, uint64_t parent, const char *name, size_t n);
int ns_unlink(nstore *s, uint64_t parent, const char *name, size_t n, int dir, int whiteout);
int ns_rename(nstore *s, uint64_t p1, const char *n1, size_t l1, uint64_t p2, const char *n2, size_t l2, unsigned fl);

int ns_chmod(nstore *s, uint64_t ino, uint32_t mode);
int ns_chown(nstore *s, uint64_t ino, uint32_t uid, uint32_t gid);
int ns_utimes(nstore *s, uint64_t ino, int64_t atime, int64_t mtime);
int ns_set_flags(nstore *s, uint64_t ino, uint32_t flags);

int ns_list(nstore *s, uint64_t dir, int whiteouts, struct ns_dent **out, int *count);  // *out: free()

int64_t ns_getxattr(nstore *s, uint64_t ino, const char *name, void *out, size_t n);
int ns_setxattr(nstore *s, uint64_t ino, const char *name, const void *v, size_t n, int flags);
int ns_removexattr(nstore *s, uint64_t ino, const char *name);
int64_t ns_listxattr(nstore *s, uint64_t ino, char *out, size_t n);
// ns_setxattr (remove 0) or ns_removexattr (1) of name (NULL: neither), in one transaction with what comes first
// while ino lacks flag mark (0: nothing): the attributes seed set on it and mark added (a failed change: neither)
int ns_xattr_change(nstore *s, uint64_t ino, const struct ns_xattr *seed, size_t nseed, uint32_t mark, int remove, const char *name, const void *v,
                    size_t n, int flags);

int ns_whiteout(nstore *s, uint64_t parent, const char *name, size_t n);
int ns_unwhite(nstore *s, uint64_t parent, const char *name, size_t n);
int ns_drop_whiteouts(nstore *s, uint64_t dir);
int ns_path(nstore *s, uint64_t ino, char *out, size_t n);
int ns_gc(nstore *s);

// another store mounted in s's tree at prefix (s owns it after): its inodes t << NS_TSHIFT | its own, s's
// calls on them its; t from 1 below NS_TREES. ns_tree: the store an inode is in (NULL: none)
#define NS_TSHIFT 40
#define NS_TREES 64
int ns_attach(nstore *s, int t, nstore *sub, const char *prefix, int ro);
nstore *ns_tree(nstore *s, uint64_t ino);

// what each change did, told to fn (set on the store a process calls; inotify's): Linux's IN_* in mask
// (IN_CREATE, IN_DELETE, IN_MOVED_FROM and IN_MOVED_TO in directory dir by name; IN_ATTRIB of ino), the
// entry's inode and mode, last when that was its last name (a directory's: always)
struct ns_event {
  uint32_t mask, cookie, mode;
  int last;
  uint64_t dir, ino;
  const char *name;
  size_t nl;
};
void ns_set_notify(nstore *s, void (*fn)(const struct ns_event *e));
// one name of inode ino: its directory, the name (NUL-ended); -ENOENT when it has none
int ns_parent(nstore *s, uint64_t ino, uint64_t *dir, char *name, size_t n);

#ifdef __cplusplus
}
#endif
