// eventfd (a pipe and a counter), timerfd (an eventfd a dispatch timer counts on) and epoll on kqueue.
#include "sys.h"

static uint64_t clock_ns(int clock);
static void its_put(int64_t *o, uint64_t interval, uint64_t remaining);

struct efds_entry efds[MAXEFD];
int nefd;
pthread_mutex_t efd_lock = PTHREAD_MUTEX_INITIALIZER;
int efd_index(int fd) { for (int i = 0; i < nefd; i++) if (efds[i].rfd == fd) return i; return -1; }

int64_t do_eventfd(unsigned init, int flags) {
  int p[2];
  if (pipe(p) < 0) return R(-1);
  fcntl(p[0], F_SETFL, O_NONBLOCK); fcntl(p[1], F_SETFL, O_NONBLOCK);
  fcntl(p[1], F_SETFD, FD_CLOEXEC);
  if (flags & 02000000) fcntl(p[0], F_SETFD, FD_CLOEXEC);
  pthread_mutex_lock(&efd_lock);
  int i = -1;
  for (int k = 0; k < nefd; k++) if (efds[k].rfd < 0) { i = k; break; }
  if (i < 0) { if (nefd == MAXEFD) { pthread_mutex_unlock(&efd_lock); close(p[0]); close(p[1]); return -24; } i = nefd++; }
  efds[i].timer = NULL;
  efds[i].rfd = p[0]; efds[i].wfd = p[1]; efds[i].sem = flags & 1; efds[i].nonblock = (flags & 04000) != 0; efds[i].count = init;
  if (init) { char b = 1; write(p[1], &b, 1); }
  pthread_mutex_unlock(&efd_lock);
  return p[0];
}
int64_t eventfd_write(int i, const void *buf, size_t n) {
  if (n < 8) return -22;
  uint64_t v; memcpy(&v, buf, 8);
  if (v == ~0ull) return -22;
  pthread_mutex_lock(&efd_lock);
  if (efds[i].timer) { pthread_mutex_unlock(&efd_lock); return -22; }  // a timerfd is not written to
  efds[i].count += v;
  char b = 1;
  if (v) write(efds[i].wfd, &b, 1);
  pthread_mutex_unlock(&efd_lock);
  return 8;
}
int64_t eventfd_read(int i, void *buf, size_t n) {
  if (n < 8) return -22;
  for (;;) {
    pthread_mutex_lock(&efd_lock);
    if (efds[i].count) {
      uint64_t v = efds[i].sem ? 1 : efds[i].count;
      efds[i].count -= v;
      char drain[256];
      if (!efds[i].count) while (read(efds[i].rfd, drain, sizeof drain) > 0) {}
      pthread_mutex_unlock(&efd_lock);
      memcpy(buf, &v, 8);
      return 8;
    }
    int rfd = efds[i].rfd, nb = efds[i].nonblock;
    pthread_mutex_unlock(&efd_lock);
    if (nb) return -11;
    struct pollfd pf = {rfd, POLLIN, 0};
    if (poll(&pf, 1, -1) < 0 && errno == EINTR) return -4;
  }
}

