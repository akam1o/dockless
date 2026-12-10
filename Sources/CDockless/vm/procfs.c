// /proc for the VM's processes (sys/ keeps the rest: meminfo, cpuinfo, sys/...).
#include "vm.h"

static FILE *proc_file(const char *dir, int pid, const char *name, char *out);
static void maps_lines(FILE *f, proc_t *p, int smaps);
static uint64_t proc_rss_pages(proc_t *p);

static const char *proc_entries[] = {"cmdline", "comm", "environ", "maps", "smaps", "stat", "statm", "status", "cgroup", "mountinfo", "mounts", "oom_score_adj", "limits", NULL};
// /proc/thread-self/status: a file of the calling thread's own, so a sibling thread's lookup does not
// replace it before it is opened; beside the /proc directory (dir-threads/<tid>-status), not in it, where
// it would make a partial /proc/<pid>/task. Threads gone have theirs removed. proc_lock held.
static FILE *thread_file(const char *dir, int tid, char *out) {
  char d[4096];
  snprintf(d, sizeof d, "%s-threads", dir);
  mkdir(d, 0700);
  DIR *dd = opendir(d);
  struct dirent *de;
  while (dd && (de = readdir(dd))) {
    int t = atoi(de->d_name), live = 0;
    if (t <= 0) continue;
    for (int i = 0; !live && i < MAXPROC; i++) for (vtask_t *k = procs[i] ? procs[i]->tasks : NULL; k && !live; k = k->next) live = k->tid == t;
    if (!live) { char x[4096]; snprintf(x, sizeof x, "%s/%s", d, de->d_name); unlink(x); }
  }
  if (dd) closedir(dd);
  snprintf(out, 4096, "%s/%d-status", d, tid);
  unlink(out);
  int fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  return fd < 0 ? NULL : fdopen(fd, "w");
}

static FILE *proc_file(const char *dir, int pid, const char *name, char *out) {
  int known = !strcmp(name, "x");
  for (int k = 0; !known && proc_entries[k]; k++) known = !strcmp(name, proc_entries[k]);
  if (!known) return NULL;  // nothing else is made, so no name reaches the host path
  snprintf(out, 4096, "%s/%d", dir, pid);
  mkdir(out, 0700);
  snprintf(out, 4096, "%s/%d/%s", dir, pid, name);
  unlink(out);
  return fopen(out, "w");
}

static void maps_lines(FILE *f, proc_t *p, int smaps) {
  mm_t *m = p->mm;
  if (!m) return;
  pthread_mutex_lock(&m->lock);
  for (vma_t *v = m->vmas; v; v = v->next) {
    char path[4096] = "";
    if (v->fd >= 0) { char h[4096]; if (sys_fd_path(v->fd, h) >= 0) sys_host_to_guest(h, path, sizeof path); }
    else if (v->start <= STACK_TOP - 1 && v->end >= STACK_TOP) strcpy(path, "[stack]");
    else if (v->start >= m->brk_base && v->start < PG_ROUND(m->brk_cur) + PG) strcpy(path, "[heap]");
    else if (v->tramp) strcpy(path, "[vdso]");
    fprintf(f, "%010llx-%010llx %c%c%c%c %08llx 00:00 0 %s%s\n", v->start, v->end, v->prot & PROT_READ ? 'r' : '-', v->prot & PROT_WRITE ? 'w' : '-',
            v->prot & PROT_EXEC ? 'x' : '-', v->flags & MAP_SHARED ? 's' : 'p', v->fd >= 0 ? v->off : 0, path[0] ? "                          " : "", path);
    if (!smaps) continue;
    uint64_t rss = 0, shared = 0;
    for (uint64_t va = v->start; va < v->end; va += PG) {
      uint64_t nx = pte_skip(m, va);  // no table here: as far as one is missing (a reservation of terabytes)
      if (nx != va) { va = nx - PG; continue; }
      if (!(va & (CH - 1)) && !chunk_of(m, va, NULL)) { va += CH - PG; continue; }
      uint64_t *e = pte_walk(m, m->root, va, 0);
      if (!has_frame(*e)) continue;
      rss++;
      if (*refs(CH_TRUNC((*e & PTE_ADDR) - RAM_IPA) + RAM_IPA) > 1) shared++;
    }
    fprintf(f, "Size: %llu kB\nKernelPageSize: 4 kB\nMMUPageSize: 4 kB\nRss: %llu kB\nPss: %llu kB\nShared_Clean: 0 kB\nShared_Dirty: %llu kB\n"
               "Private_Clean: 0 kB\nPrivate_Dirty: %llu kB\nReferenced: %llu kB\nAnonymous: %llu kB\nSwap: 0 kB\nSwapPss: 0 kB\nLocked: 0 kB\n",
            (v->end - v->start) / 1024, rss * 4, (rss - shared) * 4 + shared * 2, shared * 4, (rss - shared) * 4, rss * 4, v->fd >= 0 ? 0 : rss * 4);
  }
  pthread_mutex_unlock(&m->lock);
}

