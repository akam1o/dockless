// The terminal a container gets with -t: the caller's own, with dockless in its foreground. Darwin's line
// discipline does the work (echo, line editing, ^C); what Linux programs see of it is kept here: the
// foreground process group and session as guest ids, termios in Linux's layout, and the signals the
// line discipline sends dockless (^C, ^\, ^Z, a resize) passed on to the guest's foreground group. Without
// -t the guest has no terminal: terminal ioctls answer ENOTTY, as on Docker's pipes.
#include "vm.h"
#include <termios.h>
#include <sys/ioctl.h>
#include <dockless_testing.h>

static int tty_on;
static int fg_pgrp, tty_sid;  // guest ids; 0 until the container's first process exists
static struct termios saved;
static char tty_path[1024];
static dispatch_source_t sources[4];

static void restore(void) { tcsetattr(0, TCSANOW, &saved); }

// proc_lock held
static int fg_locked(void) {
  if (!tty_sid && init_proc) { tty_sid = init_proc->sid; fg_pgrp = init_proc->pgid; }
  return fg_pgrp;
}

static void forward(int sig) {
  pthread_mutex_lock(&proc_lock);
  int g = fg_locked();
  struct sinfo si = {0x80, 0, 0, 0, 0};  // SI_KERNEL: the terminal's
  for (int i = 0; g && i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == g) signal_proc_from(procs[i], sig, &si);
  pthread_mutex_unlock(&proc_lock);
}

// before the sandbox: stdin must be a terminal; it is put back as it was when dockless ends
int dkl_tty_open(void) {
  if (!isatty(0) || tcgetattr(0, &saved)) return -1;
  tty_on = 1;
  if (ttyname_r(0, tty_path, sizeof tty_path)) strlcpy(tty_path, "/dev/tty", sizeof tty_path);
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
const char *dkl_tty_path(void) { return tty_on ? tty_path : NULL; }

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
  if (!tty_on || !isatty(h)) { *r = -25; return 1; }  // ENOTTY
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
  int fg = fg_locked();
  switch (req) {
    case 0x540F: *(int32_t *)gx(arg) = fg; *r = 0; break;
    case 0x5429: *(int32_t *)gx(arg) = tty_sid; *r = 0; break;
    case 0x5410: {
      int g = *(int32_t *)gx(arg);
      int found = 0;
      for (int i = 0; i < MAXPROC && !found; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == g && procs[i]->sid == p->sid) found = 1;
      if (g <= 0) *r = -EINVAL;
      else if (p->sid != tty_sid) *r = -25;
      else if (!found) *r = -1;  // EPERM
      else if (p->pgid != fg && !(t->blocked & SIGBIT(22)) && !dropped(p, 22)) {
        // a background group taking the terminal stops, unless SIGTTOU is blocked or ignored (as shells do)
        for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == p->pgid) signal_proc_locked(procs[i], 22);
        *r = -4;
      } else { fg_pgrp = g; *r = 0; }
      break;
    }
    case 0x540E:  // TIOCSCTTY: a session leader takes the terminal
      if (p->sid != p->pid) *r = -1;
      else { tty_sid = p->sid; fg_pgrp = p->pgid; *r = 0; }
      break;
    case 0x5422: *r = p->sid == tty_sid ? 0 : -25; break;  // TIOCNOTTY: the terminal stays (no SIGHUP to send)
  }
  pthread_mutex_unlock(&proc_lock);
  return 1;
}

// a read of the terminal by a process outside the foreground group: SIGTTIN to its group, as Linux's
// line discipline does (EIO when that signal is blocked or ignored, or the group is orphaned)
int64_t vm_tty_read_check(vtask_t *t, int g) {
  if (!tty_on) return 0;
  proc_t *p = t->proc;
  pthread_mutex_lock(&proc_lock);
  int fg = fg_locked();
  int64_t r = 0;
  if (p->sid == tty_sid && p->pgid != fg && isatty(fd_host(p, g))) {
    if ((t->blocked & SIGBIT(21)) || dropped(p, 21) || pgrp_orphaned(p->pgid)) r = -5;
    else {
      for (int i = 0; i < MAXPROC; i++) if (procs[i] && !procs[i]->zombie && procs[i]->pgid == p->pgid) signal_proc_locked(procs[i], 21);
      r = -4;
    }
  }
  pthread_mutex_unlock(&proc_lock);
  return r;
}