static uint64_t clock_ns(int clock) {
  struct timespec ts;
  clock_gettime(clock == 0 || clock == 8 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);  // REALTIME(_ALARM); the rest monotonic
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
int64_t do_timerfd_create(int clock, int flags) {
  if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9) return -22;  // REALTIME, MONOTONIC, BOOTTIME and the alarms
  if (flags & ~(04000 | 02000000)) return -22;
  int64_t fd = do_eventfd(0, flags & (04000 | 02000000));
  if (fd < 0) return fd;
  pthread_mutex_lock(&efd_lock);
  int i = efd_index((int)fd);
  efds[i].clock = clock; efds[i].next_ns = efds[i].interval_ns = 0;
  efds[i].timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
  int rfd = efds[i].rfd;
  dispatch_source_t self_timer = efds[i].timer;
  dispatch_source_set_event_handler(efds[i].timer, ^{
    pthread_mutex_lock(&efd_lock);
    int k = efd_index(rfd);
    if (k >= 0 && efds[k].timer == self_timer && efds[k].next_ns) {  // (the fd number may be another's by now)
      // every period that has passed counts, however many dispatch folded into this one call
      uint64_t now = clock_ns(efds[k].clock), n = 1;
      if (efds[k].interval_ns) {
        if (now > efds[k].next_ns) n += (now - efds[k].next_ns) / efds[k].interval_ns;
        efds[k].next_ns += n * efds[k].interval_ns;
      } else {
        efds[k].next_ns = 0;
        dispatch_source_set_timer(efds[k].timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
      }
      efds[k].count += n;
      char b = 1;
      write(efds[k].wfd, &b, 1);
    }
    pthread_mutex_unlock(&efd_lock);
  });
  dispatch_source_set_timer(efds[i].timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
  dispatch_resume(efds[i].timer);
  pthread_mutex_unlock(&efd_lock);
  return fd;
}
// itimerspec: interval {sec, nsec}, value {sec, nsec}
static void its_put(int64_t *o, uint64_t interval, uint64_t remaining) {
  o[0] = (int64_t)(interval / 1000000000ull); o[1] = (int64_t)(interval % 1000000000ull);
  o[2] = (int64_t)(remaining / 1000000000ull); o[3] = (int64_t)(remaining % 1000000000ull);
}
int64_t do_timerfd_settime(int fd, int flags, const int64_t *nvp, int64_t *old) {
  int64_t nv[4];
  memcpy(nv, nvp, sizeof nv);  // read before old is written: they may be the same structure
  pthread_mutex_lock(&efd_lock);
  int i = efd_index(fd);
  if (i < 0 || !efds[i].timer) { pthread_mutex_unlock(&efd_lock); return -22; }
  uint64_t now = clock_ns(efds[i].clock);
  if (old) its_put(old, efds[i].interval_ns, efds[i].next_ns > now ? efds[i].next_ns - now : efds[i].next_ns ? 1 : 0);
  if (nv[1] < 0 || nv[1] >= 1000000000 || nv[3] < 0 || nv[3] >= 1000000000 || nv[0] < 0 || nv[2] < 0) { pthread_mutex_unlock(&efd_lock); return -22; }
  uint64_t value = (uint64_t)nv[2] * 1000000000ull + (uint64_t)nv[3], interval = (uint64_t)nv[0] * 1000000000ull + (uint64_t)nv[1];
  efds[i].interval_ns = interval;
  if (!value) {
    efds[i].next_ns = 0;
    dispatch_source_set_timer(efds[i].timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
  } else {
    uint64_t next = flags & 1 ? value : now + value;  // TFD_TIMER_ABSTIME: the deadline as given
    efds[i].count = 0;
    if (next <= now && interval) {  // a periodic one whose start is past: the periods since count, its cadence kept
      uint64_t n = (now - next) / interval + 1;
      efds[i].count = n;
      next += n * interval;
    }
    uint64_t delay = next > now ? next - now : 0;
    efds[i].next_ns = next;
    dispatch_time_t start = dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay);
    if ((flags & 1) && (efds[i].clock == 0 || efds[i].clock == 8)) {  // an absolute wall-clock deadline follows the wall clock
      struct timespec ts = {(time_t)(next / 1000000000ull), (long)(next % 1000000000ull)};
      start = dispatch_walltime(&ts, 0);
    }
    dispatch_source_set_timer(efds[i].timer, start, interval ? interval : DISPATCH_TIME_FOREVER, 0);
  }
  // a re-armed timer starts from the expirations counted above (none, unless its periods already ran)
  if (!value) efds[i].count = 0;
  char drain[256];
  while (read(efds[i].rfd, drain, sizeof drain) > 0) {}
  if (efds[i].count) { char b = 1; write(efds[i].wfd, &b, 1); }
  pthread_mutex_unlock(&efd_lock);
  return 0;
}
int64_t do_timerfd_gettime(int fd, int64_t *cur) {
  pthread_mutex_lock(&efd_lock);
  int i = efd_index(fd);
  if (i < 0 || !efds[i].timer) { pthread_mutex_unlock(&efd_lock); return -22; }
  uint64_t now = clock_ns(efds[i].clock);
  its_put(cur, efds[i].interval_ns, efds[i].next_ns > now ? efds[i].next_ns - now : efds[i].next_ns ? 1 : 0);
  pthread_mutex_unlock(&efd_lock);
  return 0;
}

int64_t do_epoll_ctl(int ep, int op, int fd, struct lepoll_event *ev) {
  struct kevent k[2];
  int n = 0;
  if (op == 2) {  // DEL
    EV_SET(&k[0], fd, EVFILT_READ, EV_DELETE, 0, 0, 0);
    EV_SET(&k[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, 0);
    kevent(ep, &k[0], 1, NULL, 0, NULL);
    kevent(ep, &k[1], 1, NULL, 0, NULL);
    return 0;
  }
  uint32_t e = ev->events;
  unsigned short extra = ((e & EPOLLET) ? EV_CLEAR : 0) | ((e & EPOLLONESHOT) ? EV_ONESHOT : 0);
  void *ud = (void *)ev->data;
  struct kevent m[4], got[4];
  int nm = 0;
  if (op == 3) {  // MOD: both go, and what is wanted is added afresh (EV_ADD on a knote that exists keeps its
    // old EV_CLEAR and EV_ONESHOT, so EPOLLET and EPOLLONESHOT would not change); in one call, so that
    // a wait on another thread has the shortest window in which the fd is not registered
    EV_SET(&m[nm++], fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, 0);
    EV_SET(&m[nm++], fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, 0);
  }
  if (e & (EPOLLIN | EPOLLPRI | EPOLLRDHUP)) EV_SET(&k[n++], fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_RECEIPT | extra, 0, 0, ud);
  if (e & EPOLLOUT) EV_SET(&k[n++], fd, EVFILT_WRITE, EV_ADD | EV_ENABLE | EV_RECEIPT | extra, 0, 0, ud);
  for (int i = 0; i < n; i++) m[nm++] = k[i];
  if (!nm) return 0;
  // EV_RECEIPT: every change answers in got (a delete of nothing too) rather than stopping the rest
  int r = kevent(ep, m, nm, got, nm, NULL);
  if (r < 0) return R(-1);
  for (int i = 0; i < r; i++) if ((got[i].flags & EV_ERROR) && got[i].data && !(got[i].flags & EV_DELETE)) return -lerr((int)got[i].data);
  return 0;
}

int64_t do_epoll_wait(int ep, struct lepoll_event *out, int max, int ms) {
  struct kevent k[256];
  if (max > 256) max = 256;
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
  int n = kevent(ep, NULL, 0, k, max, ms < 0 ? NULL : &ts);
  if (n < 0) return R(-1);
  int m = 0;
  for (int i = 0; i < n; i++) {
    uint32_t ev = 0;
    if (k[i].flags & EV_ERROR) { ev = EPOLLERR; }
    else if (k[i].filter == EVFILT_READ) { ev = EPOLLIN; if (k[i].flags & EV_EOF) ev |= EPOLLHUP | EPOLLRDHUP; }
    else if (k[i].filter == EVFILT_WRITE) { ev = EPOLLOUT; if (k[i].flags & EV_EOF) ev |= EPOLLHUP | EPOLLERR; }
    int j;
    for (j = 0; j < m; j++) if (out[j].data == (uint64_t)k[i].udata && out[j].pad == (uint32_t)k[i].ident) break;
    if (j == m) { out[m].events = 0; out[m].data = (uint64_t)k[i].udata; out[m].pad = (uint32_t)k[i].ident; m++; }
    out[j].events |= ev;
  }
  for (int j = 0; j < m; j++) out[j].pad = 0;
  return m;
}