static uint64_t proc_rss_pages(proc_t *p) {
  uint64_t n = 0;
  if (!p->mm) return 0;
  for (vma_t *v = p->mm->vmas; v; v = v->next)
    for (uint64_t va16 = CH_TRUNC(v->start); va16 < v->end; va16 += CH) {
      uint64_t *e = pte_walk(p->mm, p->mm->root, va16, 0);
      if (!e) { va16 = pte_skip(p->mm, va16) - CH; continue; }
      for (int k = 0; k < 4; k++) if (has_frame(e[k])) n++;
    }
  return n;
}

static void stat_line(FILE *f, int pid, const char *comm, char state, int ppid, int pgid, int sid, int nth, uint64_t start_ns, uint64_t vsize, uint64_t rss) {
  fprintf(f, "%d (%.15s) %c %d %d %d 0 -1 4194304 0 0 0 0 0 0 0 0 20 0 %d 0 %llu %llu %llu 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
          pid, comm, state, ppid, pgid, sid, nth, start_ns / 10000000, vsize, rss);
}
static void status_lines(FILE *f, int pid, int tid, const char *comm, char state, int ppid, const uint32_t *u, const uint32_t *g, uint64_t rss_kb, int nth) {
  fprintf(f, "Name:\t%.15s\nState:\t%s\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nVmRSS:\t%llu kB\nThreads:\t%d\n",
          comm, state == 'Z' ? "Z (zombie)" : state == 'T' ? "T (stopped)" : "S (sleeping)", pid, tid, ppid, u[0], u[1], u[2], u[3], g[0], g[1], g[2], g[3], rss_kb, nth);
}
// the files whose contents are the same for every process
static int fixed_file(FILE *f, const char *name) {
  if (!strcmp(name, "cgroup")) fputs("0::/\n", f);
  else if (!strcmp(name, "mountinfo")) fputs("1 0 0:1 / / rw - overlay overlay rw\n", f);
  else if (!strcmp(name, "mounts")) fputs("overlay / overlay rw 0 0\n", f);
  else if (!strcmp(name, "oom_score_adj")) fputs("0\n", f);
  else if (!strcmp(name, "limits")) fputs("Limit                     Soft Limit           Hard Limit           Units\nMax open files            1048576              1048576              files\n", f);
  else return 0;
  return 1;
}

