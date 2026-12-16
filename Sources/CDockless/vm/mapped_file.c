// A mapping outlives the guest descriptor. A Darwin fileport holds the open
// file description across close, rename and unlink. Borrow a host descriptor
// only while doing I/O, never reopen a path.
//
// Two Darwin rules shape the borrowing. Closing any descriptor of a file drops
// the process's POSIX record locks on it, so a file that may hold one keeps its
// borrowed descriptor until the last reference goes (as a duplicated descriptor
// did before). Its inode is marked before the lock is taken, once every
// borrowed descriptor that might be closed has been. And a full descriptor
// table must not fail a fault or lose a shared write, so one spare descriptor
// is set aside to make room for a moment, never for a kept descriptor.
#include "vm.h"

// Inodes that have had a record lock asked for: an open-addressed set, never shrunk.
static pthread_mutex_t files_lock = PTHREAD_MUTEX_INITIALIZER;
static struct inode { dev_t dev; ino_t ino; int used; } *locked;
static size_t nlocked, caplocked;
// Held shared from borrowing a descriptor that will be closed until closing it, and exclusive to mark an inode.
static pthread_rwlock_t borrows = PTHREAD_RWLOCK_INITIALIZER;

static pthread_mutex_t spare_lock = PTHREAD_MUTEX_INITIALIZER;
static int spare = -1;
static __thread int took_spare;  // the borrowed descriptor took the spare's slot; spare_lock held

static void spare_open(void) { spare = open("/dev/null", O_RDONLY | O_CLOEXEC); }

static size_t inode_slot(const struct inode *set, size_t cap, dev_t dev, ino_t ino) {
  size_t i = (size_t)((uint64_t)ino * 0x9E3779B97F4A7C15ull ^ (uint64_t)dev) & (cap - 1);
  while (set[i].used && (set[i].dev != dev || set[i].ino != ino)) i = (i + 1) & (cap - 1);
  return i;
}

static int file_locked(const mapped_file_t *file) {  // (files_lock held)
  return nlocked && locked[inode_slot(locked, caplocked, file->dev, file->ino)].used;
}

// Before a record lock is set through host fd h: no descriptor of its file is closed from then on.
// -1 when that cannot be promised (no memory): the lock is then refused.
int mapped_file_locked(int h) {
  struct stat st;
  if (fstat(h, &st)) return 0;  // (not a host file: fcntl will say)
  int r = -1;
  pthread_rwlock_wrlock(&borrows);
  pthread_mutex_lock(&files_lock);
  if (2 * (nlocked + 1) > caplocked) {  // (half full at most)
    size_t cap = caplocked ? 2 * caplocked : 64;
    struct inode *set = calloc(cap, sizeof *set);
    if (set) {
      for (size_t i = 0; i < caplocked; i++)
        if (locked[i].used) set[inode_slot(set, cap, locked[i].dev, locked[i].ino)] = locked[i];
      free(locked);
      locked = set;
      caplocked = cap;
    }
  }
  if (2 * (nlocked + 1) <= caplocked) {
    struct inode *e = &locked[inode_slot(locked, caplocked, st.st_dev, st.st_ino)];
    if (!e->used) *e = (struct inode){st.st_dev, st.st_ino, 1}, nlocked++;
    r = 0;
  } else if (nlocked && locked[inode_slot(locked, caplocked, st.st_dev, st.st_ino)].used) r = 0;
  pthread_mutex_unlock(&files_lock);
  pthread_rwlock_unlock(&borrows);
  return r;
}

int mapped_file_new(int fd, mapped_file_t **out) {
  mapped_file_t *file = calloc(1, sizeof *file);
  if (!file) return -ENOMEM;
  file->refs = 1;
  file->vfd = -1;
  file->kept = -1;
  if (fd >= VFD_BASE) {
    file->vfd = sys_fd_dup(fd);
    if (file->vfd < 0) { free(file); return -EBADF; }
  } else {
    struct stat st;
    if (fstat(fd, &st) || fileport_makeport(fd, &file->port)) {
      int err = sys_lerr(errno);
      free(file);
      return -err;
    }
    file->dev = st.st_dev;
    file->ino = st.st_ino;
    pthread_mutex_lock(&spare_lock);  // (a borrower holding the spare's slot gives it back first)
    if (spare < 0) spare_open();
    int none = spare < 0;
    pthread_mutex_unlock(&spare_lock);
    if (none) {  // no room to borrow in: refused before the mapping replaces anything
      mach_port_deallocate(mach_task_self(), file->port);
      free(file);
      return -EMFILE;
    }
  }
  *out = file;
  return 0;
}

