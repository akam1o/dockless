// The terminals of a container's processes: the one it gets with -t (the caller's own, with dockless in its
// foreground), and each docker exec -t's (a pty its client holds as its own controlling terminal: vm/exec.c).
// Darwin's line discipline does the work (echo, line editing, ^C); what Linux programs see of it is kept here:
// each terminal's foreground process group and session as guest ids, termios in Linux's layout, and the
// signals the line discipline sends (^C, ^\, ^Z, a resize) passed on to the guest's foreground group: dockless's
// own for its terminal, an exec's client's, which it hands on, for that one's. Without one the guest has no
// terminal: terminal ioctls answer ENOTTY, as on Docker's pipes.
#include "vm.h"
#include <termios.h>
#include <sys/ioctl.h>
#include <dockless_testing.h>

// [0] the engine's own (-t), named /dev/pts/0 inside as on Docker; the others execs', /dev/pts/1 on. Their
// sessions and groups under proc_lock; an entry made or let go under term_mu too (dkl_tty_path reads it so)
#define MAXTERM 64
static struct term {
  int used, index;
  dev_t rdev;
  int sid, fg;  // guest ids; 0 until a session has it (the engine's: the container's first process's)
  char path[1024];
} terms[MAXTERM];
static pthread_mutex_t term_mu = PTHREAD_MUTEX_INITIALIZER;
static struct termios saved;
static dispatch_source_t sources[4];

static void restore(void) { tcsetattr(0, TCSANOW, &saved); }

// the terminal host fd h is (proc_lock held), or NULL
static struct term *term_fd(int h) {
  struct stat st;
  if (h < 0 || !isatty(h) || fstat(h, &st)) return NULL;
  for (int k = 0; k < MAXTERM; k++) if (terms[k].used && terms[k].rdev == st.st_rdev) return &terms[k];
  return NULL;
}
// proc_lock held
static int fg_locked(struct term *tm) {
  if (tm == &terms[0] && !tm->sid && init_proc) { tm->sid = init_proc->sid; tm->fg = init_proc->pgid; }
  return tm->fg;
}

// proc_lock held
static void signal_group_locked(int g, int sig) {
  struct sinfo si = {0x80, 0, 0, 0, 0};  // SI_KERNEL: the terminal's
  for (int i = 0; g && i < MAXPROC; i++)
    if (procs[i] && !procs[i]->zombie && procs[i]->pgid == g && !init_shields_tty_locked(procs[i], sig)) signal_proc_from(procs[i], sig, &si);
}

static void forward(int sig) {
  pthread_mutex_lock(&proc_lock);
  signal_group_locked(fg_locked(&terms[0]), sig);
  pthread_mutex_unlock(&proc_lock);
}

// before the sandbox: stdin must be a terminal; it is put back as it was when dockless ends
int dkl_tty_open(void) {
  if (!isatty(0) || tcgetattr(0, &saved)) return -1;
  // the terminal this process's controlling one, for its line discipline's signals to come here: a monitor's
  // posix_spawn makes it a session's leader with the terminal open, which takes none by itself (taken
  // otherwise only by a host open of it, a guest's of /dev/tty, which not every program makes)
  if (tcgetpgrp(0) < 0) ioctl(0, TIOCSCTTY, 0);
  struct term *tm = &terms[0];
  if (ttyname_r(0, tm->path, sizeof tm->path)) strlcpy(tm->path, "/dev/tty", sizeof tm->path);
  struct stat st;
  if (!fstat(0, &st)) tm->rdev = st.st_rdev;
  tm->used = 1;
  atexit(restore);
  // Darwin's own status line (^T) and delayed suspend (^Y) are not Linux's
  struct termios t = saved;
  t.c_lflag |= NOKERNINFO;
  t.c_cc[VSTATUS] = t.c_cc[VDSUSP] = _POSIX_VDISABLE;
  tcsetattr(0, TCSANOW, &t);
  static const int sigs[4] = {SIGINT, SIGQUIT, SIGTSTP, SIGWINCH};  // Linux numbers 2, 3, 20, 28
  static const int lsigs[4] = {2, 3, 20, 28};
  for (int k = 0; k < 4; k++) {
    signal(sigs[k], SIG_IGN);  // dockless itself neither ends nor stops; the source still sees them
    sources[k] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, sigs[k], 0, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
    int ls = lsigs[k];
    dispatch_source_set_event_handler(sources[k], ^{ forward(ls); });
    dispatch_resume(sources[k]);
  }
  signal(SIGTTOU, SIG_IGN);  // termios changes go through even if the shell around dockless moved it to the background
  signal(SIGTTIN, SIG_IGN);
  return 0;
}