// another engine's process on the root (docker exec's, or the main one's): what it published of itself
// (vm/peers.c). Its memory, open files and working directory are that engine's: not shown.
static int peer_proc(const struct peer_view *v, const char *name, char *out, int follow, const char *dir) {
  int pid = v->pid;
  if (!name[0]) {
    snprintf(out, 4096, "%s/%d", dir, pid);
    mkdir(out, 0700);
    static const char *files[] = {"cmdline", "comm", "environ", "stat", "statm", "status", "cgroup", "mountinfo", "mounts"};
    for (unsigned k = 0; k < sizeof files / sizeof *files; k++) { char x[4096]; snprintf(x, sizeof x, "%s/%s", out, files[k]); int fd = open(x, O_CREAT | O_WRONLY, 0600); if (fd >= 0) close(fd); }
    return 0;
  }
  if (!strcmp(name, "exe") || !strcmp(name, "root")) {
    const char *target = name[0] == 'e' ? v->exe : "/";
    if (follow) return sys_resolve(target, out, 1);
    FILE *x = proc_file(dir, pid, "x", out);
    if (x) fclose(x);
    unlink(out);
    snprintf(out, 4096, "%s/%d/%s", dir, pid, name);
    unlink(out);
    return symlink(target, out) ? -2 : 0;
  }
  if (!strcmp(name, "cwd") || !strcmp(name, "fd") || !strncmp(name, "fd/", 3) || !strcmp(name, "maps") || !strcmp(name, "smaps")) return -13;
  FILE *f = proc_file(dir, pid, name, out);
  if (!f) return -2;
  int r = 0;
  if (!strcmp(name, "cmdline")) fwrite(v->cmdline, 1, v->cmdlen, f);
  else if (!strcmp(name, "environ")) {}
  else if (!strcmp(name, "comm")) fprintf(f, "%.15s\n", v->comm);
  else if (!strcmp(name, "stat")) stat_line(f, pid, v->comm, v->state, v->ppid, v->pgid, v->sid, v->nth, v->start_ns, 0, 0);
  else if (!strcmp(name, "statm")) fputs("0 0 0 0 0 0 0\n", f);
  else if (!strcmp(name, "status")) {  // (its fs ids not published: its effective ones, which they follow but by setfsuid)
    uint32_t u[4] = {v->uid[0], v->uid[1], v->uid[2], v->uid[1]}, g[4] = {v->gid[0], v->gid[1], v->gid[2], v->gid[1]};
    status_lines(f, pid, pid, v->comm, v->state, v->ppid, u, g, 0, v->nth);
  }
  else if (!fixed_file(f, name)) { unlink(out); r = -2; }
  fclose(f);
  return r;
}

