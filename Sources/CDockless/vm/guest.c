// Host accesses to a task's memory. A translation lasts to the end of the page or until the mm
// is unlocked, whichever comes first. Only a pin can carry a frame across a blocking host call.
#include "vm.h"

// A small software TLB of leaf tables. Tables, unlike frames, stay put until mm_put. Check the
// actual PTE on every hit, so unmap, mprotect and fork need no cross-thread cache invalidation.
// The serial distinguishes recycled mm addresses and root frames, even after ASID reuse.
static __thread struct { uint64_t serial, region; uint64_t *table; } leaves[8];

static uint64_t *guest_pte(mm_t *m, uint64_t va) {
  uint64_t region = va >> 21;
  unsigned slot = region & 7, index = (va >> 12) & 511;
  if (leaves[slot].serial == m->serial && leaves[slot].region == region) return leaves[slot].table + index;
  uint64_t *e = pte_walk(m, m->root, va, 0);
  if (e) {
    leaves[slot].serial = m->serial;
    leaves[slot].region = region;
    leaves[slot].table = e - index;
  }
  return e;
}

// With m->lock held. A present read-only entry may be writable after breaking COW. An invalid
// entry can hold a frame (PROT_NONE), but only the fault path may make it accessible.
uint64_t guest_pa_locked(mm_t *m, uint64_t va, int write) {
  if (va >= mm_limit(m)) return 0;
  uint64_t *e = guest_pte(m, va);
  if (!e || !(*e & PTE_VALID) || (write && (*e & (PTE_AP_RO | PTE_COW)))) {
    if (fault_in_locked(m, va, write)) return 0;
    if (!e) e = guest_pte(m, va);
    if (!e || !(*e & PTE_VALID) || (write && (*e & (PTE_AP_RO | PTE_COW)))) return 0;
  }
  return (*e & PTE_ADDR) + (va & (PG - 1));
}

void *guest_ptr_locked(mm_t *m, uint64_t va, int write) {
  uint64_t pa = guest_pa_locked(m, va, write);
  return pa ? pa_host(pa) : NULL;
}

// No caller can assume that two adjacent guest pages are adjacent in RAM. With buf NULL this
// checks access only. In particular a successful check does not keep a range mapped.
static int guest_copy(mm_t *m, uint64_t va, void *buf, size_t n, int write) {
  if (!n) return 0;
  // i386 widens syscall structures into per-thread scratch space. These addresses
  // are internal to the ABI adapter and cannot occur in a 32-bit guest pointer.
  if (va >= I386_ARGS && m->x86 == X86_32) {
    void *h = i386_buffer(va, n);
    if (!h) return -EFAULT;
    if (buf) {
      if (write) memcpy(h, buf, n);
      else memcpy(buf, h, n);
    }
    return 0;
  }
  if (!va || !mm_range_ok(m, va, n)) return -EFAULT;
  int r = 0;
  pthread_mutex_lock(&m->lock);
  for (size_t k = 0; k < n;) {
    uint64_t p = va + k;
    size_t len = PG - (p & (PG - 1));
    if (len > n - k) len = n - k;
    void *h = guest_ptr_locked(m, p, write);
    if (!h) { r = -EFAULT; break; }
    if (buf) {
      if (write) memcpy(h, (char *)buf + k, len);
      else memcpy((char *)buf + k, h, len);
    }
    k += len;
  }
  pthread_mutex_unlock(&m->lock);
  return r;
}
int user_read(mm_t *m, uint64_t va, void *out, size_t n) { return guest_copy(m, va, out, n, 0); }
int user_write(mm_t *m, uint64_t va, const void *in, size_t n) { return guest_copy(m, va, (void *)in, n, 1); }
int user_rw(mm_t *m, uint64_t va, uint64_t len, int write) { return va ? guest_copy(m, va, NULL, len, write) : -EFAULT; }
int user_ok(mm_t *m, uint64_t va, uint64_t len) { return user_rw(m, va, len, 1); }

