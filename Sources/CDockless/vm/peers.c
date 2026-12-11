// The container's processes in every engine on its root. docker exec runs another engine on the same
// root, and on Linux its processes are in the container's pid namespace with the main one's: numbered
// from one counter, each in the other's /proc (ps), reachable by kill. The engines run --shared-pids (the
// server's, for a container and its execs; not a build's RUN, nor two runs that merely share a root) share
// a file in dockless's private directory, named after the root and mapped by each: the counter, a slot
// per engine, and a slot per process, which its engine keeps up to date. The container's first engine
// makes the namespace (--shared-pids: pid 1 kept for its process from then on); an exec's joins it
// (--join-pids), waiting for the first if it is not there yet (an exec right after the start). An engine is alive while it
// holds a lock on its slot's byte, which its end lets go however it ends: a dead one's slot and its
// processes' are free again. A signal for another engine's process is a line on that engine's FIFO.
#include "vm.h"

#define PEER_ENGINES 64
#define PEER_PROCS 4096
#define PEER_CREDS 4096
#define PEER_MAGIC 0x706c6b64u  // "dklp"
struct peer_proc {
  uint32_t seq;  // odd while its engine writes it
  int32_t engine, pid, ppid, pgid, sid, nth;
  uint64_t token;  // its engine's token when it was claimed: a slot of an engine since gone is free
  uint32_t epoch;  // the namespace it is of: none other's sees it
  uint32_t uid[3], gid[3];
  char state, comm[16];
  uint64_t start_ns;
  uint32_t cmdlen;
  char exe[1024];
  char cmdline[1024];
};
struct peer_file {
  uint32_t magic, size;
  int32_t next_pid;
  uint32_t epoch;  // the namespace's: a new one each time a container's first engine makes it
  uint32_t ready;  // the epoch whose pid 1 is there (published): an exec joins only then
  int32_t primary;  // that engine's slot, and its token: the container is there while it is
  uint64_t primary_token;
  uint64_t tokens;
  uint64_t engine_token[PEER_ENGINES];
  struct peer_proc procs[PEER_PROCS];
};
// the file's bytes locked (fcntl, so per process: a mutex too, for this engine's threads)
#define LOCK_FILE 0                 // the counter, the slots' owners, the reset
#define LOCK_ENGINE(i) (1 + (i))    // held by engine i while it runs

static struct peer_file *pf;
// SO_PEERCRED's across the engines (vm/peercred.c), in a file of their own beside the pids' (whose layout an
// engine of a dockless before this one shares): a connecting socket's process by its PCB (kind 1), a
// listening one's by its socket file (kind 2: dev, inode), the end a listener is to accept by its PCB and
// the connecting one's (kind 3). Under the pids' file's lock; none shared if it cannot be made.
struct peer_cred { uint32_t kind, epoch; uint64_t k1, k2, k3; int32_t pid; uint32_t uid, gid; int32_t engine; uint64_t token; };
static struct peer_cred *pc;
// eventfds sent between engines: their counters (sys/event.c's efd_share), by their pipe's inode, under the
// pids' file's lock; an entry is its engine's (the one holding the pipe's write end) while that engine runs
#define PEER_EFDS 1024
struct peer_efd { uint64_t ino, count; int32_t flags, engine; uint32_t epoch, pad; uint64_t token; };
static struct peer_efd *pe;
static struct efd_share efd_ops;  // (below)
// a process's threads but its first (whose tid is its pid: its process's slot), in a file of their own too:
// for another engine's tgkill and tkill, and for the counter to pass over them. Under the pids' file's lock.
#define PEER_TIDS 16384
struct peer_tid { int32_t tid, tgid, engine; uint32_t epoch; uint64_t token; };
static struct peer_tid *pt;
// each thread's state (vm/procfs.c's struct thread_state: its signals, capabilities, priorities), in a file of
// its own too, written by the thread's engine when another asks (a line on its FIFO) and read under a seqlock:
// a process's first thread at its slot's index, another at PEER_PROCS + its tid slot's. An engine before this
// one's neither asks nor answers: the asker, no answer come, answers as it did before.
#define PEER_STATES (PEER_PROCS + PEER_TIDS)
// Each ask has a number from the file's counter (every engine's asks counted together); an answer carries the
// highest number its engine has answered for that thread, and an asker takes only one at its own number or past
// it: written after its ask was made, not an answer to another's made before.
struct peer_state {
  uint32_t seq;   // odd while its engine writes it
  uint32_t live;  // a thread there (0: its process only, ended and not reaped yet: its signals, no thread's)
  int32_t tid, engine;
  uint32_t epoch, pad;
  uint64_t token;
  uint64_t asked;  // the highest ask answered
  struct thread_state s;
};
struct peer_states {
  uint64_t asks;  // the counter
  uint64_t pad[7];
  struct peer_state e[PEER_STATES];
};
static struct peer_states *ps;
static int pfd = -1, me = -1, reserved;  // reserved: pid 1, for the namespace's first process
static uint32_t my_epoch;  // the namespace this engine is in
static char fifo_base[1100];
static pthread_mutex_t peer_mu = PTHREAD_MUTEX_INITIALIZER;
int peers_on = 0, dkl_shared_pids = 0;