// The calling process's controlling terminal (host path), or NULL; off a task, the engine's own
const char *dkl_tty_path(void) {
  int sid = self && self->proc ? self->proc->sid : 0;
  const char *r = NULL;
  pthread_mutex_lock(&term_mu);
  if (sid) {
    for (int k = 0; k < MAXTERM && !r; k++) if (terms[k].used && terms[k].sid == sid) r = terms[k].path;
    if (!r && terms[0].used && !terms[0].sid && (!init_proc || init_proc->sid == sid)) r = terms[0].path;  // (not yet claimed: the first process's)
  } else if (terms[0].used) r = terms[0].path;
  pthread_mutex_unlock(&term_mu);
  return r;
}
// a terminal's host path by its number inside (/dev/pts/N), or NULL
const char *dkl_tty_by_index(int n) {
  const char *r = NULL;
  pthread_mutex_lock(&term_mu);
  for (int k = 0; k < MAXTERM && !r; k++) if (terms[k].used && terms[k].index == n) r = terms[k].path;
  pthread_mutex_unlock(&term_mu);
  return r;
}
// a terminal's number inside by its host path or device (path NULL: by rdev); -1 for none
int dkl_tty_index(const char *path, dev_t rdev) {
  int r = -1;
  pthread_mutex_lock(&term_mu);
  for (int k = 0; k < MAXTERM && r < 0; k++)
    if (terms[k].used && (path ? !strcmp(terms[k].path, path) : terms[k].rdev == rdev)) r = terms[k].index;
  pthread_mutex_unlock(&term_mu);
  return r;
}

// An exec's terminal (vm/exec.c): host fd h, the session of its new process sid (its group too) taking it
// (proc_lock held). The entry for a pty whose last session ended is taken again; -1 when none is left
int vm_tty_attach(int h, int sid) {
  struct stat st;
  if (!isatty(h) || fstat(h, &st)) return -1;
  pthread_mutex_lock(&term_mu);
  int at = -1;
  for (int k = 1; k < MAXTERM && at < 0; k++) if (terms[k].used && terms[k].rdev == st.st_rdev) at = k;
  for (int k = 1; k < MAXTERM && at < 0; k++) if (!terms[k].used) at = k;
  if (at < 0) { pthread_mutex_unlock(&term_mu); return -1; }
  struct term *tm = &terms[at];
  if (!tm->used) {  // the lowest number free, as devpts gives them
    int n = 1;
    for (int busy = 1; busy; n += busy) { busy = 0; for (int k = 0; k < MAXTERM; k++) if (terms[k].used && terms[k].index == n) busy = 1; }
    tm->index = n;
  }
  tm->rdev = st.st_rdev;
  char p[MAXPATHLEN];  // (its name as the host gives it for the fd: ttyname_r looks in /dev, which the sandbox keeps from it)
  if (fcntl(h, F_GETPATH, p) < 0 && ttyname_r(h, p, sizeof p)) p[0] = 0;
  strlcpy(tm->path, p, sizeof tm->path);
  tm->sid = tm->fg = sid;
  tm->used = 1;
  pthread_mutex_unlock(&term_mu);
  return at;
}
// the exec's done with it (proc_lock held): let go unless a process of its session is still there
void vm_tty_detach(int at) {
  if (at <= 0 || at >= MAXTERM || !terms[at].used) return;
  for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->sid == terms[at].sid) return;
  pthread_mutex_lock(&term_mu);
  terms[at].used = 0;
  pthread_mutex_unlock(&term_mu);
}
void vm_tty_session_ended(int sid) {
  for (int k = 1; k < MAXTERM; k++) if (terms[k].used && terms[k].sid == sid) vm_tty_detach(k);
}
// what an exec's client hands on (proc_lock held): a signal the line discipline sent it for the terminal's
// foreground group, or its hangup (the pty's other end closed): SIGHUP and SIGCONT to the session's
// leader, SIGHUP to the foreground group, as Linux's tty_vhangup sends them
void vm_tty_signal(int at, int sig, int hangup) {
  if (at <= 0 || at >= MAXTERM || !terms[at].used) return;
  struct term *tm = &terms[at];
  if (!hangup) { signal_group_locked(tm->fg, sig); return; }
  struct sinfo si = {0x80, 0, 0, 0, 0};
  proc_t *lead = proc_by_pid(tm->sid);
  if (lead && !lead->zombie && lead->sid == tm->sid) { signal_proc_from(lead, 1, &si); signal_proc_from(lead, 18, &si); }
  if (tm->fg != tm->sid) signal_group_locked(tm->fg, 1);
}