// Stop at the first NUL, including one at the last accessible byte. Use the same load for the
// byte tested and the byte copied: another guest thread can change a string while it is read.
int user_str(mm_t *m, uint64_t va, char *buf, size_t n) {
  if (!va || va >= mm_limit(m)) return -EFAULT;
  int r = -36;  // Linux ENAMETOOLONG
  pthread_mutex_lock(&m->lock);
  for (size_t k = 0; k < n;) {
    uint64_t p = va + k;
    const char *h = guest_ptr_locked(m, p, 0);
    if (!h) { r = -EFAULT; break; }
    size_t len = PG - (p & (PG - 1));
    if (len > n - k) len = n - k;
    for (size_t i = 0; i < len; i++) if (!(buf[k++] = h[i])) { r = 0; goto out; }
  }
out:
  pthread_mutex_unlock(&m->lock);
  return r;
}

int copy_from_guest(uint64_t va, void *dst, size_t n) {
  if (dkl_mm) return user_read(dkl_mm, va, dst, n);
  if (n && !va) return -EFAULT;
  if (n) memcpy(dst, (const void *)va, n);
  return 0;
}
int copy_to_guest(uint64_t va, const void *src, size_t n) {
  if (dkl_mm) return user_write(dkl_mm, va, src, n);
  if (n && !va) return -EFAULT;
  if (n) memcpy((void *)va, src, n);
  return 0;
}
int guest_str(uint64_t va, char *dst, size_t n) {
  if (dkl_mm) return user_str(dkl_mm, va, dst, n);
  if (!va) return -EFAULT;
  size_t len = strnlen((const char *)va, n);
  memcpy(dst, (const void *)va, len == n ? n : len + 1);
  return len == n ? -36 : 0;
}
int guest_writable(uint64_t va, size_t n) {
  return !n ? 0 : dkl_mm ? user_ok(dkl_mm, va, n) : va ? 0 : -EFAULT;
}

// Grow a vector out of its inline storage. The previous version stays valid on failure.
static void *grow(void *p, void *local, int *cap, size_t width) {
  size_t bytes = (size_t)*cap * width;
  void *more = realloc(p == local ? NULL : p, bytes * 2);
  if (!more) return NULL;
  if (p == local) memcpy(more, p, bytes);
  *cap *= 2;
  return more;
}

// m->lock covers translation through pin acquisition. A GPU blob can replace the storage at
// a fixed IPA on release, so holding just the chunk would not suffice.
static int pin_frame(guest_io_t *io, mm_t *m, uint64_t va, uint64_t pa) {
  if (is_lay(pa)) return 0;  // immutable, mapped for the life of the VM
  pa = CH_TRUNC(pa);
  if (io->npins && io->pins[io->npins - 1].pa == pa) return 0;
  if (io->npins == io->cap_pins) {
    guest_pin_t *more = grow(io->pins, io->local, &io->cap_pins, sizeof *more);
    if (!more) return -ENOMEM;
    io->pins = more;
  }
  sobj_t *blob = NULL;
  if (m->blobs) {
    vma_t *v = vma_find(m, va);
    if (v && v->obj && v->obj->release) { blob = v->obj; sobj_get(blob); }
  }
  __atomic_add_fetch(refs(pa), CHUNK_PIN, __ATOMIC_SEQ_CST);
  io->pins[io->npins++] = (guest_pin_t){pa, blob};
  return 0;
}

static int append_io(guest_io_t *io, void *h, size_t len) {
  struct iovec *last = io->n ? &io->iov[io->n - 1] : NULL;
  if (last && (uint8_t *)last->iov_base + last->iov_len == h) last->iov_len += len;
  else {
    if (io->n == io->cap) {
      struct iovec *more = grow(io->iov, io->small, &io->cap, sizeof *more);
      if (!more) return -ENOMEM;
      io->iov = more;
    }
    io->iov[io->n++] = (struct iovec){h, len};
  }
  io->size += len;
  return 0;
}