int vm_proc(const char *guest, char *out, int follow, const char *dir) {
  if (!strcmp(guest, "/proc")) {  // the directory: one entry per live process, the other engines' on the root too
    pthread_mutex_lock(&proc_lock);
    for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->reaped) { char d[4096]; snprintf(d, sizeof d, "%s/%d", dir, procs[i]->pid); mkdir(d, 0700); }
    pthread_mutex_unlock(&proc_lock);
    static int others[4096];
    static pthread_mutex_t others_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&others_mu);
    int no = peer_pids(others, 4096);
    for (int k = 0; k < no; k++) { char d[4096]; snprintf(d, sizeof d, "%s/%d", dir, others[k]); mkdir(d, 0700); }
    DIR *dd = opendir(dir);
    struct dirent *de;
    while (dd && (de = readdir(dd))) {
      if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
      int n = atoi(de->d_name), live = 0;
      for (int k = 0; k < no && !live; k++) live = others[k] == n;
      pthread_mutex_lock(&proc_lock);
      live = live || proc_by_pid(n) != NULL;
      pthread_mutex_unlock(&proc_lock);
      if (live) continue;
      char d[4096]; snprintf(d, sizeof d, "%s/%s", dir, de->d_name);
      DIR *in = opendir(d); struct dirent *fe; char f[4096];
      while (in && (fe = readdir(in))) if (fe->d_name[0] != '.') { snprintf(f, sizeof f, "%s/%s", d, fe->d_name); unlink(f); }
      if (in) closedir(in);
      snprintf(f, sizeof f, "%s/fd", d); rmdir(f);
      rmdir(d);
    }
    if (dd) closedir(dd);
    pthread_mutex_unlock(&others_mu);
    strlcpy(out, dir, 4096);
    return 0;
  }
  const char *rest;
  int pid;
  vtask_t *thread = NULL;  // /proc/thread-self: the calling thread
  if (!strncmp(guest, "/proc/self", 10) && (!guest[10] || guest[10] == '/')) { pid = self ? self->proc->pid : 1; rest = guest + 10; }
  else if (!strncmp(guest, "/proc/thread-self", 17) && (!guest[17] || guest[17] == '/')) { pid = self ? self->proc->pid : 1; rest = guest + 17; thread = self; }
  else if (guest[6] >= '1' && guest[6] <= '9') { char *e; pid = (int)strtol(guest + 6, &e, 10); if (*e && *e != '/') return 1; rest = e; }
  else return 1;
  char name[256];
  strlcpy(name, *rest ? rest + 1 : "", sizeof name);
  for (size_t l = strlen(name); l && name[l - 1] == '/'; l--) name[l - 1] = 0;
  pthread_mutex_lock(&proc_lock);
  proc_t *p = proc_by_pid(pid);
  if (!p) {
    pthread_mutex_unlock(&proc_lock);
    struct peer_view v;
    return peer_find(pid, &v) ? peer_proc(&v, name, out, follow, dir) : -2;
  }
  int r = 0;
  FILE *f = NULL;
  const char *comm = p->name;
  int nth = p->ntasks, ppid = p->parent ? p->parent->pid : 0;
  if (!name[0]) {  // the process's directory
    snprintf(out, 4096, "%s/%d", dir, pid);
    mkdir(out, 0700);
    static const char *files[] = {"cmdline", "comm", "environ", "maps", "smaps", "stat", "statm", "status", "cgroup", "mountinfo", "mounts"};
    for (unsigned k = 0; k < sizeof files / sizeof *files; k++) { char x[4096]; snprintf(x, sizeof x, "%s/%s", out, files[k]); int fd = open(x, O_CREAT | O_WRONLY, 0600); if (fd >= 0) close(fd); }
  } else if (!strcmp(name, "exe") || !strcmp(name, "cwd") || !strcmp(name, "root")) {
    char target[4096];
    if (name[0] == 'e') strlcpy(target, p->exe, sizeof target);
    else if (name[0] == 'c' && p->gcwd[0] == '/') strlcpy(target, p->gcwd, sizeof target);
    else if (name[0] == 'c') sys_host_to_guest(p->cwd, target, sizeof target);
    else strcpy(target, "/");
    if (follow) { pthread_mutex_unlock(&proc_lock); return name[0] == 'c' ? (strlcpy(out, p->cwd, 4096), 0) : sys_resolve(target, out, 1); }
    proc_file(dir, pid, "x", out); unlink(out);
    snprintf(out, 4096, "%s/%d/%s", dir, pid, name);
    unlink(out);
    if (symlink(target, out)) r = -2;
  } else if (!strcmp(name, "fd") || !strncmp(name, "fd/", 3)) {
    char d[4096];
    snprintf(d, sizeof d, "%s/%d", dir, pid); mkdir(d, 0700);
    snprintf(d, sizeof d, "%s/%d/fd", dir, pid); mkdir(d, 0700);
    DIR *dd = opendir(d); struct dirent *de; char x[4096];
    while (dd && (de = readdir(dd))) if (de->d_name[0] != '.') { snprintf(x, sizeof x, "%s/%s", d, de->d_name); unlink(x); }
    if (dd) closedir(dd);
    for (int g = 0; p->files && g < p->files->n; g++) {
      int h = p->files->host[g];
      if (h < 0) continue;
      char target[4096];
      struct stat st;
      if (sys_fd_guest(h, target, sizeof target) >= 0) {}
      else snprintf(target, sizeof target, "%s:[%d]", !fstat(h, &st) && S_ISSOCK(st.st_mode) ? "socket" : "pipe", h);
      snprintf(x, sizeof x, "%s/%d", d, g);
      if (symlink(target, x)) {}
    }
    if (name[2] == '/') {
      int g = strspn(name + 3, "0123456789") == strlen(name + 3) && name[3] ? atoi(name + 3) : -1, h = fd_host(p, g);
      if (h < 0) r = -2;
      else if (follow) { int d = call_dup_locked(h); if (d < 0) r = -24; else snprintf(out, 4096, "/dev/fd/%d", d); }  // the open file itself, wherever it lives (even outside the root)
      else snprintf(out, 4096, "%s/%d", d, g);
    } else strlcpy(out, d, 4096);
  } else if ((f = thread && !strcmp(name, "status") ? thread_file(dir, thread->tid, out) : proc_file(dir, pid, name, out))) {
    if (!strcmp(name, "cmdline")) fwrite(p->cmdline ? p->cmdline : "", 1, p->cmdline ? p->cmdlen : 0, f);
    else if (!strcmp(name, "environ")) fwrite(p->environ ? p->environ : "", 1, p->environ ? p->envlen : 0, f);
    else if (!strcmp(name, "comm")) fprintf(f, "%.15s\n", comm);
    else if (!strcmp(name, "maps") || !strcmp(name, "smaps")) maps_lines(f, p, name[0] == 's');
    else if (!strcmp(name, "stat")) {
      uint64_t rss = proc_rss_pages(p), vsize = 0;
      for (vma_t *v = p->mm ? p->mm->vmas : NULL; v; v = v->next) vsize += v->end - v->start;
      stat_line(f, pid, comm, p->zombie ? 'Z' : p->stopped ? 'T' : 'S', ppid, p->pgid, p->sid, nth, p->start_ns, vsize, rss);
    } else if (!strcmp(name, "statm")) {
      uint64_t rss = proc_rss_pages(p), vsize = 0;
      for (vma_t *v = p->mm ? p->mm->vmas : NULL; v; v = v->next) vsize += v->end - v->start;
      fprintf(f, "%llu %llu 0 0 0 0 0\n", vsize / PG, rss);
    } else if (!strcmp(name, "status")) {
      pthread_mutex_lock(&dkl_ids_mu);  // (one state of its ids: a thread of it may be changing them)
      struct dkl_ids id = p->ids;
      pthread_mutex_unlock(&dkl_ids_mu);
      uint32_t u[4] = {id.r_uid, id.e_uid, id.s_uid, id.fs_uid}, g[4] = {id.r_gid, id.e_gid, id.s_gid, id.fs_gid};
      status_lines(f, pid, thread ? thread->tid : pid, comm, p->zombie ? 'Z' : p->stopped ? 'T' : 'S', ppid, u, g, proc_rss_pages(p) * 4, nth);
      // its signals, as Linux shows them after Threads: the first thread's pending and blocked, the
      // process's pending, those ignored and those caught; SigQ the signals queued for its real user (each
      // process's and each thread's, a signal once per queue), against RLIMIT_SIGPENDING (unlimited here)
      vtask_t *lead = thread ? thread : p->tasks;  // (thread-self's: the calling thread's own)
      for (vtask_t *k = p->tasks; k && !thread; k = k->next) if (k->tid == pid) { lead = k; break; }
      uint64_t tpnd = lead ? __atomic_load_n(&lead->pending, __ATOMIC_RELAXED) : 0, blk = lead ? __atomic_load_n(&lead->blocked, __ATOMIC_RELAXED) : 0;
      uint64_t shd = __atomic_load_n(&p->pending, __ATOMIC_RELAXED), ign = 0, cgt = 0;
      for (int k = 1; k <= 64; k++) {
        if (p->act[k].handler == 1) ign |= 1ull << (k - 1);  // SIG_IGN
        else if (p->act[k].handler) cgt |= 1ull << (k - 1);  // a handler (not SIG_DFL)
      }
      int queued = 0;
      for (int i = 0; i < MAXPROC; i++) {
        proc_t *q = procs[i];
        if (!q || q->reaped || __atomic_load_n(&q->ids.r_uid, __ATOMIC_RELAXED) != id.r_uid) continue;  // (one word of another's ids, read as it is)
        queued += __builtin_popcountll(__atomic_load_n(&q->pending, __ATOMIC_RELAXED));
        for (vtask_t *k = q->tasks; k; k = k->next) queued += __builtin_popcountll(__atomic_load_n(&k->pending, __ATOMIC_RELAXED));
      }
      fprintf(f, "SigQ:\t%d/18446744073709551615\nSigPnd:\t%016llx\nShdPnd:\t%016llx\nSigBlk:\t%016llx\nSigIgn:\t%016llx\nSigCgt:\t%016llx\n",
              queued, tpnd, shd, blk, ign, cgt);
      // its capabilities, the thread's (the first one's for the process, as Linux shows them), as setuid and its
      // kin left them (sys/identity.c); every one bounded, none ambient
      uint64_t ce = 0, cp = 0, ci = 0;
      if (lead) ids_caps(&lead->caps, &ce, &cp, &ci);
      fprintf(f, "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\nCapAmb:\t%016llx\n", ci, cp, ce, CAP_ALL, 0ull);
    } else if (!fixed_file(f, name)) { fclose(f); f = NULL; unlink(out); r = -2; }
    if (f) fclose(f);
  } else r = -2;
  pthread_mutex_unlock(&proc_lock);
  return r;
}