mapped_file_t *mapped_file_get(mapped_file_t *file) {
  if (file) __atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
  return file;
}

void mapped_file_put(mapped_file_t *file) {
  if (!file || __atomic_sub_fetch(&file->refs, 1, __ATOMIC_ACQ_REL)) return;
  if (file->vfd >= 0) sys_fd_close(file->vfd);
  else {
    if (file->kept >= 0) close(file->kept);
    mach_port_deallocate(mach_task_self(), file->port);
  }
  free(file);
}

// A descriptor to be closed, made in the spare's slot when the table is full (spare_lock then held
// until mapped_file_close).
// Another thread can take a freed slot first (a borrower that gives it back soon), so this tries again
// for a while before failing.
static int borrow_fd(mapped_file_t *file) {
  int fd = fileport_makefd(file->port);
  if (fd >= 0 || (errno != EMFILE && errno != ENFILE)) return fd;
  for (int tries = 0;; tries++) {
    pthread_mutex_lock(&spare_lock);
    if (spare >= 0) {
      close(spare);
      spare = -1;
    }
    fd = fileport_makefd(file->port);
    if (fd >= 0) {
      took_spare = 1;
      return fd;
    }
    int err = errno;
    spare_open();
    pthread_mutex_unlock(&spare_lock);
    if ((err != EMFILE && err != ENFILE) || tries == 1000) {
      errno = err;
      return -1;
    }
    usleep(100);
  }
}

int mapped_file_open(mapped_file_t *file) {
  if (file->vfd >= 0) return file->vfd;
  pthread_rwlock_rdlock(&borrows);
  pthread_mutex_lock(&files_lock);
  if (file->kept < 0 && file_locked(file)) {
    int fd = fileport_makefd(file->port);  // (never the spare's slot: a kept one would hold it for good)
    if (fd >= 0) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      file->kept = fd;
    }
  }
  int kept = file->kept;
  pthread_mutex_unlock(&files_lock);
  if (kept >= 0) {
    pthread_rwlock_unlock(&borrows);
    return kept;
  }
  // (a full table and a locked file: borrowed and closed after all, the lock lost rather than the fault)
  int fd = borrow_fd(file);
  if (fd < 0) pthread_rwlock_unlock(&borrows);
  return fd;
}

void mapped_file_close(mapped_file_t *file, int fd) {
  if (file->vfd >= 0 || fd == file->kept) return;
  close(fd);
  if (took_spare) {
    took_spare = 0;
    spare_open();
    pthread_mutex_unlock(&spare_lock);
  }
  pthread_rwlock_unlock(&borrows);
}

// The guest path for /proc's maps, never through the spare: a locked file's descriptor is kept, as a
// read's would be, and with the table full the path is left empty
void mapped_file_guest(mapped_file_t *file, char *out, size_t n) {
  out[0] = 0;
  if (file->vfd >= 0) {
    sys_fd_guest(file->vfd, out, n);
    return;
  }
  pthread_rwlock_rdlock(&borrows);
  pthread_mutex_lock(&files_lock);
  int fd = file->kept, borrowed = 0;
  if (fd < 0 && (fd = fileport_makefd(file->port)) >= 0) {
    if (file_locked(file)) fcntl(fd, F_SETFD, FD_CLOEXEC), file->kept = fd;
    else borrowed = 1;
  }
  pthread_mutex_unlock(&files_lock);
  if (fd >= 0 && fd < VFD_BASE) sys_fd_guest(fd, out, n);  // (a host fd at VFD_BASE or above would read as a virtual one)
  if (borrowed) close(fd);
  pthread_rwlock_unlock(&borrows);
}

// Short reads go on from where they stopped, so a batch of pages never keeps zeros the file has.
// A borrowed descriptor is a host one even at VFD_BASE and above.
ssize_t mapped_file_read(mapped_file_t *file, void *buf, size_t size, off_t offset) {
  int fd = mapped_file_open(file);
  if (fd < 0) return -1;
  size_t done = 0;
  int err = 0;
  while (done < size) {
    char *at = (char *)buf + done;
    off_t where = offset + (off_t)done;
    ssize_t got = file->vfd >= 0 ? sys_fd_pread(fd, at, size - done, where) : pread(fd, at, size - done, where);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) { err = errno; break; }
    if (!got) break;  // (end of file: the rest stays zero)
    done += (size_t)got;
  }
  mapped_file_close(file, fd);
  if (err) { errno = err; return -1; }
  return (ssize_t)done;
}