// A single Darwin call even if there are too many runs of frames. On a receive scatter only
// bytes actually returned, and to the original pins even if the application unmapped the buffer.
static void transfer(guest_io_t *io, uint8_t *p, size_t n) {
  for (int k = 0; k < io->n && n; k++) {
    struct iovec *v = &io->iov[k];
    size_t len = v->iov_len < n ? v->iov_len : n;
    if (io->write) memcpy(v->iov_base, p, len);
    else memcpy(p, v->iov_base, len);
    p += len;
    n -= len;
  }
}
// For emulated devices that consume or produce a small fixed record.
void guest_io_copy(guest_io_t *io, void *buf, size_t n) {
  if (n > io->size) n = io->size;
  if (!n) return;
  if (!io->flat.iov_base) transfer(io, buf, n);
  else if (io->write) memcpy(io->flat.iov_base, buf, n);
  else memcpy(buf, io->flat.iov_base, n);
}
int guest_io_flatten(guest_io_t *io) {
  if (io->flat.iov_base || !io->size) return 0;
  io->flat = (struct iovec){malloc(io->size), io->size};
  if (!io->flat.iov_base) return -ENOMEM;
  if (!io->write) transfer(io, io->flat.iov_base, io->size);
  return 0;
}

// A flattened receive's bytes to the guest now, before anything written after them (recvmsg's control messages,
// which Linux writes after the payload, so a buffer given to both ends with the control's bytes)
void guest_io_deliver(guest_io_t *io, int64_t result) {
  if (!io->iov || !io->flat.iov_base) return;
  if (io->write && result > 0) transfer(io, io->flat.iov_base, (size_t)result);  // bounded by the iovecs even with MSG_TRUNC
  free(io->flat.iov_base);
  io->flat = (struct iovec){0};
}

void guest_io_done(guest_io_t *io, int64_t result) {
  if (!io->iov) return;
  guest_io_deliver(io, result);
  while (io->npins) {
    guest_pin_t p = io->pins[--io->npins];
    chunk_unpin(p.pa);
    if (p.blob) sobj_put(p.blob);
  }
  if (io->pins != io->local) free(io->pins);
  if (io->iov != io->small) free(io->iov);
  io->iov = NULL;
}

// Don't populate a huge reservation just to read a short file. Allow a page of growth and
// leave character devices such as /dev/zero uncapped. A pipe or socket holds less than 16 MiB.
// whether a read at at (-1: the position) is at the end of an image's or a regular file: a pipe's or socket's end
// is not known without reading
static int at_end(int fd, int64_t at) {
  int64_t left = vfd_left(fd, at);
  if (left >= 0) return !left;
  struct stat st;
  if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) return 0;
  int64_t pos = at >= 0 ? at : lseek(fd, 0, SEEK_CUR);
  return pos >= 0 && pos >= st.st_size;
}
static uint64_t read_limit(int fd, int64_t at, uint64_t want) {
  int64_t left = vfd_left(fd, at);
  struct stat st;
  if (left < 0 && !fstat(fd, &st)) {
    if (S_ISREG(st.st_mode)) {
      int64_t pos = at >= 0 ? at : lseek(fd, 0, SEEK_CUR);
      left = pos >= 0 && st.st_size > pos ? st.st_size - pos : 0;
    } else if (S_ISCHR(st.st_mode) && !isatty(fd)) return want;
  }
  if (left < 0) return 16ull << 20;
  return (uint64_t)left + PG < want ? (uint64_t)left + PG : want;
}

// Extend a translation to the end of this chunk only while the next PTE is present,
// contiguous and accessible. A chunk fits in one leaf table. Stop at any change and
// let guest_pa_locked fault the next page, including a COW page on a receive.
static size_t io_span(mm_t *m, uint64_t va, uint64_t pa, size_t left, int write) {
  size_t n = PG - (va & (PG - 1));
  if (n >= left) return left;
  if ((va ^ pa) & (CH - 1)) return n;  // skew page
  size_t end = CH - (va & (CH - 1));
  if (n == end) return n;
  uint64_t *e = guest_pte(m, va);
  uint64_t check = PTE_VALID | PTE_ADDR | (write ? PTE_AP_RO | PTE_COW : 0);
  while (n < end && n < left && (*++e & check) == ((pa + n) | PTE_VALID)) n += PG;
  return n < left ? n : left;
}

