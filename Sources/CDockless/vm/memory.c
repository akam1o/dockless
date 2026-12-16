// Guest physical memory (16 KB chunks of one host region, reference counted), stage-1 page tables,
// shared objects (MAP_SHARED files, shared anonymous memory, SysV segments) and the host window each
// address space is mirrored at.
#include "vm.h"
#include <dockless_testing.h>

__thread struct mm *dkl_mm;  // the address space this thread's system calls work on

// Every errno a guest sees here is Linux's number: the few that differ from Darwin's are spelled out
// (EAGAIN 11, ELOOP 40, ENOSYS 38); the rest (EINVAL, EFAULT, ENOMEM, ...) coincide.

uint8_t *ram = 0;
static uint64_t ram_next = CH;  // chunk 0 stays unused
static uint64_t *free_chunks;
static size_t nfree, cap_free;
uint32_t *chunk_refs = 0;  // address spaces mapping each chunk
static pthread_mutex_t ram_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t dkl_test_chunks_in_use(void) {
  pthread_mutex_lock(&ram_lock);
  uint64_t used = ram_next / CH - 1 - nfree;
  pthread_mutex_unlock(&ram_lock);
  return used;
}
uint64_t chunk_alloc(void) {
  uint64_t pa = chunk_try_alloc();
  if (!pa) DIE("guest memory exhausted");
  return pa;
}
uint64_t chunk_try_alloc(void) {
  pthread_mutex_lock(&ram_lock);
  uint64_t pa;
  if (nfree) pa = free_chunks[--nfree];
  else {
    if (ram_next + CH > RAM_SIZE) { pthread_mutex_unlock(&ram_lock); return 0; }
    pa = RAM_IPA + ram_next;
    ram_next += CH;
  }
  pthread_mutex_unlock(&ram_lock);
  memset(pa_host(pa), 0, CH);
  *refs(pa) = 1;
  return pa;
}
void chunk_put(uint64_t pa) {
  if (is_lay(pa)) return;  // (a layer's: counted by no one, never freed)
  if (__atomic_sub_fetch(refs(pa), 1, __ATOMIC_SEQ_CST)) return;
  madvise(pa_host(pa), CH, MADV_FREE_REUSABLE);
  pthread_mutex_lock(&ram_lock);
  if (nfree == cap_free) { cap_free = cap_free ? cap_free * 2 : 4096; free_chunks = realloc(free_chunks, cap_free * 8); }
  free_chunks[nfree++] = pa;
  pthread_mutex_unlock(&ram_lock);
}