// ---- termios: Linux's arm64 layout (4 flag words, c_line, 19 control characters; termios2 adds the
// speeds) against Darwin's
struct ltermios { uint32_t iflag, oflag, cflag, lflag; uint8_t line, cc[19]; uint32_t ispeed, ospeed; };
static const struct { uint32_t l; unsigned long d; } iflags[] = {
  {01, IGNBRK}, {02, BRKINT}, {04, IGNPAR}, {010, PARMRK}, {020, INPCK}, {040, ISTRIP}, {0100, INLCR}, {0200, IGNCR},
  {0400, ICRNL}, {02000, IXON}, {04000, IXANY}, {010000, IXOFF}, {020000, IMAXBEL}, {040000, IUTF8}};
static const struct { uint32_t l; unsigned long d; } oflags[] = {
  {01, OPOST}, {04, ONLCR}, {010, OCRNL}, {020, ONOCR}, {040, ONLRET}, {0100, OFILL}, {0200, OFDEL}, {014000, OXTABS}};
static const struct { uint32_t l; unsigned long d; } cflags[] = {
  {0100, CSTOPB}, {0200, CREAD}, {0400, PARENB}, {01000, PARODD}, {02000, HUPCL}, {04000, CLOCAL}, {020000000000, CRTSCTS}};
static const struct { uint32_t l; unsigned long d; } lflags[] = {
  {01, ISIG}, {02, ICANON}, {010, ECHO}, {020, ECHOE}, {040, ECHOK}, {0100, ECHONL}, {0200, NOFLSH}, {0400, TOSTOP},
  {01000, ECHOCTL}, {02000, ECHOPRT}, {04000, ECHOKE}, {010000, FLUSHO}, {040000, PENDIN}, {0100000, IEXTEN}};
// Linux's control character slots, and Darwin's for each (-1: none)
static const int ccmap[19] = {VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, -1, VSTART, VSTOP, VSUSP, VEOL, VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2, -1, -1};
static const speed_t speeds[] = {0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400};
static const speed_t hispeeds[] = {57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000};  // 0x1001...
#define N(a) (sizeof(a) / sizeof((a)[0]))

static uint32_t lspeed(speed_t s) {
  for (unsigned k = 0; k < N(speeds); k++) if (speeds[k] == s) return k;
  for (unsigned k = 0; k < N(hispeeds); k++) if (hispeeds[k] == s) return 0x1001 + k;
  return 0xf;  // B38400
}
static speed_t dspeed(uint32_t c) {
  c &= 0x100f;
  if (c < 16) return speeds[c];
  return c - 0x1001 < N(hispeeds) ? hispeeds[c - 0x1001] : 38400;
}
static void to_linux(const struct termios *d, struct ltermios *l) {
  memset(l, 0, sizeof *l);
  for (unsigned k = 0; k < N(iflags); k++) if (d->c_iflag & iflags[k].d) l->iflag |= iflags[k].l;
  for (unsigned k = 0; k < N(oflags); k++) if ((d->c_oflag & oflags[k].d) == oflags[k].d) l->oflag |= oflags[k].l;
  for (unsigned k = 0; k < N(cflags); k++) if ((d->c_cflag & cflags[k].d) == cflags[k].d) l->cflag |= cflags[k].l;
  for (unsigned k = 0; k < N(lflags); k++) if (d->c_lflag & lflags[k].d) l->lflag |= lflags[k].l;
  l->cflag |= (uint32_t)((d->c_cflag & CSIZE) >> 4);  // CS5..CS8: 0x000..0x300 on Darwin, 0..060 on Linux
  l->cflag |= lspeed(cfgetospeed(d));
  for (int k = 0; k < 19; k++) {
    if (ccmap[k] < 0) continue;
    cc_t v = d->c_cc[ccmap[k]];
    l->cc[k] = (k != 5 && k != 6 && v == _POSIX_VDISABLE) ? 0 : v;  // disabled: 0xff on Darwin, 0 on Linux
  }
  l->ispeed = (uint32_t)cfgetispeed(d);
  l->ospeed = (uint32_t)cfgetospeed(d);
}
static void to_darwin(const struct ltermios *l, struct termios *d) {
  // flags Darwin has and Linux does not keep what they were; the rest follows the guest
  unsigned long ki = 0, ko = 0, kc = 0, kl = 0;
  for (unsigned k = 0; k < N(iflags); k++) ki |= iflags[k].d;
  for (unsigned k = 0; k < N(oflags); k++) ko |= oflags[k].d;
  for (unsigned k = 0; k < N(cflags); k++) kc |= cflags[k].d;
  for (unsigned k = 0; k < N(lflags); k++) kl |= lflags[k].d;
  d->c_iflag &= ~ki; d->c_oflag &= ~ko; d->c_cflag &= ~(kc | CSIZE); d->c_lflag &= ~kl;
  for (unsigned k = 0; k < N(iflags); k++) if (l->iflag & iflags[k].l) d->c_iflag |= iflags[k].d;
  for (unsigned k = 0; k < N(oflags); k++) if ((l->oflag & oflags[k].l) == oflags[k].l) d->c_oflag |= oflags[k].d;
  for (unsigned k = 0; k < N(cflags); k++) if (l->cflag & cflags[k].l) d->c_cflag |= cflags[k].d;
  for (unsigned k = 0; k < N(lflags); k++) if (l->lflag & lflags[k].l) d->c_lflag |= lflags[k].d;
  d->c_cflag |= ((unsigned long)(l->cflag & 060)) << 4;
  d->c_lflag |= NOKERNINFO;
  for (int k = 0; k < 19; k++) {
    if (ccmap[k] < 0) continue;
    d->c_cc[ccmap[k]] = (k != 5 && k != 6 && l->cc[k] == 0) ? _POSIX_VDISABLE : l->cc[k];
  }
  cfsetspeed(d, dspeed(l->cflag));
}
// tests only (dockless_testing.h): the conversions above, on the same layout
_Static_assert(sizeof(struct ltermios) == sizeof(struct dkl_test_ltermios), "termios2 layout");
void dkl_test_termios_to_linux(const struct termios *d, struct dkl_test_ltermios *l) { to_linux(d, (struct ltermios *)l); }
void dkl_test_termios_to_darwin(const struct dkl_test_ltermios *l, struct termios *d) { to_darwin((const struct ltermios *)l, d); }
uint32_t dkl_test_lspeed(speed_t s) { return lspeed(s); }
speed_t dkl_test_dspeed(uint32_t c) { return dspeed(c); }