static int range_lock(int cmd, short type, off_t at) {
  struct flock fl = {.l_type = type, .l_whence = SEEK_SET, .l_start = at, .l_len = 1};
  return fcntl(pfd, cmd, &fl);
}
static void file_lock(void) { pthread_mutex_lock(&peer_mu); while (range_lock(F_SETLKW, F_WRLCK, LOCK_FILE) && errno == EINTR) {} }
static void file_unlock(void) { range_lock(F_SETLK, F_UNLCK, LOCK_FILE); pthread_mutex_unlock(&peer_mu); }
static int engine_alive(int i) {
  if (i == me) return 1;
  if (i < 0 || i >= PEER_ENGINES) return 0;
  struct flock fl = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = LOCK_ENGINE(i), .l_len = 1};
  return !fcntl(pfd, F_GETLK, &fl) && fl.l_type != F_UNLCK;
}
static int primary_alive(void) {
  int i = pf->primary;
  return i >= 0 && i < PEER_ENGINES && engine_alive(i) && pf->engine_token[i] == pf->primary_token;
}
// whether this engine is still in the namespace: a container started again made a new one, which this
// engine (an exec of the one before, still ending) is not in. It shares nothing from then on.
int peer_attached(void) {
  if (peers_on && __atomic_load_n(&pf->epoch, __ATOMIC_ACQUIRE) != my_epoch) peers_on = 0;
  return peers_on;
}
// which engines are alive, asked once for a walk of the slots
static void engines_alive(char *alive) { for (int i = 0; i < PEER_ENGINES; i++) alive[i] = engine_alive(i); }
static int slot_live(const struct peer_proc *s, const char *alive) {
  int e = __atomic_load_n(&s->engine, __ATOMIC_ACQUIRE);
  return s->pid > 0 && s->epoch == my_epoch && e >= 0 && e < PEER_ENGINES && alive[e] && s->token == __atomic_load_n(&pf->engine_token[e], __ATOMIC_ACQUIRE);
}
// a consistent copy of another engine's slot k, if it is a live process's
static int slot_read(int k, struct peer_proc *out, const char *alive) {
  struct peer_proc *s = &pf->procs[k];
  for (int tries = 0; tries < 100; tries++) {
    uint32_t a = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    if (a & 1) continue;
    memcpy(out, s, sizeof *out);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) != a) continue;
    return out->engine != me && slot_live(out, alive);
  }
  // its engine still writing it (descheduled meanwhile): read under the file's lock, which that writing
  // holds, rather than take the process for gone (an engine that ended writing it is not alive: none)
  file_lock();
  memcpy(out, s, sizeof *out);
  file_unlock();
  return out->engine != me && slot_live(out, alive);
}

static int peer_signals(void);
static void peer_watch(void);