// Layers in guest memory (vm.h): each data file mapped once, whole, read-only, at the next free place
// of the region, and given to the VM there. A private mapping, not a shared one: Hypervisor.framework
// refuses a read-only shared mapping of a file, and with no write allowed the pages stay the page
// cache's all the same.
uint8_t *lay = 0;
uint32_t lay_refs = 1u << 30;
uint64_t st_lay = 0, st_fread = 0;
static struct { uint64_t dev, ino, ipa, len; } lays[256];
static int nlays;
static uint64_t lay_next;
static pthread_mutex_t lay_lock = PTHREAD_MUTEX_INITIALIZER;
// the guest physical address of the data file fd at its offset 0, mapped if it was not, and in *len
// how much of it is mapped (its size, to a whole chunk: past its end, zeros); 0 when it cannot be (no
// room left, too many)
uint64_t lay_ipa(int fd, uint64_t *len_out) {
  struct stat st;
  if (fstat(fd, &st)) return 0;
  pthread_mutex_lock(&lay_lock);
  uint64_t r = 0;
  for (int k = 0; k < nlays && !r; k++) if (lays[k].dev == (uint64_t)st.st_dev && lays[k].ino == st.st_ino) { r = lays[k].ipa; *len_out = lays[k].len; }
  if (r || nlays == (int)(sizeof lays / sizeof *lays)) goto out;
  uint64_t len = ((uint64_t)st.st_size + CH - 1) & ~(CH - 1);
  if (!len || len > LAY_SIZE - lay_next) goto out;
  if (!lay) {
    void *w = mmap(NULL, LAY_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (w == MAP_FAILED) goto out;
    lay = w;
  }
  void *p = mmap(lay + lay_next, len, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
  if (p == MAP_FAILED) goto out;
  if (vcpu_vm_map_layer(p, LAY_IPA + lay_next, len)) {
    mmap(p, len, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
    goto out;
  }
  r = LAY_IPA + lay_next;
  lays[nlays].dev = (uint64_t)st.st_dev; lays[nlays].ino = st.st_ino; lays[nlays].ipa = r; lays[nlays].len = len; nlays++;
  *len_out = len;
  lay_next += len;
out:
  pthread_mutex_unlock(&lay_lock);
  return r;
}

// split in four, handed out from a per-table-allocator pool
static sobj_t *sobjs;
static pthread_mutex_t sobj_lock = PTHREAD_MUTEX_INITIALIZER;
int nfile_sobjs = 0;  // objects of files: while there are none, reads and writes skip the coherence step

sobj_t *sobj_file(int fd, uint64_t phase) {
  struct stat st;
  if (sys_fd_fstat(fd, &st)) return NULL;
  pthread_mutex_lock(&sobj_lock);
  sobj_t *o;
  for (o = sobjs; o; o = o->next) if (o->ino && o->dev == (uint64_t)st.st_dev && o->ino == st.st_ino) break;  // (any phase: one a file)
  if (o) {
    sobj_get(o);
    // writeback needs a writable fd: a read-only one that made the object gives way to one that can
    int acc = sys_fd_getfl(fd) & O_ACCMODE, have = o->fd >= 0 ? sys_fd_getfl(o->fd) & O_ACCMODE : -1;
    if (acc != O_RDONLY && have == O_RDONLY && o->fd_old < 0) { int d = sys_fd_dup(fd); if (d >= 0) { o->fd_old = o->fd; __atomic_store_n(&o->fd, d, __ATOMIC_RELEASE); } }
  } else { o = calloc(1, sizeof *o); o->refs = 1; o->dev = st.st_dev; o->ino = st.st_ino; o->fd = sys_fd_dup(fd); o->fd_old = -1; o->phase = phase; o->next = sobjs; sobjs = o; __atomic_add_fetch(&nfile_sobjs, 1, __ATOMIC_RELAXED); }
  pthread_mutex_unlock(&sobj_lock);
  return o;
}
int64_t sobj_phase(int fd) {
  struct stat st;
  if (sys_fd_fstat(fd, &st)) return -1;
  int64_t r = -1;
  pthread_mutex_lock(&sobj_lock);
  for (sobj_t *o = sobjs; o; o = o->next) if (o->ino && o->dev == (uint64_t)st.st_dev && o->ino == st.st_ino) { r = (int64_t)o->phase; break; }
  pthread_mutex_unlock(&sobj_lock);
  return r;
}
sobj_t *sobj_anon(void) {
  sobj_t *o = sobj_try_anon();
  if (!o) DIE("shared object allocation failed");
  return o;
}
sobj_t *sobj_try_anon(void) {
  sobj_t *o = calloc(1, sizeof *o);
  if (!o) return NULL;
  o->refs = 1; o->fd = -1; o->fd_old = -1;
  pthread_mutex_lock(&sobj_lock); o->next = sobjs; sobjs = o; pthread_mutex_unlock(&sobj_lock);
  return o;
}
void sobj_get(sobj_t *o) { if (o) __atomic_add_fetch(&o->refs, 1, __ATOMIC_SEQ_CST); }
// The caller keeps o alive through release, but its last reference may be gone.
int sobj_tryget(sobj_t *o) {
  pthread_mutex_lock(&sobj_lock);
  int live = __atomic_load_n(&o->refs, __ATOMIC_SEQ_CST) != 0;
  if (live) sobj_get(o);
  pthread_mutex_unlock(&sobj_lock);
  return live;
}
void sobj_put(sobj_t *o) {
  if (!o) return;
  pthread_mutex_lock(&sobj_lock);
  if (__atomic_sub_fetch(&o->refs, 1, __ATOMIC_SEQ_CST)) { pthread_mutex_unlock(&sobj_lock); return; }
  for (sobj_t **pp = &sobjs; *pp; pp = &(*pp)->next) if (*pp == o) { *pp = o->next; break; }
  if (o->ino) __atomic_sub_fetch(&nfile_sobjs, 1, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&sobj_lock);
  if (o->release) { o->release(o); free(o->chunks); free(o); return; }
  for (size_t k = 0; k < o->nchunks; k++) if (o->chunks[k]) chunk_put(o->chunks[k]);
  if (o->fd >= 0) sys_fd_close(o->fd);
  if (o->fd_old >= 0) sys_fd_close(o->fd_old);
  free(o->chunks);
  free(o);
}
// the object's chunk at index i (its own reference stays with the object)
uint64_t sobj_chunk(sobj_t *o, size_t i) {
  pthread_mutex_lock(&sobj_lock);
  if (i >= o->nchunks) {
    size_t n = i + 16;
    o->chunks = realloc(o->chunks, n * 8);
    memset(o->chunks + o->nchunks, 0, (n - o->nchunks) * 8);
    o->nchunks = n;
  }
  if (!o->chunks[i]) {
    uint64_t pa = chunk_alloc();
    int64_t at = sobj_base(o) + (int64_t)(i * CH), skip = at < 0 ? -at : 0;  // (chunk 0 of a phase: from the file's start)
    if (o->fd >= 0 && sys_fd_pread(o->fd, (uint8_t *)pa_host(pa) + skip, CH - skip, (off_t)(at + skip)) < 0) {}
    o->chunks[i] = pa;
  }
  uint64_t pa = o->chunks[i];
  pthread_mutex_unlock(&sobj_lock);
  return pa;
}
// A file mapped MAP_SHARED lives in its object's chunks, which reach the file on msync and munmap.
// For read and write to agree with the mappings meanwhile, as one page cache makes them on Linux, the
// object's present chunks are what a read of those bytes returns, and a write lands in them as well
// as in the file. fileoff..+len from src for a write, into guest memory at va for a read.
// n bytes between guest memory at va and buf, a page at a time (a skew area's page: its frame's, vm_gh)
static void guest_copy(uint64_t va, uint8_t *buf, uint64_t n) {
  mm_t *m = dkl_mm;
  for (uint64_t k = 0; k < n;) {
    uint64_t p = va + k, c = PG - (p & (PG - 1));
    if (c > n - k) c = n - k;
    uint8_t *h = (uint8_t *)(m ? vm_gh(m, p) : p);
    memcpy(h, buf + k, c);
    k += c;
  }
}
void sobj_io(int hfd, uint64_t fileoff, uint64_t va, uint64_t len, const uint8_t *src) {
  struct stat st;
  if (!len || sys_fd_fstat(hfd, &st)) return;
  pthread_mutex_lock(&sobj_lock);
  // the file's object (one a file): a write lands in its chunks, a read takes them where they are
  for (sobj_t *o = sobjs; o; o = o->next) {
    if (!o->ino || o->dev != (uint64_t)st.st_dev || o->ino != st.st_ino) continue;
    for (uint64_t done = 0; done < len;) {
      uint64_t rel = fileoff + done - (uint64_t)sobj_base(o);  // (the object's offset: every file offset has one)
      uint64_t i = rel / CH, in = rel % CH, n = CH - in < len - done ? CH - in : len - done;
      if (i < o->nchunks && o->chunks[i]) {
        uint8_t *c = (uint8_t *)pa_host(o->chunks[i]) + in;
        if (src) memcpy(c, src + done, n); else guest_copy(va + done, c, n);
      }
      done += n;
    }
    if (!src) break;
  }
  pthread_mutex_unlock(&sobj_lock);
}
// for calls that move file bytes in the host kernel (copy_file_range, sendfile): the bytes about to
// be read, written from the object's chunks to the file first; the bytes written, read back into
// them after. Only those ranges, so nothing else of the file is touched.
void sobj_sync(int hfd, uint64_t off, uint64_t len, int reload) {
  struct stat st;
  if (hfd < 0 || !len || sys_fd_fstat(hfd, &st) || !S_ISREG(st.st_mode)) return;
  pthread_mutex_lock(&sobj_lock);
  for (sobj_t *o = sobjs; o; o = o->next) {
    if (!o->ino || o->dev != (uint64_t)st.st_dev || o->ino != st.st_ino || !o->nchunks) continue;  // (none yet: nothing)
    uint64_t base = (uint64_t)sobj_base(o);  // (0, or the phase's 16 KB before it: offsets from it, unsigned, wrap back)
    uint64_t end = off + len, lim = base + (uint64_t)o->nchunks * CH;  // nothing past the object's chunks to do
    if (end > lim) end = lim;
    for (uint64_t at = off; at < end;) {
      uint64_t i = (at - base) / CH, in = (at - base) % CH, n = CH - in < end - at ? CH - in : end - at;
      if (o->chunks[i]) {
        uint8_t *c = (uint8_t *)pa_host(o->chunks[i]) + in;
        if (reload) { ssize_t got = sys_fd_pread(o->fd, c, n, (off_t)at); if (got >= 0 && (uint64_t)got < n) memset(c + got, 0, n - got); }
        else if (at < (uint64_t)st.st_size && pwrite(o->fd, c, at + n > (uint64_t)st.st_size ? st.st_size - at : n, (off_t)at) < 0) {}
      }
      at += n;
    }
  }
  pthread_mutex_unlock(&sobj_lock);
}

// ftruncate to size: what the objects hold past it reads as zero (as a file extended again does)
void sobj_truncate_st(const struct stat *stp, uint64_t size) {
  struct stat st = *stp;
  pthread_mutex_lock(&sobj_lock);
  for (sobj_t *o = sobjs; o; o = o->next) {
    if (!o->ino || o->dev != (uint64_t)st.st_dev || o->ino != st.st_ino) continue;
    uint64_t rel = size - (uint64_t)sobj_base(o);  // (the object's own offsets)
    for (size_t i = rel / CH; i < o->nchunks; i++) {
      if (!o->chunks[i]) continue;
      uint64_t from = i == rel / CH ? rel % CH : 0;
      memset((uint8_t *)pa_host(o->chunks[i]) + from, 0, CH - from);
    }
  }
  pthread_mutex_unlock(&sobj_lock);
}

void sobj_truncate(int hfd, uint64_t size) { struct stat st; if (!sys_fd_fstat(hfd, &st)) sobj_truncate_st(&st, size); }

// what an area holds besides its range: the fd (private file mappings) and the object
void vma_hold(vma_t *v) { if (v->fd >= 0) v->fd = sys_fd_dup(v->fd); sobj_get(v->obj); }
void vma_release(vma_t *v) { if (v->fd >= 0) sys_fd_close(v->fd); sobj_put(v->obj); }

// The window holds the regions in use, not the whole 48-bit space: a region gets a slot when the host
// first needs it, next to its neighbours' slots where it can so buffers across a 1 GB edge stay
// contiguous on the host side too.
uint64_t win_va(mm_t *m, uint64_t va, int alloc) {
  uint32_t r = (uint32_t)(va >> REGION_BITS);
  if (r >= NREGIONS) return 0;
  uint16_t *t = __atomic_load_n(&m->slot_tab[r >> 10], __ATOMIC_ACQUIRE);
  uint16_t slot = t ? __atomic_load_n(&t[r & 1023], __ATOMIC_RELAXED) : 0;
  if (slot) return m->window + ((uint64_t)(slot - 1) << REGION_BITS) + (va & ((1ull << REGION_BITS) - 1));
  if (!alloc) return 0;
  os_unfair_lock_lock(&m->slot_lock);
  if (!m->slot_tab[r >> 10]) m->slot_tab[r >> 10] = calloc(1024, sizeof(uint16_t));
  t = m->slot_tab[r >> 10];
  if (!t[r & 1023]) {
    int pick = -1;
    uint64_t lo = win_va(m, (uint64_t)(r - 1) << REGION_BITS, 0), hi = r + 1 < NREGIONS ? win_va(m, (uint64_t)(r + 1) << REGION_BITS, 0) : 0;
    if (r && lo) { int s0 = (int)((lo - m->window) >> REGION_BITS) + 1; if (s0 < WIN_SLOTS && !m->slot_region[s0]) pick = s0; }
    if (pick < 0 && hi) { int s0 = (int)((hi - m->window) >> REGION_BITS) - 1; if (s0 >= 0 && !m->slot_region[s0]) pick = s0; }
    for (int k = 0; pick < 0 && k < WIN_SLOTS; k++) {  // a free slot with free neighbours, else any
      int s0 = (m->slot_hint + k) % WIN_SLOTS;
      if (!m->slot_region[s0] && (s0 == 0 || !m->slot_region[s0 - 1]) && (s0 + 1 == WIN_SLOTS || !m->slot_region[s0 + 1])) pick = s0;
    }
    for (int k = 0; pick < 0 && k < WIN_SLOTS; k++) if (!m->slot_region[k]) pick = k;
    if (pick < 0) { os_unfair_lock_unlock(&m->slot_lock); DIE("address space uses more than %d GB", WIN_SLOTS); }
    m->slot_region[pick] = r + 1;
    t[r & 1023] = (uint16_t)(pick + 1);
    m->slot_hint = (pick + 3) % WIN_SLOTS;
  }
  os_unfair_lock_unlock(&m->slot_lock);
  return win_va(m, va, 0);
}
// the guest address behind a host address in the window, or ~0
uint64_t win_guest(mm_t *m, uint64_t h) {
  if (h < m->window || h >= m->window + WIN_SIZE) return ~0ull;
  uint32_t slot = (uint32_t)((h - m->window) >> REGION_BITS);
  if (!m->slot_region[slot]) return ~0ull;
  return ((uint64_t)(m->slot_region[slot] - 1) << REGION_BITS) | ((h - m->window) & ((1ull << REGION_BITS) - 1));
}

// sys/'s view of a guest pointer. A region that has no slot yet gets one only if something is mapped
// at the address: a pointer to nowhere gets the empty region past the window instead (the host kernel
// answers EFAULT), so bad pointers cannot use up the slots.
// a skew area page's host address (its frame's), or 0: looked up only once the mm has had a skew area
static uint64_t skew_host(mm_t *m, uint64_t va) {
  if (!__atomic_load_n(&m->skews, __ATOMIC_ACQUIRE) || va >= VA_SIZE) return 0;
  uint64_t *e = pte_walk(m, m->root, va, 0);
  return e && (*e & PTE_SKEW) && has_frame(*e) ? (uint64_t)pa_host(*e & PTE_ADDR) + (va & (PG - 1)) : 0;
}
// an object page's frame held through the host call (obj_unpin after), or 0.
// Even a lined area can lose its window meanwhile (chunk_unline).
uint64_t obj_pin(mm_t *m, uint64_t va, obj_pin_t *pin) {
  *pin = (obj_pin_t){0};
  if (va >= VA_SIZE || (!__atomic_load_n(&m->objs, __ATOMIC_ACQUIRE) && !__atomic_load_n(&m->skews, __ATOMIC_ACQUIRE))) return 0;
  pthread_mutex_lock(&m->lock);
  uint64_t *e = pte_walk(m, m->root, va, 0), h = 0;
  if (e && has_frame(*e)) {
    uint64_t frame = *e & PTE_ADDR;
    vma_t *v = vma_find(m, va);
    if (!is_lay(frame) && ((*e & PTE_SKEW) || (v && v->obj))) {
      pin->pa = CH_TRUNC(frame);
      __atomic_add_fetch(refs(pin->pa), 1, __ATOMIC_SEQ_CST);
      // A blob's release replaces the backing even of a held chunk.
      if (v && v->obj && v->obj->release) { pin->blob = v->obj; sobj_get(pin->blob); }
      h = (uint64_t)pa_host(frame) + (va & (PG - 1));
    }
  }
  pthread_mutex_unlock(&m->lock);
  return h;
}
void obj_unpin(obj_pin_t pin) {
  chunk_put(pin.pa);
  sobj_put(pin.blob);
}
uint64_t vm_gh(mm_t *m, uint64_t va) {
  uint64_t s = skew_host(m, va);
  return s ? s : WA(m, va);
}
// (a skew area's page through the window, which has none: the host kernel answers EFAULT. Not its frame: a buffer
// past that page's end would run on into memory not the program's)
uint64_t vm_gx(uint64_t a) {
  mm_t *m = dkl_mm;
  if (!m) return a;
  if (a >= I386_ARGS && m->x86 == X86_32) {
    void *p = i386_buffer(a, 1);
    if (p) return (uint64_t)p;
  }
  uint64_t h = win_va(m, a, 0);
  if (h) return h;
  pthread_mutex_lock(&m->lock);
  int mapped = a < VA_SIZE && vma_find(m, a) != NULL;
  pthread_mutex_unlock(&m->lock);
  return mapped ? WA(m, a) : m->window + WIN_SIZE + (a & ((1ull << REGION_BITS) - 1));
}

uint64_t table_alloc(mm_t *m) {
  if (!m->table_next || (m->table_next & (CH - 1)) == 0) {
    uint64_t pa = chunk_alloc();
    if (m->ntables == m->cap_tables) { m->cap_tables = m->cap_tables ? m->cap_tables * 2 : 16; m->tables = realloc(m->tables, m->cap_tables * 8); }
    m->tables[m->ntables++] = pa;
    m->table_next = pa;
  }
  uint64_t t = m->table_next;
  m->table_next += PG;
  return t;
}

uint64_t *pte_walk(mm_t *m, uint64_t root, uint64_t va, int alloc) {
  uint64_t table = root;
  for (int level = 0; level < 3; level++) {
    uint64_t *t = pa_host(table);
    unsigned idx = (va >> (39 - 9 * level)) & 511;
    if (!(t[idx] & PTE_VALID)) {
      if (!alloc) return NULL;
      t[idx] = table_alloc(m) | PTE_TABLE;
    }
    table = t[idx] & PTE_ADDR;
  }
  return (uint64_t *)pa_host(table) + ((va >> 12) & 511);
}

// va, if a last-level table covers it; else where the next could (the end of the missing table's span)
uint64_t pte_skip(mm_t *m, uint64_t va) {
  uint64_t table = m->root;
  for (int level = 0; level < 3; level++) {
    unsigned shift = 39 - 9 * level, idx = (va >> shift) & 511;
    uint64_t *t = pa_host(table);
    if (!(t[idx] & PTE_VALID)) return ((va >> shift) + 1) << shift;
    table = t[idx] & PTE_ADDR;
  }
  return va;
}

uint64_t pte_bits(int prot, int cow) {
  uint64_t b = PTE_PAGE | PTE_AF | PTE_SH | PTE_NG | PTE_AP_EL0 | PTE_PXN;  // attr index 0: normal memory
  if (!(prot & PROT_WRITE) || cow) b |= PTE_AP_RO;
  if (cow) b |= PTE_COW;
  if (!(prot & PROT_EXEC)) b |= PTE_UXN;
  return b;
}

// Which window chunks are read-only, a bit each (per slot, made as one is first marked): a chunk is mapped
// writable (win_map) unless marked, so making one writable costs a call only when it is not already.
// A write's prefault asks it of every page of a buffer (vm/syscall.c), and a mach_vm_protect for each
// 4 KB of an X11 client's 6 MB image, received again every frame, was most of what drawing cost.
// (m->lock held, or m not yet anyone else's: a fork's child)
static uint64_t *ro_word(mm_t *m, uint64_t va16, int alloc, uint64_t *bit) {
  uint64_t h = win_va(m, va16, 0);
  if (!h) return NULL;
  uint64_t off = h - m->window, c = (off & ((1ull << REGION_BITS) - 1)) / CH;
  unsigned slot = (unsigned)(off >> REGION_BITS);
  if (!m->win_ro[slot]) {
    if (!alloc) return NULL;
    m->win_ro[slot] = calloc((1ull << REGION_BITS) / CH / 64, 8);
  }
  *bit = 1ull << (c & 63);
  return &m->win_ro[slot][c >> 6];
}
void win_ro_mark(mm_t *m, uint64_t start, uint64_t end, int ro) {
  for (uint64_t va16 = start; va16 < end; va16 += CH) {
    uint64_t bit, *w = ro_word(m, va16, ro, &bit);
    if (w) *w = ro ? *w | bit : *w & ~bit;
  }
}
int win_writable(mm_t *m, uint64_t va16) {
  uint64_t bit = 0, *w = ro_word(m, va16, 0, &bit);
  return !(w && (__atomic_load_n(w, __ATOMIC_RELAXED) & bit));
}
int win_protect(mm_t *m, uint64_t va16, int ro) {
  uint64_t bit = 0, *w = ro_word(m, va16, ro, &bit);
  if (!ro && !(w && (*w & bit))) return 0;  // writable already
  int kr = mach_vm_protect(mach_task_self(), WA(m, va16), CH, FALSE, ro ? VM_PROT_READ : VM_PROT_READ | VM_PROT_WRITE);
  if (kr) return kr;
  if (w) *w = ro ? *w | bit : *w & ~bit;
  return 0;
}
int host_remap(void *dst, const void *src, uint64_t len) {
  mach_vm_address_t t = (mach_vm_address_t)dst;
  vm_prot_t cp, mp;
  return mach_vm_remap(mach_task_self(), &t, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                       (mach_vm_address_t)src, FALSE, &cp, &mp, VM_INHERIT_NONE);
}
void win_map(mm_t *m, uint64_t va16, uint64_t pa16, int ro) {
  int kr = host_remap((void *)WA(m, va16), pa_host(pa16), CH);
  if (kr) DIE("window remap: %d", kr);
  win_ro_mark(m, va16, va16 + CH, 0);
  if (ro) win_protect(m, va16, 1);
}
void win_unmap(mm_t *m, uint64_t va16) {
  if (m->dying) return;
  uint64_t h = win_va(m, va16, 0);
  if (h) mmap((void *)h, CH, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
  win_ro_mark(m, va16, va16 + CH, 0);
}

int next_asid = 1;
