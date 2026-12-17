// A mapping outlives the guest descriptor. A Darwin fileport holds the open
// file description across close, rename and unlink. Borrow a host descriptor
// only while doing I/O, never reopen a path.
//
// Closing a borrowed descriptor would drop the process's POSIX record locks on
// the file, but a guest's are the engine's (vm/reclock.c), seen by the host as
// open-file-description locks, which no other descriptor's close touches. A
// full descriptor table must not fail a fault or lose a shared write, so one
// spare descriptor is set aside to make room for a moment.
#include "vm.h"

static pthread_mutex_t spare_lock = PTHREAD_MUTEX_INITIALIZER;
static int spare = -1;
static __thread int took_spare;  // the borrowed descriptor took the spare's slot; spare_lock held

static void spare_open(void) { spare = open("/dev/null", O_RDONLY | O_CLOEXEC); }

int mapped_file_new(int fd, mapped_file_t **out) {
  mapped_file_t *file = calloc(1, sizeof *file);
  if (!file) return -ENOMEM;
  file->refs = 1;
  file->vfd = -1;
  struct stat st;
  if (!sys_fd_fstat(fd, &st)) { file->dev = (uint64_t)st.st_dev; file->ino = st.st_ino; }
  if (fd >= VFD_BASE) {
    file->vfd = sys_fd_dup(fd);
    if (file->vfd < 0) { free(file); return -EBADF; }
  } else {
    if (fileport_makeport(fd, &file->port)) {
      int err = sys_lerr(errno);
      free(file);
      return -err;
    }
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
  else mach_port_deallocate(mach_task_self(), file->port);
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
  return borrow_fd(file);
}

void mapped_file_close(mapped_file_t *file, int fd) {
  if (file->vfd >= 0) return;
  close(fd);
  if (took_spare) {
    took_spare = 0;
    spare_open();
    pthread_mutex_unlock(&spare_lock);
  }
}

// The guest path for /proc's maps, never through the spare: with the table full the path is left empty
void mapped_file_guest(mapped_file_t *file, char *out, size_t n) {
  out[0] = 0;
  if (file->vfd >= 0) {
    sys_fd_guest(file->vfd, out, n);
    return;
  }
  int fd = fileport_makefd(file->port);
  if (fd < 0) return;
  if (fd < VFD_BASE) sys_fd_guest(fd, out, n);  // (a host fd at VFD_BASE or above would read as a virtual one)
  close(fd);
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