// ---- ioctls on a terminal: 1 when req is one (its result in *r), 0 to let sys/ have it
int vm_tty_ioctl(vtask_t *t, int h, unsigned long req, uint64_t arg, int64_t *r) {
  switch (req) {
    case 0x5401: case 0x5402: case 0x5403: case 0x5404:              // TCGETS, TCSETS, TCSETSW, TCSETSF
    case 0x802c542a: case 0x402c542b: case 0x402c542c: case 0x402c542d:  // the termios2 forms
    case 0x5409: case 0x540A: case 0x540B: case 0x540C: case 0x540D: case 0x540E:  // TCSBRK, TCXONC, TCFLSH, TIOCEXCL, TIOCNXCL, TIOCSCTTY
    case 0x540F: case 0x5410: case 0x5411: case 0x5412: case 0x5413: case 0x5414:  // TIOC[GS]PGRP, TIOCOUTQ, TIOCSTI, TIOC[GS]WINSZ
    case 0x5422: case 0x5429: case 0x5425: case 0x5426: case 0x5427: case 0x5428:  // TIOCNOTTY, TIOCGSID, TCSBRKP, TIOCSBRK, TIOCCBRK
      break;
    default: return 0;
  }
  pthread_mutex_lock(&proc_lock);
  int known = term_fd(h) != NULL;
  pthread_mutex_unlock(&proc_lock);
  if (!known) { *r = -25; return 1; }  // ENOTTY: not one of the container's terminals
  proc_t *p = t->proc;
  int two = (req >> 16) == 0x802c || (req >> 16) == 0x402c;
  size_t lsz = two ? 44 : 36;
  switch (req) {
    case 0x5401: case 0x802c542a: {
      struct termios d;
      if (tcgetattr(h, &d)) { *r = -sys_lerr(errno); return 1; }
      if (user_ok(p->mm, arg, lsz)) { *r = -EFAULT; return 1; }
      struct ltermios l;
      to_linux(&d, &l);
      memcpy((void *)gx(arg), &l, lsz);
      *r = 0; return 1;
    }
    case 0x5402: case 0x5403: case 0x5404: case 0x402c542b: case 0x402c542c: case 0x402c542d: {
      struct termios d;
      struct ltermios l = {0};
      if (user_ok(p->mm, arg, lsz)) { *r = -EFAULT; return 1; }
      memcpy(&l, (void *)gx(arg), lsz);
      if (tcgetattr(h, &d)) { *r = -sys_lerr(errno); return 1; }
      to_darwin(&l, &d);
      if (two && l.ospeed) cfsetspeed(&d, l.ospeed);
      int k = req & 0xff;  // 02/2b now, 03/2c after output drains, 04/2d after that and flushing input
      int when = (k == 0x03 || k == 0x2c) ? TCSADRAIN : (k == 0x04 || k == 0x2d) ? TCSAFLUSH : TCSANOW;
      *r = tcsetattr(h, when, &d) ? -sys_lerr(errno) : 0;
      return 1;
    }
    case 0x5409: case 0x5425: *r = (arg ? tcdrain(h) : tcsendbreak(h, 0)) ? -sys_lerr(errno) : 0; return 1;
    case 0x540A: *r = arg > 3 ? -EINVAL : tcflow(h, (int)arg + 1) ? -sys_lerr(errno) : 0; return 1;  // TCOOFF.. are 0..3, Darwin's 1..4
    case 0x540B: *r = arg > 2 ? -EINVAL : tcflush(h, (int)arg + 1) ? -sys_lerr(errno) : 0; return 1;  // TCIFLUSH.. likewise
    case 0x5411: {
      int v;
      if (ioctl(h, TIOCOUTQ, &v) < 0) { *r = -sys_lerr(errno); return 1; }
      if (user_ok(p->mm, arg, 4)) { *r = -EFAULT; return 1; }
      *(int32_t *)gx(arg) = v; *r = 0; return 1;
    }
    case 0x5412: *r = -1; return 1;  // TIOCSTI: EPERM, as for an unprivileged Linux process
    case 0x5413: case 0x5414: {
      if (user_ok(p->mm, arg, sizeof(struct winsize))) { *r = -EFAULT; return 1; }
      *r = ioctl(h, req == 0x5413 ? TIOCGWINSZ : TIOCSWINSZ, (void *)gx(arg)) < 0 ? -sys_lerr(errno) : 0;
      return 1;
    }
    case 0x540C: case 0x540D: case 0x5426: case 0x5427: case 0x5428: *r = 0; return 1;
  }
  // the guest's job control: which group is in the foreground, of which session
  if (req != 0x540E && req != 0x5422 && user_ok(p->mm, arg, 4)) { *r = -EFAULT; return 1; }
  pthread_mutex_lock(&proc_lock);
  struct term *tm = term_fd(h);
  if (!tm) { pthread_mutex_unlock(&proc_lock); *r = -25; return 1; }  // (a terminal none of the container's is)
  int fg = fg_locked(tm);
  switch (req) {
    case 0x540F: *(int32_t *)gx(arg) = fg; *r = 0; break;
    case 0x5429: *(int32_t *)gx(arg) = tm->sid; *r = 0; break;
    case 0x5410: {
      int g = *(int32_t *)gx(arg);
      int found = 0;
      for (int i = 0; i < MAXPROC && !found; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == g && procs[i]->sid == p->sid) found = 1;
      if (g <= 0) *r = -EINVAL;
      else if (p->sid != tm->sid) *r = -25;
      else if (!found) *r = -1;  // EPERM
      else if (p->pgid != fg && !(t->blocked & SIGBIT(22)) && !dropped(p, 22)) {
        // a background group taking the terminal stops, unless SIGTTOU is blocked or ignored (as shells do)
        for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == p->pgid) signal_proc_locked(procs[i], 22);
        *r = -4;
      } else { tm->fg = g; *r = 0; }
      break;
    }
    case 0x540E:  // TIOCSCTTY: a session leader takes the terminal
      if (p->sid != p->pid) *r = -1;
      else { tm->sid = p->sid; tm->fg = p->pgid; *r = 0; }
      break;
    case 0x5422: *r = p->sid == tm->sid ? 0 : -25; break;  // TIOCNOTTY: the terminal stays (no SIGHUP to send)
  }
  pthread_mutex_unlock(&proc_lock);
  return 1;
}

// a read of the terminal by a process outside the foreground group: SIGTTIN to its group, as Linux's
// line discipline does (EIO when that signal is blocked or ignored, or the group is orphaned)
int64_t vm_tty_read_check(vtask_t *t, int g) {
  proc_t *p = t->proc;
  int h = fd_host(p, g);
  if (h < 0 || h >= MAXHOSTFD || !isatty(h)) return 0;
  pthread_mutex_lock(&proc_lock);
  struct term *tm = term_fd(h);
  int fg = tm ? fg_locked(tm) : 0;
  int64_t r = 0;
  if (tm && p->sid == tm->sid && p->pgid != fg) {
    if ((t->blocked & SIGBIT(21)) || dropped(p, 21) || pgrp_orphaned(p->pgid)) r = -5;
    else {
      for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == p->pgid) signal_proc_locked(procs[i], 21);
      r = -4;
    }
  }
  pthread_mutex_unlock(&proc_lock);
  return r;
}