// addr and len describe bytes or an array of Linux iovecs. write means Darwin writes to the
// guest. Every successful call and every error has the same cleanup, guest_io_done.
int guest_io_build(guest_io_t *io, mm_t *m, uint64_t addr, uint64_t len, int vector, int write, int fd, int64_t at) {
  io->iov = io->small;
  io->pins = io->local;
  io->flat = (struct iovec){0};
  io->n = io->npins = 0;
  io->size = 0;
  io->cap = sizeof io->small / sizeof *io->small;
  io->cap_pins = sizeof io->local / sizeof *io->local;
  io->write = write;
  if (vector && len > 1024) return -EINVAL;
  int n = vector ? (int)len : 1;
  struct { uint64_t base, len; } v[n ? n : 1];  // at most 16 KB, just 16 bytes on a scalar call
  if (!vector) { v[0].base = addr; v[0].len = len; }
  else if (n) {
    if (!addr) return -EFAULT;
    if (m) { if (user_read(m, addr, v, n * sizeof *v)) return -EFAULT; }
    else memcpy(v, (const void *)addr, n * sizeof *v);  // sys-only tests have native buffers
  }
  uint64_t total = 0;
  for (int k = 0; k < n; k++) {
    if (v[k].len > (uint64_t)INT64_MAX - total) return -EINVAL;
    total += v[k].len;
  }
  // Every buffer must lie in the address space before any byte moves, as Linux's access_ok; a hole inside it
  // faults only when reached
  for (int k = 0; m && k < n; k++)
    if (v[k].len && !mm_range_ok(m, v[k].base, v[k].len)) return -EFAULT;
  if (!total) {  // a zero-length datagram still needs a send or receive
    io->iov[0] = (struct iovec){NULL, 0};
    io->n = 1;
    return 0;
  }
  uint64_t want = total < 0x7ffff000ull ? total : 0x7ffff000ull;
  if (write && want > (64ull << 20)) want = read_limit(fd, at, want);
  if (!write && want < total && sys_record_socket(fd)) return -90;  // EMSGSIZE
  int err = 0;
  if (m) pthread_mutex_lock(&m->lock);
  for (int k = 0; k < n && io->size < want && !err; k++) {
    uint64_t p = v[k].base;
    uint64_t left = v[k].len < want - io->size ? v[k].len : want - io->size;
    if (!left) continue;
    if (!m) { err = append_io(io, (void *)p, left); continue; }
    if (!p) { err = -EFAULT; break; }
    while (left) {
      uint64_t pa = guest_pa_locked(m, p, write);
      if (!pa) { err = -EFAULT; break; }
      size_t part = io_span(m, p, pa, left, write);
      if ((err = pin_frame(io, m, p, pa)) || (err = append_io(io, pa_host(pa), part))) break;
      p += part;
      left -= part;
    }
  }
  if (m) pthread_mutex_unlock(&m->lock);
  // A byte stream may stop at a hole. Never send a prefix as a complete record, or consume a
  // datagram with a shortened destination. Reserve space for SEQPACKET's framing iovec.
  // Nothing mapped at the start: still EOF's 0 where the end can be seen without consuming anything
  if (err == -EFAULT && !io->size && write && at_end(fd, at)) {
    io->iov[0] = (struct iovec){NULL, 0};
    io->n = 1;
    return 0;
  }
  if (err && (err != -EFAULT || !io->size || sys_record_socket(fd))) return err;
  if (m && (io->n > IOV_MAX || (io->n == IOV_MAX && sys_record_socket(fd)))) return guest_io_flatten(io);
  return 0;
}