// set up before the first process is numbered. The container's first engine (--shared-pids) makes the
// namespace, its counter from 1 again; an exec's (--join-pids) joins it while that engine is there. If
// either cannot, it does not run (said on stderr): -1. A first engine on its own would have its
// execs, which join, wait and fail; a second first engine on a root with one alive would part the
// namespace from that one's execs.
static void peer_try(void);
int peer_setup(void) {
  if (!dkl_shared_pids) return 0;
  peer_try();
  if (peers_on) return 0;
  if (dkl_shared_pids == 2) fprintf(stderr, "dockless: --join-pids: the container's processes are not there to join\n");
  else fprintf(stderr, "dockless: --shared-pids: no pid namespace for the root (one there already, or no place for it)\n");
  return -1;
}
static void peer_try(void) {
  const char *priv = sys_private_dir(), *root = sys_root_path();
  if (!priv || !root || !root[0]) return;
  uint64_t h = 1469598103934665603ull;
  for (const char *s = root; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
  char path[1100];
  snprintf(path, sizeof path, "%s/pids.%016llx", priv, (unsigned long long)h);
  pfd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (pfd < 0) return;
  struct stat st;
  if (fstat(pfd, &st) || ((size_t)st.st_size < sizeof *pf && ftruncate(pfd, sizeof *pf))) { close(pfd); pfd = -1; return; }
  void *m = mmap(NULL, sizeof *pf, PROT_READ | PROT_WRITE, MAP_SHARED, pfd, 0);
  if (m == MAP_FAILED) { close(pfd); pfd = -1; return; }
  pf = m;
  char cpath[1120];
  snprintf(cpath, sizeof cpath, "%s.creds", path);
  int cfd = open(cpath, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  size_t csize = PEER_CREDS * sizeof *pc;
  if (cfd >= 0 && !fstat(cfd, &st) && ((size_t)st.st_size >= csize || !ftruncate(cfd, csize))) {
    void *cm = mmap(NULL, csize, PROT_READ | PROT_WRITE, MAP_SHARED, cfd, 0);
    if (cm != MAP_FAILED) pc = cm;
  }
  if (cfd >= 0) close(cfd);  // (the mapping stays; no lock is on this one: closing it lets go of none)
  snprintf(cpath, sizeof cpath, "%s.tids", path);
  int tfd = open(cpath, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  size_t tsize = PEER_TIDS * sizeof *pt;
  if (tfd >= 0 && !fstat(tfd, &st) && ((size_t)st.st_size >= tsize || !ftruncate(tfd, tsize))) {
    void *tm = mmap(NULL, tsize, PROT_READ | PROT_WRITE, MAP_SHARED, tfd, 0);
    if (tm != MAP_FAILED) pt = tm;
  }
  if (tfd >= 0) close(tfd);
  snprintf(cpath, sizeof cpath, "%s.efd", path);
  int efd = open(cpath, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  size_t esize = PEER_EFDS * sizeof *pe;
  if (efd >= 0 && !fstat(efd, &st) && ((size_t)st.st_size >= esize || !ftruncate(efd, esize))) {
    void *em = mmap(NULL, esize, PROT_READ | PROT_WRITE, MAP_SHARED, efd, 0);
    if (em != MAP_FAILED) pe = em;
  }
  if (efd >= 0) close(efd);
  snprintf(cpath, sizeof cpath, "%s.state2", path);  // (.state2, with "Q" asks: a development build's .state and its "S" asks, laid out otherwise, apart)
  int sfd = open(cpath, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  size_t ssize = sizeof *ps;
  if (sfd >= 0 && !fstat(sfd, &st) && ((size_t)st.st_size >= ssize || !ftruncate(sfd, ssize))) {
    void *sm = mmap(NULL, ssize, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (sm != MAP_FAILED) ps = sm;
  }
  if (sfd >= 0) close(sfd);
  for (int waited = 0;; waited++) {
    file_lock();
    int ours = pf->magic == PEER_MAGIC && pf->size == sizeof *pf;  // (made: not a fresh file, nor one of another dockless's)
    // an exec: its container's first engine, for up to 5 s (an exec right after the start)
    if (dkl_shared_pids == 2 && !(ours && primary_alive() && pf->ready == pf->epoch)) {
      file_unlock();
      if (waited == 100) { munmap(pf, sizeof *pf); pf = NULL; close(pfd); pfd = -1; return; }
      usleep(50000);
      continue;
    }
    if (dkl_shared_pids == 1 && ours && primary_alive()) {  // a first engine of this root is there and running
      file_unlock(); munmap(pf, sizeof *pf); pf = NULL; close(pfd); pfd = -1;
      return;
    }
    break;
  }
  for (int i = 0; i < PEER_ENGINES && me < 0; i++) if (!engine_alive(i) && !range_lock(F_SETLK, F_WRLCK, LOCK_ENGINE(i))) me = i;
  if (me < 0) { file_unlock(); munmap(pf, sizeof *pf); pf = NULL; close(pfd); pfd = -1; return; }
  if (dkl_shared_pids == 1) {  // the container's first engine: a namespace of its own, whatever an engine of its last run left
    for (int k = 0; k < PEER_PROCS; k++) if (pf->procs[k].pid || pf->procs[k].seq) memset(&pf->procs[k], 0, sizeof pf->procs[k]);  // (holes left holes)
    for (int k = 0; pc && k < PEER_CREDS; k++) if (pc[k].kind) memset(&pc[k], 0, sizeof pc[k]);
    for (int k = 0; pt && k < PEER_TIDS; k++) if (pt[k].tid) memset(&pt[k], 0, sizeof pt[k]);
    pf->magic = PEER_MAGIC; pf->size = sizeof *pf;
    pf->next_pid = 1;
    reserved = pf->next_pid++;  // pid 1, before any exec can number its own
    __atomic_store_n(&pf->engine_token[me], ++pf->tokens, __ATOMIC_RELEASE);
    pf->primary = me; pf->primary_token = pf->engine_token[me];
    __atomic_store_n(&pf->epoch, pf->epoch + 1, __ATOMIC_RELEASE);  // (an engine of the last run still ending is out of it)
  } else __atomic_store_n(&pf->engine_token[me], ++pf->tokens, __ATOMIC_RELEASE);
  my_epoch = pf->epoch;
  file_unlock();
  snprintf(fifo_base, sizeof fifo_base, "%s/pids.%016llx.", priv, (unsigned long long)h);
  if (peer_signals()) {  // no FIFO: none of the others could signal its processes; out again
    range_lock(F_SETLK, F_UNLCK, LOCK_ENGINE(me));
    me = -1;
    munmap(pf, sizeof *pf); pf = NULL; close(pfd); pfd = -1;
    return;
  }
  peers_on = 1;
  if (pe) dkl_efd_share = &efd_ops;  // (eventfds sent between engines: sys/event.c)
  if (dkl_shared_pids == 2) peer_watch();
}

static int tid_live(const struct peer_tid *e, const char *alive) {
  return e->tid > 0 && e->epoch == my_epoch && e->engine >= 0 && e->engine < PEER_ENGINES && alive[e->engine] && e->token == pf->engine_token[e->engine];
}
// a pid (or tid) no process of any engine on the root has, nor a group or a session, nor a thread (proc_lock held)
int peer_alloc_pid(int (*used_here)(int)) {
  if (reserved) { int r = reserved; reserved = 0; return r; }
  char alive[PEER_ENGINES];
  file_lock();
  if (!peer_attached()) { file_unlock(); return -2; }  // (out of the namespace since: the caller numbers its own)
  engines_alive(alive);
  int pid = -1;
  for (int k = 0; k < 1 << 16 && pid < 0; k++) {
    int c = pf->next_pid++;
    if (pf->next_pid >= 4194304) pf->next_pid = 2;
    if (c < 1 || used_here(c)) continue;
    int taken = 0;
    // (another engine's process's pid, or its group's or session's, which outlive their leader, or a thread's:
    // none is given again while it is there, as on Linux)
    for (int i = 0; i < PEER_PROCS && !taken; i++) {
      struct peer_proc *q = &pf->procs[i];
      taken = (q->pid == c || q->pgid == c || q->sid == c) && q->engine != me && slot_live(q, alive);
    }
    for (int i = 0; pt && i < PEER_TIDS && !taken; i++) taken = pt[i].tid == c && pt[i].engine != me && tid_live(&pt[i], alive);
    if (!taken) pid = c;
  }
  file_unlock();
  return pid;
}

// the container's first engine: its pid 1 there, the namespace open to execs
void peer_ready(void) {
  if (dkl_shared_pids != 1 || !peer_attached()) return;
  file_lock();
  if (peer_attached()) __atomic_store_n(&pf->ready, my_epoch, __ATOMIC_RELEASE);
  file_unlock();
}

// p as the other engines see it, its slot claimed the first time (proc_lock held): 0, or -EAGAIN for
// the table full (a container's processes are that many at most, as a pid space runs out on Linux)
// All of it under the file's lock, as a namespace made again is: an engine of the last run still ending
// (no longer attached, then) writes nothing into a slot the new one's processes have.
int peer_publish(proc_t *p) {
  if (!peer_attached()) return 0;
  file_lock();
  if (!peer_attached()) { file_unlock(); return 0; }
  if (!p->peer) {
    char alive[PEER_ENGINES];
    engines_alive(alive);
    for (int k = 0; k < PEER_PROCS && !p->peer; k++) {
      struct peer_proc *s = &pf->procs[k];
      if (s->pid > 0 && slot_live(s, alive)) continue;
      // odd from here until the record below is whole (odd already: an engine ended writing it)
      __atomic_store_n(&s->seq, __atomic_load_n(&s->seq, __ATOMIC_RELAXED) | 1, __ATOMIC_RELEASE);
      __atomic_thread_fence(__ATOMIC_RELEASE);
      s->pid = p->pid; s->token = pf->engine_token[me]; s->epoch = my_epoch;  // (the pid with it: no other engine takes it meanwhile)
      __atomic_store_n(&s->engine, me, __ATOMIC_RELEASE);
      p->peer = k + 1;
    }
    if (!p->peer) { file_unlock(); return -11; }
  }
  struct peer_proc *s = &pf->procs[p->peer - 1];
  uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);  // (only its engine writes a live slot)
  if (!(q & 1)) __atomic_store_n(&s->seq, ++q, __ATOMIC_RELEASE);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  s->ppid = p->parent ? p->parent->pid : 0;
  s->pgid = p->pgid; s->sid = p->sid; s->nth = p->ntasks > 0 ? p->ntasks + p->leader_gone : 1;  // (a new one's task is not yet counted)
  pthread_mutex_lock(&dkl_ids_mu);  // (one state of its ids: a thread of it may be changing them)
  struct dkl_ids id = p->ids;
  pthread_mutex_unlock(&dkl_ids_mu);
  s->uid[0] = id.r_uid; s->uid[1] = id.e_uid; s->uid[2] = id.s_uid;
  s->gid[0] = id.r_gid; s->gid[1] = id.e_gid; s->gid[2] = id.s_gid;
  s->state = p->zombie ? 'Z' : p->stopped ? 'T' : 'S';
  strlcpy(s->comm, p->name, sizeof s->comm);  // (as /proc shows its own: vm/procfs.c)
  strlcpy(s->exe, p->exe, sizeof s->exe);
  s->start_ns = p->start_ns;
  s->cmdlen = p->cmdline ? (uint32_t)(p->cmdlen < sizeof s->cmdline ? p->cmdlen : sizeof s->cmdline) : 0;
  if (s->cmdlen) memcpy(s->cmdline, p->cmdline, s->cmdlen);
  s->pid = p->pid;
  __atomic_store_n(&s->seq, q + 1, __ATOMIC_RELEASE);
  file_unlock();
  return 0;
}

// p reaped: its slot free (proc_lock held; under the file's lock, as a claim and a new namespace are)
void peer_gone(proc_t *p) {
  if (!peer_attached() || !p->peer) return;
  file_lock();
  if (peer_attached()) {
    struct peer_proc *s = &pf->procs[p->peer - 1];
    __atomic_add_fetch(&s->seq, 1, __ATOMIC_ACQ_REL);
    s->pid = 0;
    __atomic_add_fetch(&s->seq, 1, __ATOMIC_ACQ_REL);
  }
  file_unlock();
  p->peer = 0;
}

// a thread tid of process tgid, but its first, as the other engines see it (proc_lock held): its slot +1; 0 for
// none (no namespace, or no table), or -EAGAIN for the table full (a container's threads are that many at most)
int peer_tid_add(int tid, int tgid) {
  if (!pt || !peer_attached()) return 0;
  char alive[PEER_ENGINES];
  file_lock();
  if (!peer_attached()) { file_unlock(); return 0; }
  engines_alive(alive);
  int at = -1;
  for (int k = 0; k < PEER_TIDS && at < 0; k++) if (!tid_live(&pt[k], alive)) at = k;
  if (at >= 0) { pt[at].tgid = tgid; pt[at].engine = me; pt[at].epoch = my_epoch; pt[at].token = pf->engine_token[me]; pt[at].tid = tid; }
  file_unlock();
  return at < 0 ? -11 : at + 1;
}
// that thread gone: its slot free (under the file's lock, as a claim and a new namespace are)
void peer_tid_gone(int slot) {
  if (slot <= 0 || !pt || !peer_attached()) return;
  file_lock();
  if (peer_attached() && pt[slot - 1].engine == me) pt[slot - 1].tid = 0;
  file_unlock();
}
// another engine's thread tid: its process (0: none such) and that one's engine
static int tid_owner(int tid, int *engine, const char *alive) {
  if (!pt) return 0;
  int tgid = 0;
  file_lock();
  for (int k = 0; k < PEER_TIDS && !tgid; k++)
    if (pt[k].tid == tid && pt[k].engine != me && tid_live(&pt[k], alive)) { tgid = pt[k].tgid; *engine = pt[k].engine; }
  file_unlock();
  return tgid;
}

// another engine's process pid, as /proc shows it
int peer_find(int pid, struct peer_view *v) {
  if (!peer_attached() || pid <= 0) return 0;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  struct peer_proc s;
  for (int k = 0; k < PEER_PROCS; k++) {
    if (__atomic_load_n(&pf->procs[k].pid, __ATOMIC_RELAXED) != pid || !slot_read(k, &s, alive) || s.pid != pid) continue;
    v->pid = s.pid; v->ppid = s.ppid; v->pgid = s.pgid; v->sid = s.sid; v->nth = s.nth;
    memcpy(v->uid, s.uid, sizeof v->uid); memcpy(v->gid, s.gid, sizeof v->gid);
    v->state = s.state; v->start_ns = s.start_ns;
    strlcpy(v->comm, s.comm, sizeof v->comm);
    strlcpy(v->exe, s.exe, sizeof v->exe);
    v->cmdlen = s.cmdlen < sizeof v->cmdline ? s.cmdlen : sizeof v->cmdline;
    memcpy(v->cmdline, s.cmdline, v->cmdlen);
    v->engine = s.engine;
    return 1;
  }
  return 0;
}

// SO_PEERCRED's record for the other engines on the root (vm/peercred.c): a socket's process (kind 1, k1 its
// PCB) or a listening socket's (kind 2, k1 and k2 its socket file's dev and inode). The same key's last one
// stands; one of a namespace before is none (the container started again: its sockets are gone).
static uint64_t cred_slot(uint32_t kind, uint64_t k1, uint64_t k2) {
  uint64_t h = (k1 ^ (k2 * 0x9E3779B97F4A7C15ull) ^ kind) * 0xff51afd7ed558ccdull;
  return (h ^ (h >> 29)) % PEER_CREDS;
}
#define ANY (~0ull)  // (a key not asked about; a record's is never that)
// (file lock held, and this engine still in the namespace: checked under it, as a new namespace is made
// under it) the record of kind, keys k1, k2, k3; kind 3's place is by k1 alone (found without its peer's)
static int cred_find_locked(uint32_t kind, uint64_t k1, uint64_t k2, uint64_t k3, int *pid, uint32_t *uid, uint32_t *gid, int take) {
  uint64_t h = cred_slot(kind, k1, kind == 3 ? 0 : k2);
  for (int k = 0; k < 32; k++) {
    struct peer_cred *e = &pc[(h + k) % PEER_CREDS];
    if (e->kind == kind && e->k1 == k1 && (k2 == ANY || e->k2 == k2) && (k3 == ANY || e->k3 == k3) && e->epoch == my_epoch) {
      // (a listener's only while its engine runs: one that ended took its sockets with it)
      if (kind == 2 && !(engine_alive(e->engine) && e->token == pf->engine_token[e->engine])) continue;
      if (pid) { *pid = e->pid; *uid = e->uid; *gid = e->gid; }
      if (take) e->kind = 0;
      return 1;
    }
  }
  return 0;
}
static void cred_put_locked(uint32_t kind, uint64_t k1, uint64_t k2, uint64_t k3, int pid, uint32_t uid, uint32_t gid) {
  uint64_t h = cred_slot(kind, k1, kind == 3 ? 0 : k2);
  int at = -1, free_at = -1, conn_at = -1;
  for (int k = 0; k < 32 && at < 0; k++) {
    int i = (int)((h + k) % PEER_CREDS);
    if (pc[i].kind == kind && pc[i].k1 == k1 && pc[i].k2 == k2 && pc[i].k3 == k3) at = i;
    else if (free_at < 0 && (!pc[i].kind || pc[i].epoch != my_epoch)) free_at = i;
    else if (conn_at < 0 && pc[i].kind != 2) conn_at = i;
  }
  // none free there: a connection's gives way (an accept took it, most likely, long since), a listener's last
  if (at < 0) at = free_at >= 0 ? free_at : conn_at >= 0 ? conn_at : (int)h;
  pc[at].kind = kind; pc[at].epoch = my_epoch; pc[at].k1 = k1; pc[at].k2 = k2; pc[at].k3 = k3;
  pc[at].pid = pid; pc[at].uid = uid; pc[at].gid = gid;
  pc[at].engine = me; pc[at].token = pf->engine_token[me];
}
// the file lock, this engine still in the namespace under it (0: not, the lock not held)
static int creds_lock(void) {
  if (!pc || !peer_attached()) return 0;
  file_lock();
  if (peer_attached()) return 1;
  file_unlock();
  return 0;
}
void peer_cred_put(uint32_t kind, uint64_t k1, uint64_t k2, int pid, uint32_t uid, uint32_t gid) {
  if (!creds_lock()) return;
  cred_put_locked(kind, k1, k2, 0, pid, uid, gid);
  file_unlock();
}
// this engine's record of kind, keys k1 and k2, gone (a listener that closed, or whose listen failed)
void peer_cred_drop(uint32_t kind, uint64_t k1, uint64_t k2) {
  if (!creds_lock()) return;
  uint64_t h = cred_slot(kind, k1, k2);
  for (int k = 0; k < 32; k++) {
    struct peer_cred *e = &pc[(h + k) % PEER_CREDS];
    if (e->kind == kind && e->k1 == k1 && e->k2 == k2 && e->engine == me && e->epoch == my_epoch) e->kind = 0;
  }
  file_unlock();
}
int peer_cred_get(uint32_t kind, uint64_t k1, uint64_t k2, int *pid, uint32_t *uid, uint32_t *gid) {
  if (!creds_lock()) return 0;
  int found = cred_find_locked(kind, k1, k2, ANY, pid, uid, gid, 0);
  file_unlock();
  return found;
}
// an accept, on a listener of socket file inode lino (0: none known), of another engine's connect: the end it
// took (own) noted by the connecting process for that listener (kind 3), or that process by its own end
// (conn, while it is open: kind 1); both taken at once, so a connect noting its end later finds its own gone
// (peer_cred_pending) and notes none to outlive the connection. 1: found
int peer_cred_accept(uint64_t own, uint64_t conn, uint64_t lino, int *pid, uint32_t *uid, uint32_t *gid) {
  if (!creds_lock()) return 0;
  int p3, p1; uint32_t u3, g3, u1, g1;
  int by_end = cred_find_locked(3, own, conn ? conn : ANY, lino ? lino : ANY, &p3, &u3, &g3, 1);
  int by_conn = conn && cred_find_locked(1, conn, 0, ANY, &p1, &u1, &g1, 1);
  file_unlock();
  if (by_end) { *pid = p3; *uid = u3; *gid = g3; } else if (by_conn) { *pid = p1; *uid = u1; *gid = g1; }
  return by_end || by_conn;
}
// a connect to another engine's listener (its socket file inode lino): the end it is to accept (end) noted with
// this process, while this one's own record (mine, kind 1) is still there: not yet taken by that accept. Tied
// to that listener: an end of another one's, a reused PCB's, does not take it.
void peer_cred_pending(uint64_t end, uint64_t mine, uint64_t lino, int pid, uint32_t uid, uint32_t gid) {
  if (!creds_lock()) return;
  if (cred_find_locked(1, mine, 0, ANY, NULL, NULL, NULL, 0)) cred_put_locked(3, end, mine, lino, pid, uid, gid);
  file_unlock();
}

// the other engines' processes: their pids, up to max
int peer_pids(int *out, int max) {
  if (!peer_attached()) return 0;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  int n = 0;
  struct peer_proc s;
  for (int k = 0; k < PEER_PROCS && n < max; k++) if (__atomic_load_n(&pf->procs[k].pid, __ATOMIC_RELAXED) > 0 && slot_read(k, &s, alive)) out[n++] = s.pid;
  return n;
}

// kill for a process (pid > 0) or a group (pid < -1) none of this engine's is in, or for every process
// (-1) but pid 1 in the others, by a process with ids by: each target sent to its engine if Linux lets by
// signal it (root, or by's real or effective uid the target's real or saved one, as it published them).
// 0 once the signals are on their way; -ESRCH for no such process anywhere (or its engine just ended),
// -EPERM, or -EAGAIN for a FIFO full. thread: for the thread pid alone (tkill, tgkill), of process tgid (0:
// whichever it is of), as checked against the process
int64_t peer_kill(int pid, int sig, const struct dkl_ids *by, int kill, int thread, int tgid, int from) {
  if (!peer_attached()) return -3;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  int of = pid, of_engine = -1;  // the process whose slot is checked: a thread's, its first's own pid
  if (thread) {
    int t = tid_owner(pid, &of_engine, alive);
    if (t) of = t;
    if (tgid && tgid != of) return -3;
  }
  int fds[PEER_ENGINES];  // each engine's FIFO, opened once a target there needs it (-2: it ended)
  for (int i = 0; i < PEER_ENGINES; i++) fds[i] = -1;
  int found = 0, denied = 0, sent = 0, full = 0;
  struct peer_proc s;
  for (int k = 0; k < PEER_PROCS; k++) {
    if (__atomic_load_n(&pf->procs[k].pid, __ATOMIC_RELAXED) <= 0 || !slot_read(k, &s, alive)) continue;
    if (pid > 0 ? s.pid != of : pid == -1 ? s.pid == 1 : s.pgid != -pid) continue;
    if (of != pid && s.engine != of_engine) continue;  // (a thread's process is of the thread's engine)
    found = 1;
    if (!kill && by->r_uid != s.uid[0] && by->r_uid != s.uid[2] && by->e_uid != s.uid[0] && by->e_uid != s.uid[2]) { denied = 1; continue; }
    if (!sig || s.state == 'Z') { sent = 1; continue; }  // (a zombie takes a signal and nothing comes of it)
    int *fd = &fds[s.engine];
    if (*fd == -1) {
      char path[1200];
      snprintf(path, sizeof path, "%s%d", fifo_base, s.engine);
      *fd = open(path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
      if (*fd < 0) *fd = -2;
    }
    if (*fd < 0) continue;  // the engine just ended: its processes with it
    // each target by its pid, the one checked, and its engine's token: an engine since in that slot drops it;
    // the sender's uids with it, for that engine to check against the process as it is when it comes
    // (a thread's process last: an engine before this one reads six and takes the thread for its first, which a
    // thread but the first is not, and drops it)
    // (and whether the sender has CAP_KILL: an engine that reads fewer takes an effective uid of 0 for it; then
    // the sender's pid, for the siginfo, which an engine before this one does not read)
    char line[96];
    int n = snprintf(line, sizeof line, "%d %d %llu %d %u %u %d %d %d\n", pid > 0 ? pid : s.pid, sig, (unsigned long long)s.token, thread ? 1 : 0, by->r_uid, by->e_uid, s.pid,
                     kill, from);
    // (one short line: written whole or not at all. EPIPE: the engine ended since the open, its processes
    // with it; dockless ignores SIGPIPE: vm/task.c)
    ssize_t w = write(*fd, line, n);
    if (w == n) sent = 1;
    else if (w < 0 && errno == EAGAIN) full = 1;
  }
  for (int i = 0; i < PEER_ENGINES; i++) if (fds[i] >= 0) close(fds[i]);
  // -1: 0 for any process there, whether it may be signalled or not (Linux's), unless none could be sent to
  if (pid == -1) return !found ? -3 : full && !sent ? -11 : 0;
  return sent ? 0 : full ? -11 : denied ? -1 : -3;
}

// one of this engine's threads asked for (a FIFO line "Q tid token ask"): its state written where the others
// read it. A process asked for by its pid whose first thread has ended answers by a thread of it still there, and
// one with none left (ended, not reaped yet) by its signals alone, as its own /proc shows them; either is not
// "live", which capget asks for (the thread itself, its tid)
static void state_answer(int tid, uint64_t asked) {
  pthread_mutex_lock(&proc_lock);
  vtask_t *t = NULL;
  proc_t *p = NULL;
  for (int i = 0; i < MAXPROC && !t; i++) {
    proc_t *q = procs[i];
    if (!q || q->reaped) continue;
    if (q->pid == tid) p = q;
    for (vtask_t *o = q->tasks; o; o = o->next) if (o->tid == tid && !o->dead) { t = o; break; }
  }
  if (t) p = t->proc;
  int at = t && t->tid != p->pid ? (t->peer ? PEER_PROCS + t->peer - 1 : -1) : p && p->peer ? p->peer - 1 : -1;
  vtask_t *by = t;  // (the thread the answer is of: its own, or for a process a thread of it still there)
  for (vtask_t *o = !t && p ? p->tasks : NULL; o && !by; o = o->next) if (!o->dead) by = o;
  if (at >= 0 && ps && peer_attached()) {
    struct thread_state s;
    thread_state_of(p, by, &s);
    struct peer_state *e = &ps->e[at];
    uint32_t q = __atomic_load_n(&e->seq, __ATOMIC_RELAXED) | 1;
    __atomic_store_n(&e->seq, q, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    e->tid = tid; e->engine = me; e->epoch = my_epoch; e->token = pf->engine_token[me]; e->s = s; e->live = t != NULL;
    if (asked > e->asked) e->asked = asked;  // (a later ask answered first: this answer is later still)
    __atomic_store_n(&e->seq, q + 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&proc_lock);
}
// where another engine's thread tid's state is (its index in the state file), its engine and that one's token:
// a process's first thread by its slot, another by the tid table; -1 for none
static int state_slot(int tid, int *engine, uint64_t *token, const char *alive) {
  for (int k = 0; k < PEER_PROCS; k++) {
    struct peer_proc s;
    if (__atomic_load_n(&pf->procs[k].pid, __ATOMIC_RELAXED) != tid || !slot_read(k, &s, alive) || s.pid != tid) continue;
    *engine = s.engine; *token = s.token;
    return k;
  }
  int at = -1;
  file_lock();
  for (int k = 0; pt && k < PEER_TIDS && at < 0; k++)
    if (pt[k].tid == tid && pt[k].engine != me && tid_live(&pt[k], alive)) { at = PEER_PROCS + k; *engine = pt[k].engine; *token = pt[k].token; }
  file_unlock();
  return at;
}
// ---- eventfds between engines (sys/event.c): the shared table's entries
static int efd_live(const struct peer_efd *e, const char *alive) {
  return e->ino && e->epoch == my_epoch && e->engine >= 0 && e->engine < PEER_ENGINES && alive[e->engine] && e->token == pf->engine_token[e->engine];
}
static int efd_export(uint64_t ino, uint64_t count, int sem, int nonblock) {
  if (!pe || !peer_attached()) return -1;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  file_lock();
  int at = -1;
  for (int k = 0; k < PEER_EFDS && at < 0; k++) if (!efd_live(&pe[k], alive)) at = k;
  if (at >= 0) {
    pe[at].ino = ino; pe[at].count = count; pe[at].flags = (sem ? 1 : 0) | (nonblock ? 2 : 0);
    pe[at].engine = me; pe[at].epoch = my_epoch; pe[at].token = pf->engine_token[me];
  }
  file_unlock();
  return at;
}
static int efd_find(uint64_t ino) {
  if (!pe || !peer_attached()) return -1;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  file_lock();
  int at = -1;
  for (int k = 0; k < PEER_EFDS && at < 0; k++) if (pe[k].ino == ino && efd_live(&pe[k], alive)) at = k;
  file_unlock();
  return at;
}
static uint64_t *efd_count(int slot) { return &pe[slot].count; }
static int *efd_flags(int slot) { return &pe[slot].flags; }
static void efd_release(int slot) {
  if (!pe) return;
  file_lock();
  if (pe[slot].engine == me) pe[slot].ino = 0;
  file_unlock();
}
// another engine's eventfd added to: that engine asked (a FIFO line "E slot token") to write its readiness byte
static void efd_poke(int slot) {
  if (!pe || slot < 0 || slot >= PEER_EFDS) return;
  int engine = pe[slot].engine;
  if (engine < 0 || engine >= PEER_ENGINES) return;
  if (engine == me) { efd_poked(slot); return; }
  char path[1200], line[64];
  snprintf(path, sizeof path, "%s%d", fifo_base, engine);
  int fd = open(path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return;
  int n = snprintf(line, sizeof line, "E %d %llu\n", slot, (unsigned long long)pe[slot].token);
  if (write(fd, line, n)) {}
  close(fd);
}
static struct efd_share efd_ops = {efd_export, efd_find, efd_count, efd_flags, file_lock, file_unlock, efd_poke, efd_release};

// ---- requests with an answer of any length: "A op tid token name args" on the FIFO of the engine the thread
// tid is in (an engine before this one finds no "Q" in it, nor numbers first, and drops it); that engine writes
// its answer aside and renames it to <fifo_base>a<name>, which the asker reads and removes. op: 'f' a /proc file
// of the thread's process (args: its name), 'p' setpriority of it (args: nice, the asker's real and effective
// uids, whether it has CAP_SYS_NICE; the answer a result). -1 if none comes (200 ms; an engine before this one)
static uint64_t ask_serial;
static int ask_to(int engine, uint64_t token, char op, int tid, const char *args, char *out, size_t n);
int peer_ask(int tid, char op, const char *args, char *out, size_t n) {
  if (!pf || !peer_attached() || tid <= 0 || !out || !n) return -1;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  int engine;
  uint64_t token;
  if (state_slot(tid, &engine, &token, alive) < 0) return -1;
  return ask_to(engine, token, op, tid, args, out, n);
}
// the pending signals of the processes of real uid uid in the other engines on the root (SigQ's, which Linux
// counts for the user), each asked ('q')
int peer_sigq(uint32_t uid) {
  if (!pf || !peer_attached()) return 0;
  char alive[PEER_ENGINES], args[32], ans[32];
  engines_alive(alive);
  snprintf(args, sizeof args, "%u", uid);
  int sum = 0;
  for (int i = 0; i < PEER_ENGINES; i++)
    if (i != me && alive[i] && ask_to(i, __atomic_load_n(&pf->engine_token[i], __ATOMIC_ACQUIRE), 'q', 0, args, ans, sizeof ans) > 0) sum += atoi(ans);
  return sum;
}
static int ask_to(int engine, uint64_t token, char op, int tid, const char *args, char *out, size_t n) {
  char name[64], path[1200], line[512];
  snprintf(name, sizeof name, "%d.%d.%llu", me, (int)getpid(), (unsigned long long)__atomic_add_fetch(&ask_serial, 1, __ATOMIC_RELAXED));
  snprintf(path, sizeof path, "%s%d", fifo_base, engine);
  int fd = open(path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  int len = snprintf(line, sizeof line, "A %c %d %llu %s %s\n", op, tid, (unsigned long long)token, name, args ? args : "");
  ssize_t w = len < (int)sizeof line ? write(fd, line, len) : -1;
  close(fd);
  if (w != len) return -1;
  snprintf(path, sizeof path, "%sa%s", fifo_base, name);
  for (int tries = 0; tries < 200; tries++) {
    usleep(1000);
    int a = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (a < 0) continue;
    ssize_t got = read(a, out, n - 1);
    close(a);
    unlink(path);
    if (got < 0) return -1;
    out[got] = 0;
    return (int)got;
  }
  unlink(path);  // (one that comes later: gone with the engine's next answer's rename, or the root)
  return -1;
}
// an ask of this engine's answered (the FIFO's handler): its answer put where the asker looks
static void ask_answer(char op, int tid, const char *name, const char *args) {
  for (const char *c = name; *c; c++) if (!((*c >= '0' && *c <= '9') || *c == '.')) return;  // (a name of ours only)
  char *buf = NULL;
  size_t len = 0;
  FILE *f = open_memstream(&buf, &len);
  if (!f) return;
  if (op == 'f') peer_answer_file(f, tid, args);
  else if (op == 'q') fprintf(f, "%d\n", peer_answer_sigq((uint32_t)strtoul(args, NULL, 10)));
  else if (op == 'p') {
    int nice = 0, cap = 0;
    unsigned ruid = 0, euid = 0;
    if (sscanf(args, "%d %u %u %d", &nice, &ruid, &euid, &cap) == 4) fprintf(f, "%d\n", (int)peer_answer_priority(tid, nice, ruid, euid, cap));
  }
  fclose(f);
  char path[1200], tmp[1300];
  snprintf(path, sizeof path, "%sa%s", fifo_base, name);
  snprintf(tmp, sizeof tmp, "%s.w", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd >= 0) {
    ssize_t w = len ? write(fd, buf, len) : 0;
    close(fd);
    if (w != (ssize_t)len || rename(tmp, path)) unlink(tmp);
  }
  free(buf);
}
int peer_state(int tid, struct thread_state *out, int live) {
  if (!ps || !peer_attached() || tid <= 0) return -1;
  char alive[PEER_ENGINES];
  engines_alive(alive);
  int engine;
  uint64_t token;
  int at = state_slot(tid, &engine, &token, alive);
  if (at < 0) return -1;
  struct peer_state *e = &ps->e[at];
  uint64_t asked = __atomic_add_fetch(&ps->asks, 1, __ATOMIC_ACQ_REL);
  char path[1200], line[80];
  snprintf(path, sizeof path, "%s%d", fifo_base, engine);
  int fd = open(path, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  int n = snprintf(line, sizeof line, "Q %d %llu %llu\n", tid, (unsigned long long)token, (unsigned long long)asked);
  ssize_t w = write(fd, line, n);
  close(fd);
  if (w != n) return -1;
  for (int tries = 0; tries < 200; tries++) {  // (its answer, a few ms; none in 200 ms: an engine that does not answer)
    usleep(1000);
    uint32_t a = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    if ((a & 1) || __atomic_load_n(&e->asked, __ATOMIC_ACQUIRE) < asked) continue;
    struct peer_state c;
    memcpy(&c, e, sizeof c);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&e->seq, __ATOMIC_RELAXED) != a) continue;
    if (c.tid != tid || c.engine != engine || c.token != token || c.epoch != my_epoch || (live && !c.live)) return -1;
    *out = c.s;
    return 0;
  }
  return -1;
}

// this engine's FIFO: what the others send, delivered here as the kill they were (gone at the engine's
// end; one a killed engine left is the next one's in its slot, or the server's to remove with the root)
static char fifo_path[1200];
static void fifo_remove(void) { unlink(fifo_path); }
static int peer_signals(void) {  // 0, or -1 for no FIFO
  char *path = fifo_path;
  snprintf(path, sizeof fifo_path, "%s%d", fifo_base, me);
  unlink(path);
  if (mkfifo(path, 0600)) return -1;
  int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);  // (a reader and a writer: never at its end)
  if (fd < 0) { unlink(path); return -1; }
  atexit(fifo_remove);
  static char line[512];
  static size_t n;
  dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
  dispatch_source_set_event_handler(src, ^{
    char b[512];
    ssize_t k = read(fd, b, sizeof b);
    for (ssize_t i = 0; i < k; i++) {
      if (b[i] != '\n') { if (n < sizeof line - 1) line[n++] = b[i]; continue; }
      line[n] = 0; n = 0;
      int stid;
      unsigned long long stoken;
      unsigned long long sasked;
      // (a thread's state asked for: "Q tid token ask", which an engine before this one reads as no numbers and drops)
      if (sscanf(line, "Q %d %llu %llu", &stid, &stoken, &sasked) == 3) {
        if (peer_attached() && stoken == pf->engine_token[me]) state_answer(stid, sasked);
        continue;
      }
      int eslot;
      if (sscanf(line, "E %d %llu", &eslot, &stoken) == 2) {  // (an eventfd of this engine's added to elsewhere: its byte)
        if (peer_attached() && stoken == pf->engine_token[me] && eslot >= 0 && eslot < PEER_EFDS) efd_poked(eslot);
        continue;
      }
      char aop, aname[64], aargs[400] = "";
      if (sscanf(line, "A %c %d %llu %63s %399[^\n]", &aop, &stid, &stoken, aname, aargs) >= 4) {
        if (peer_attached() && stoken == pf->engine_token[me]) {
          char *a = strdup(aargs), *nm = strdup(aname);
          int t = stid;
          char o = aop;
          // (not on the FIFO's queue: a /proc file of a large process takes a while)
          if (a && nm) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ ask_answer(o, t, nm, a); free(a); free(nm); });
          else { free(a); free(nm); }
        }
        continue;
      }
      int pid, sig, thread, tgid, kill, from = 0;
      unsigned long long token;
      unsigned ruid, euid;
      // (for this engine: one that had its slot before sends nothing here, nor an engine out of the namespace;
      // an engine before this one's six: the process's pid first, its first thread's for a thread)
      int got = sscanf(line, "%d %d %llu %d %u %u %d %d %d", &pid, &sig, &token, &thread, &ruid, &euid, &tgid, &kill, &from);
      if (got < 6) continue;  // (not a signal's line: dropped, nothing of it read)
      if (got == 6) tgid = pid;
      if (got < 8) kill = euid == 0;
      if (peer_attached() && token == pf->engine_token[me]) kill_here(pid, tgid, sig, thread, ruid, euid, kill, from);
    }
  });
  dispatch_resume(src);
  return 0;
}

// an exec's engine: its processes end with the container's pid 1, as Linux kills a pid namespace's
// processes when its init ends (the server stops an exec's engine then too; this is the engine's own)
static void peer_watch(void) {
  dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
  dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), 200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(tm, ^{
    if (primary_alive() && __atomic_load_n(&pf->epoch, __ATOMIC_ACQUIRE) == my_epoch) return;
    fifo_remove();
    _exit(128 + 9);  // (as its processes would be: SIGKILL)
  });
  dispatch_resume(tm);
}
