// One ALSA card per engine. proc_lock and mm locks precede lock. Pin the
// open across each ioctl, dropping lock for every guest copy and wait.
#include "snd.h"
#include <math.h>

#define BAD_STATE (-77)  // Linux EBADFD
#define AGAIN (-11)
#define NS 1000000000ull
#define CTL_SLOTS 64
#define SLOTS (2 * SUBSTREAMS + CTL_SLOTS)
struct stream {
  int node, h, w, slot, ready, subscribed;
  int wake[2];
  dev_t dev;
  ino_t ino;
  sobj_t *pages[3]; // data, status and control
  struct pcm_page *status;
  struct pcm_control *control;
  struct pcm_config cfg;
  struct sw sw;
  struct pcm_time trigger;
  int state, started;
  uint64_t hw, peak, last, fraction, completed;
  unsigned generation;
};
static struct stream streams[SLOTS];
static _Atomic unsigned char index_of[MAXHOSTFD], access_of[MAXHOSTFD];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int enabled, fake, manual;
static uint64_t fake_ns;
static int64_t mixer[] = {100, 1, 100, 1};
static int dump = -1, dump_slot = -1;
static uint32_t dump_bytes;
static int16_t recorded[16384];
static unsigned recorded_count;
static float test_input;

static struct stream *lookup(int h) {
  int i = (unsigned)h < MAXHOSTFD ? index_of[h] : 0;
  return i ? &streams[i-1] : NULL;
}
int snd_fd_node(int h) {
  pthread_mutex_lock(&lock);
  struct stream *p = lookup(h);
  int node = p ? p->node : 0;
  pthread_mutex_unlock(&lock);
  return node;
}
int snd_pcm_fd(int h) {
  int i = (unsigned)h < MAXHOSTFD ? index_of[h] : 0;
  return i && i <= 2 * SUBSTREAMS;
}
int snd_getfl(int h, int fl) {
  int a = (unsigned)h < MAXHOSTFD ? access_of[h] : 0;
  return a && fl >= 0 ? (fl & ~O_ACCMODE) | (a - 1) : fl;
}
const char *snd_pipe(struct stat *st) {
  if (!enabled || !S_ISFIFO(st->st_mode)) return NULL;
  int node = 0;
  pthread_mutex_lock(&lock);
  for (int j = 0; j < SLOTS; j++) {
    struct stream *p = streams + j;
    if (p->node && p->ino == st->st_ino && p->dev == st->st_dev) {
      *st = snd_nodes[node = p->node];
      break;
    }
  }
  pthread_mutex_unlock(&lock);
  return snd_paths[node];
}
static uint64_t now_ns(void) { return manual ? fake_ns : mono_ns(); }
static struct pcm_time stamp(struct stream *p) {
  if (manual || p->sw.clock) {
    uint64_t n = now_ns();
    return (struct pcm_time){n / NS, n % NS};
  }
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (struct pcm_time){ts.tv_sec, ts.tv_nsec};
}
static int active(struct stream *p) { return p->state == PCM_RUNNING || p->state == PCM_DRAINING; }
static int capture(struct stream *p) { return p->node == SND_REC; }
static unsigned first_slot(int node) { return node == SND_CTL ? 2 * SUBSTREAMS : node == SND_REC ? SUBSTREAMS : 0; }
static uint64_t appl(struct stream *p) {
  return __atomic_load_n(&p->control->appl, __ATOMIC_ACQUIRE) % p->sw.boundary;
}
static void set_appl(struct stream *p, uint64_t pos) {
  __atomic_store_n(&p->control->appl, pos % p->sw.boundary, __ATOMIC_RELEASE);
}
// Snapshot an untrusted mmap pointer once. The boundary is a multiple of
// size and at most LONG_MAX, including when the application has rewound.
static uint64_t queued(struct stream *p) {
  uint64_t a = appl(p), b = p->sw.boundary;
  uint64_t n = (capture(p) ? p->hw + b - a : a + b - p->hw) % b;
  return n > p->cfg.size ? 0 : n;
}
static uint64_t available(struct stream *p) {
  uint64_t n = queued(p);
  return capture(p) ? n : p->cfg.size - n;
}
static int events(struct stream *p) {
  if (p->state == PCM_XRUN || p->state == PCM_DISCONNECTED) return POLLERR;
  if (p->state == PCM_SETUP && !capture(p)) return POLLOUT;
  if (!active(p) && p->state != PCM_PREPARED) return 0;
  if (available(p) < __atomic_load_n(&p->control->avail_min, __ATOMIC_RELAXED)) return 0;
  return capture(p) ? POLLIN : POLLOUT;
}
// A private nonblocking pipe carries level readiness. A guest changing
// O_NONBLOCK or reading an alias of its fd cannot block the audio worker.
static void signal_poll(struct stream *p) {
  int ready = events(p);
  if (ready == p->ready) return;
  char c = 1;
  if (p->ready) read(p->wake[0], &c, 1);
  if (ready) write(p->wake[1], &c, 1);
  p->ready = ready;
}
int snd_poll_fd(int h, short mask) {
  pthread_mutex_lock(&lock);
  struct stream *p = lookup(h);
  int fd = h;
  if (p) {
    signal_poll(p);  // mmap may have changed appl_ptr or avail_min
    if (mask & (capture(p) ? POLLIN : POLLOUT) || p->ready == POLLERR) fd = p->wake[0];
  }
  pthread_mutex_unlock(&lock);
  return fd;
}
int snd_revents(int h) {
  pthread_mutex_lock(&lock);
  struct stream *p = lookup(h);
  int r = p ? events(p) : POLLNVAL;
  pthread_mutex_unlock(&lock);
  return r;
}
static void publish(struct stream *p) {
  p->status->now = stamp(p);
  __atomic_store_n(&p->status->hw, p->hw, __ATOMIC_RELEASE);
  __atomic_store_n(&p->status->state, p->state, __ATOMIC_RELEASE);
  if (active(p)) {
    uint64_t avail = available(p);
    if (avail > p->peak) p->peak = avail;
  }
  signal_poll(p);
  pthread_cond_broadcast(&changed);
}

// Reserve all chunks up front. The worker never faults in guest memory,
// and an allocation failure is returned to the caller of open or HW_PARAMS.
static sobj_t *storage(unsigned bytes) {
  size_t n = (bytes + CH - 1) / CH;
  sobj_t *o = sobj_try_anon();
  if (!o) return NULL;
  o->fixed = 1;  // (a device's pages: mremap does not grow them)
  o->chunks = calloc(n, sizeof *o->chunks);
  if (o->chunks) {
    for (; o->nchunks < n; o->nchunks++)
      if (!(o->chunks[o->nchunks] = chunk_try_alloc())) break;
    if (o->nchunks == n) return o;
  }
  sobj_put(o);
  return NULL;
}

int snd_open(int node, int flags) {
  if ((flags & 0300) == 0300) return -EEXIST;
  if (flags & 040000) return -ENOTDIR;
  if (node == SND_REC && !fake) {
    int e = snd_command(0, AQ_PERMISSION, 0, 0);
    if (e) return e;
  }
  struct stat st;
  int pair[2], e = sys_pipe_obj(pair, flags, &st);
  if (e) return e;
  fcntl(pair[1], F_SETFL, O_NONBLOCK);
  pthread_mutex_lock(&lock);
  unsigned j = first_slot(node), end = j + (node == SND_CTL ? CTL_SLOTS : SUBSTREAMS);
  while (j < end && streams[j].node) j++;
  if (j == end || pair[0] >= MAXHOSTFD) e = -EBUSY;
  else {
    struct stream *p = &streams[j];
    *p = (struct stream){.node=node, .h=pair[0], .w=pair[1], .slot=j, .dev=st.st_dev, .ino=st.st_ino};
    if (node != SND_CTL) {
      p->pages[1] = storage(PG);
      p->pages[2] = storage(PG);
      if (!p->pages[1] || !p->pages[2]) e = -ENOMEM;
      else e = sys_pipe_obj(p->wake, 02004000, NULL);
      if (e) {
        sobj_put(p->pages[1]);
        sobj_put(p->pages[2]);
        p->node = 0;
      } else {
        p->status = pa_host(p->pages[1]->chunks[0]);
        p->control = pa_host(p->pages[2]->chunks[0]);
        p->sw.boundary = 1;
      }
    }
    if (!e) {
      access_of[p->h] = (flags & 3) + 1;
      index_of[p->h] = j + 1;
    }
  }
  pthread_mutex_unlock(&lock);
  if (e) { close(pair[0]); close(pair[1]); return e; }
  return pair[0];
}

int snd_mmap_obj(int h, uint64_t len, uint64_t *off, sobj_t **obj) {
  if (!lookup(h)) return 0;
  pthread_mutex_lock(&lock);
  struct stream *p = lookup(h);
  int e = -EINVAL;
  if (p && p->node != SND_CTL && obj) {
    int k = *off == 0x80000000 || *off == 0x82000000 ? 1 :
            *off == 0x81000000 || *off == 0x83000000 ? 2 : 0;
    if (p->pages[k] && (k ? len <= PG : !*off && len <= PG_ROUND(p->cfg.size * p->cfg.bytes))) {
      sobj_get(*obj = p->pages[k]);
      *off = 0;
      e = 0;
    }
  }
  pthread_mutex_unlock(&lock);
  return e;
}

static int command(struct stream *p, int op) {
  if (fake) return 0;
  unsigned frames = p->cfg.rate / 250;
  if (frames > p->cfg.size / 4) frames = p->cfg.size / 4;
  int e = snd_command(p->slot, op, p->cfg.rate, frames);
  DBG("snd queue slot %d op %d => %d\n", p->slot, op, e);
  return e;
}
static void stop(struct stream *p, int state) {
  int drain = p->state == PCM_DRAINING && state == PCM_SETUP && !queued(p);
  if (p->started && command(p, drain ? AQ_DRAIN : AQ_STOP)) state = PCM_DISCONNECTED;
  p->started = 0;
  p->state = state;
  p->generation++;
}
static void release_pcm(struct stream *p) {
  if (p->cfg.size) command(p, AQ_CLOSE);
  if (dump_slot == p->slot) { close(dump); dump = dump_slot = -1; }
  p->started = 0;
  sobj_put(p->pages[0]);
  p->pages[0] = NULL;
  p->cfg = (struct pcm_config){0};
  p->hw = p->peak = 0;
  p->trigger = (struct pcm_time){0};
  if (p->control) set_appl(p, 0);
  p->state = PCM_OPEN;
  p->generation++;
}
void snd_closed(int h) {
  struct stream *p = lookup(h);
  if (!p) return;
  pthread_mutex_lock(&lock);
  index_of[h] = access_of[h] = 0;
  release_pcm(p);
  sobj_put(p->pages[1]);
  sobj_put(p->pages[2]);
  if (p->node != SND_CTL) { close(p->wake[0]); close(p->wake[1]); }
  close(p->w);
  p->node = 0;
  pthread_mutex_unlock(&lock);
}

// Ring storage belongs to MAP_SHARED objects. A frame can straddle a chunk.
static void ring(struct stream *p, uint64_t pos, void *buf, unsigned frames, int put) {
  unsigned capacity = p->cfg.size * p->cfg.bytes;
  unsigned at = (pos % p->cfg.size) * p->cfg.bytes, left = frames * p->cfg.bytes;
  while (left) {
    unsigned n = CH - at % CH;
    if (n > left) n = left;
    if (n > capacity - at) n = capacity - at;
    char *page = (char *)pa_host(p->pages[0]->chunks[at / CH]) + at % CH;
    if (put) memcpy(page, buf, n); else memcpy(buf, page, n);
    buf = (char *)buf + n;
    at = (at + n) % capacity;
    left -= n;
  }
}

static float decode(const void *src, unsigned fmt) {
  if (fmt == PCM_S16) return *(const int16_t *)src / 32768.f;
  if (fmt == PCM_FLOAT) { float v = *(const float *)src; return isfinite(v) ? v : 0; }
  uint32_t v = *(const uint32_t *)src;
  return (int32_t)(fmt == PCM_S24 ? v << 8 : v) / 2147483648.f;
}
static int32_t quantize(float v, double scale) {
  return (int32_t)fmax(-scale, fmin(scale - 1, nearbyint(v * scale)));
}
static void encode(void *dst, unsigned fmt, float v) {
  if (fmt == PCM_S16) *(int16_t *)dst = quantize(v, 32768);
  else if (fmt == PCM_FLOAT) *(float *)dst = v;
  else *(int32_t *)dst = quantize(v, fmt == PCM_S24 ? 8388608 : 2147483648.);
}

static void wav(struct stream *p, int16_t *buf, unsigned bytes) {
  if (dump < 0 || (dump_slot >= 0 && dump_slot != p->slot) || bytes > UINT32_MAX - 36 - dump_bytes) return;
  dump_slot = p->slot;
  unsigned ch = p->cfg.channels, rate = p->cfg.rate;
  if (pwrite(dump, buf, bytes, 44ull + dump_bytes) != bytes) return;
  dump_bytes += bytes;
  uint32_t header[] = {0x46464952, 36 + dump_bytes, 0x45564157, 0x20746d66, 16,
                       1 | (ch << 16), rate, rate * ch * 2, (16 << 16) | (ch * 2), 0x61746164, dump_bytes};
  pwrite(dump, header, sizeof header, 0);
}

// Convert in the engine. The Mac gets stereo, the test recorder keeps every
// channel. The input queue supplies mono, duplicated to all requested channels.
static void convert(struct stream *p, uint64_t pos, unsigned count, struct audio_fifo *f, uint64_t cursor) {
  unsigned ch = p->cfg.channels, stride = p->cfg.bytes / ch, fmt = p->cfg.format;
  int rec = capture(p), k = rec * 2;
  float gain = mixer[k+1] ? mixer[k] / 100.f : 0;
  while (count) {
    _Alignas(8) char raw[256 * 32];
    int16_t out[256 * 8];
    unsigned n = count > 256 ? 256 : count;
    if (!rec) ring(p, pos, raw, n, 0);
    for (unsigned i = 0; i < n; i++, cursor++) {
      float *pair = f ? f->samples[cursor % FIFO_SIZE] : NULL;
      float lr[2] = {0};
      for (unsigned j = 0; j < ch; j++) {
        void *sample = raw + (i * ch + j) * stride;
        if (rec) {
          encode(sample, fmt, (pair ? pair[0] : test_input) * gain);
          continue;
        }
        float v = decode(sample, fmt) * gain;
        if (!f) out[i * ch + j] = quantize(v, 32768);
        else if (j == 4 || j == 5) { lr[0] += v * .5f; lr[1] += v * .5f; }
        else lr[j % 2] += j < 2 ? v : v * .707f;
      }
      if (pair && !rec) { pair[0] = lr[0]; pair[1] = ch == 1 ? lr[0] : lr[1]; }
    }
    if (rec) ring(p, pos, raw, n, 1);
    else if (manual) {
      unsigned room = sizeof recorded / sizeof *recorded - recorded_count;
      unsigned samples = n * ch < room ? n * ch : room;
      memcpy(recorded + recorded_count, out, samples * 2);
      recorded_count += samples;
    } else if (!f) wav(p, out, n * ch * 2);
    pos += n;
    count -= n;
  }
}

// Only completed frames advance hw_ptr. Frames copied into the helper's FIFO
// or queued by AudioQueue are still in DELAY. Capture runs in the other direction.
static void tick(struct stream *p) {
  if (active(p)) {
    uint64_t now = now_ns(), n, room = capture(p) ? available(p) : queued(p);
    if (capture(p)) room = p->cfg.size - room;
    if (fake) {
      uint64_t delta = now - p->last;
      if (delta > 3 * NS) delta = 3 * NS;
      uint64_t scaled = delta * p->cfg.rate + p->fraction;
      n = scaled / NS;
      p->fraction = scaled % NS;
      p->last = now;
      if (n > room) n = room;
      if (n) convert(p, p->hw, (unsigned)n, NULL, 0);
    } else {
      struct audio_fifo *f = &snd_fifos[p->slot];
      uint64_t done = capture(p) ? f->written : f->completed;
      n = done - p->completed;
      if (n > room) n = room;
      if (capture(p)) {
        convert(p, p->hw, (unsigned)n, f, p->completed);
        f->taken = p->completed + n;
      } else {
        uint64_t w = f->written, pending = w - p->completed;
        uint64_t more = room > pending ? room - pending : 0;
        // Leave most of a timer-scheduled sink's buffer rewritable.
        // At most 16 ms including the three AudioQueue buffers.
        uint64_t limit = p->cfg.rate * 16 / 1000;
        uint64_t space = pending < limit ? limit - pending : 0;
        if (more > space) more = space;
        if (more) {
          convert(p, p->hw + pending, (unsigned)more, f, w);
          f->written = w + more;
        }
      }
      p->completed += n;
      if (n || !room) p->last = now;
      if (f->error == EPIPE) {
        stop(p, PCM_XRUN);
        publish(p);
        return;
      }
      if (f->error || (p->started && room && now - p->last > 3 * NS)) {
        fprintf(stderr, "[dockless audio] stream %d %s after %llu frames\n", p->slot, f->error ? "queue error" : "stalled", p->completed);
        stop(p, PCM_DISCONNECTED);
        publish(p);
        return;
      }
    }
    p->hw = (p->hw + n) % p->sw.boundary;
    if (p->state == PCM_DRAINING) {
      if (!queued(p)) stop(p, PCM_SETUP);
    } else if (n && available(p) >= p->sw.stop) stop(p, PCM_XRUN);
  }
  publish(p);
}
static int start(struct stream *p, int state) {
  if (!capture(p) && !queued(p)) return -EPIPE;
  p->last = now_ns();
  p->trigger = stamp(p);
  p->state = state;
  p->completed = p->fraction = 0;
  tick(p);  // prime the output FIFO
  int e = command(p, AQ_START);
  if (e) { p->state = PCM_DISCONNECTED; return e; }
  p->last = now_ns();
  p->started = 1;
  return 0;
}
static void *worker(void *unused) {
  pthread_mutex_lock(&lock);
  for (;;) {
    int running = 0;
    for (unsigned j = 0; j < 2 * SUBSTREAMS; j++) {
      struct stream *p = &streams[j];
      if (p->node && active(p)) { tick(p); running++; }
    }
    if (!running) pthread_cond_wait(&changed, &lock);
    else {
      pthread_mutex_unlock(&lock);
      usleep(1000);
      pthread_mutex_lock(&lock);
    }
  }
  return NULL;
}
int snd_prepare(void) {
  const char *path = getenv("DOCKLESS_TEST_AUDIO_WAV");
  fake = path || getenv("DOCKLESS_TEST_AUDIO") != NULL;
  if (!snd_tree(1)) return 0;
  if (path && (dump = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0) return 0;
  if (!fake && !snd_spawn()) return 0;
  pthread_t thread;
  if (pthread_create(&thread, NULL, worker, NULL)) return 0;
  pthread_detach(thread);
  return enabled = 1;
}

int dkl_test_snd_install(void) {
  if (!snd_tree(0)) return -1;
  enabled = manual = fake = 1;
  recorded_count = 0;
  test_input = 0;
  fake_ns = NS;
  mixer[0] = mixer[2] = 100;
  mixer[1] = mixer[3] = 1;
  return 0;
}
void dkl_test_snd_reset(void) {
  snd_cleanup();
  enabled = manual = fake = 0;
}
void dkl_test_snd_input(int16_t sample) { test_input = sample / 32768.f; }
void dkl_test_snd_advance(uint64_t ns) {
  pthread_mutex_lock(&lock);
  fake_ns += ns;
  for (unsigned j = 0; j < 2 * SUBSTREAMS; j++) if (streams[j].node) tick(streams + j);
  pthread_mutex_unlock(&lock);
}
unsigned dkl_test_snd_recording(int16_t *dst, unsigned size) {
  unsigned n = recorded_count < size ? recorded_count : size;
  memcpy(dst, recorded, n * 2);
  return n;
}

struct elem_id { unsigned num, iface, device, sub; char name[44]; unsigned index; };
static const struct elem_id elements[] = {
  {.num=1, .iface=2, .name="Master Playback Volume"},
  {.num=2, .iface=2, .name="Master Playback Switch"},
  {.num=3, .iface=2, .name="Capture Volume"},
  {.num=4, .iface=2, .name="Capture Switch"},
};
static int info(struct pcm_info *i, unsigned direction, unsigned sub) {
  if (direction > 1 || sub >= SUBSTREAMS) return -ENOENT;
  unsigned k = direction * SUBSTREAMS, free = 0;
  for (unsigned j = k; j < k + SUBSTREAMS; j++) free += !streams[j].node;
  *i = (struct pcm_info){.sub=sub, .direction=direction, .id="Dockless", .name="CoreAudio", .count=SUBSTREAMS, .avail=free};
  snprintf(i->subname, sizeof i->subname, "subdevice #%u", sub);
  return 0;
}
static int control(struct stream *p, unsigned nr, void *arg, mm_t *m) {
  int *v = arg;
  switch (nr) {
    case 0: *v = 0x20008; return 0;
    case 1: {
      struct card { int card, pad; char id[16], driver[16], name[32], longname[80], reserved[16], mixer[80], components[128]; };
      *(struct card *)arg = (struct card){.id="Dockless", .driver="Dockless", .name="Dockless",
                                        .longname="Dockless CoreAudio", .mixer="Dockless"};
      return 0;
    }
    case 0x10: {
      struct list { unsigned offset, space, used, count; uint64_t ids; } *l = arg;
      l->count = 4;
      l->used = l->offset < 4 ? 4 - l->offset : 0;
      if (l->used > l->space) l->used = l->space;
      if (!l->used) return 0;
      pthread_mutex_unlock(&lock);
      int e = user_write(m, l->ids, elements + l->offset, l->used * sizeof *elements);
      pthread_mutex_lock(&lock);
      return e;
    }
    case 0x11: case 0x12: case 0x13: {
      struct elem_id *id = arg;
      unsigned k = id->num - 1;
      if (!id->num) {
        for (k = 0; k < 4; k++) if (id->iface == 2 && !id->index && !id->device && !id->sub &&
            !strncmp(id->name, elements[k].name, sizeof id->name)) break;
      }
      if (k >= 4) return -ENOENT;
      int max = k % 2 ? 1 : 100;
      if (nr == 0x11) {
        struct elem { struct elem_id id; unsigned type, access, count, owner; int64_t min, max, step; };
        memset(arg, 0, 272);
        *(struct elem *)arg = (struct elem){elements[k], k % 2 ? 1 : 2, 3, 1, 0, 0, max, 1};
      } else {
        int64_t *value = (int64_t *)((char *)arg + 72);
        if (nr == 0x13) {
          if (*value < 0 || *value > max) return -EINVAL;
          if (mixer[k] != *value) {
            mixer[k] = *value;
            struct { unsigned type, mask; struct elem_id id; } ev = {0, 1, elements[k]};
            for (int j = 2 * SUBSTREAMS; j < SLOTS; j++)
              if (streams[j].node && streams[j].subscribed) write(streams[j].w, &ev, sizeof ev);
          }
        }
        *id = elements[k];
        *value = mixer[k];
      }
      return 0;
    }
    case 0x16:
      if (*v < 0) *v = p->subscribed;
      else p->subscribed = *v != 0;
      return 0;
    case 0x20: case 0x40: *v = -1; return 0;
    case 0x30: *v = *v < 0 ? 0 : -1; return 0;
    case 0x31: {
      struct pcm_info *i = arg;
      return i->device ? -ENOENT : info(i, i->direction, i->sub);
    }
    case 0x32: return 0;
    default: return -ENOTTY;
  }
}

static int wait_pcm(struct stream *p, vtask_t *t) {
  if (fcntl(p->h, F_GETFL) & O_NONBLOCK) return AGAIN;
  struct timespec ts = {0, 10000000};
  int parked = t->has_vcpu;
  pthread_mutex_unlock(&lock);
  pthread_mutex_lock(&proc_lock);
  int interrupted = t->dead || deliverable(t);
  pthread_mutex_unlock(&proc_lock);
  if (!interrupted) {
    if (parked) park_keep(t);
    pthread_mutex_lock(&lock);
    pthread_cond_timedwait_relative_np(&changed, &lock, &ts);
    pthread_mutex_unlock(&lock);
    if (parked) unpark(t);
  }
  pthread_mutex_lock(&lock);
  return interrupted ? -EINTR : 0;
}

struct transfer { uint64_t result, buf, frames; };
static int copy_samples(mm_t *m, struct pcm_config c, int rec, int planar, struct transfer *x, char *buf, unsigned n) {
  if (!planar) {
    uint64_t addr = x->buf + x->result * c.bytes;
    return rec ? user_write(m, addr, buf, n * c.bytes) : user_read(m, addr, buf, n * c.bytes);
  }
  uint64_t addrs[8];
  if (user_read(m, x->buf, addrs, c.channels * 8)) return -EFAULT;
  unsigned width = c.bytes / c.channels;
  for (unsigned j = 0; j < c.channels; j++) {
    char plane[4096] = {0};
    uint64_t a = addrs[j] + x->result * width;
    if (!rec && addrs[j] && user_read(m, a, plane, n * width)) return -EFAULT;
    for (unsigned i = 0; i < n; i++) {
      char *s = buf + (i * c.channels + j) * width;
      if (rec) memcpy(plane + i * width, s, width);
      else memcpy(s, plane + i * width, width);
    }
    if (rec && addrs[j] && user_write(m, a, plane, n * width)) return -EFAULT;
  }
  return 0;
}
static int transfer(struct stream *p, unsigned nr, struct transfer *x, vtask_t *t) {
  int rec = capture(p), planar = nr >= 0x52, e = 0;
  if ((nr & 1) != rec || p->cfg.access != (planar ? 4 : 3)) return -EINVAL;
  x->result = 0;
  while (x->result < x->frames) {
    if (p->state == PCM_XRUN) { e = -EPIPE; break; }
    if (p->state == PCM_DISCONNECTED) { e = -EIO; break; }
    if (p->state != PCM_PREPARED && p->state != PCM_RUNNING) { e = BAD_STATE; break; }
    if (rec && p->state == PCM_PREPARED && x->frames >= p->sw.start && (e = start(p, PCM_RUNNING))) break;
    uint64_t area = available(p);
    if (!area) {
      if (p->state == PCM_PREPARED) { e = AGAIN; break; }
      unsigned generation = p->generation;
      if ((e = wait_pcm(p, t))) break;
      if (generation != p->generation) { e = p->state == PCM_XRUN ? -EPIPE : BAD_STATE; break; }
      continue;
    }
    struct pcm_config c = p->cfg;
    char buf[16384];
    unsigned n = sizeof buf / c.bytes;
    if (n > 1024) n = 1024;
    if (n > area) n = (unsigned)area;
    if (n > x->frames - x->result) n = (unsigned)(x->frames - x->result);
    unsigned gen = p->generation;
    uint64_t pos = appl(p);
    if (rec) ring(p, pos, buf, n, 0);
    pthread_mutex_unlock(&lock);
    e = copy_samples(t->mm, c, rec, planar, x, buf, n);
    pthread_mutex_lock(&lock);
    if (e) break;
    if (gen != p->generation || pos != appl(p)) { e = p->state == PCM_XRUN ? -EPIPE : AGAIN; break; }
    if (!rec) ring(p, pos, buf, n, 1);
    set_appl(p, pos + n);
    if (!rec && p->state == PCM_PREPARED && queued(p) >= p->sw.start && (e = start(p, PCM_RUNNING))) break;
    x->result += n;
    publish(p);
  }
  return x->result ? 0 : e;
}

static int configure(struct stream *p, struct hw *hw) {
  if (active(p) || p->state == PCM_PAUSED) return BAD_STATE;
  struct pcm_config c;
  int e = snd_refine(hw, &c);
  if (e) return e;
  release_pcm(p);
  p->pages[0] = storage(c.bytes * c.size);
  if (!p->pages[0]) return -ENOMEM;
  p->cfg = c;
  if ((e = command(p, AQ_OPEN))) { release_pcm(p); return e; }
  uint64_t b = c.size;
  while (b <= (INT64_MAX - c.size) / 2) b *= 2;
  p->sw = (struct sw){.step=1, .avail_min=c.period, .align=1, .start=1, .stop=c.size, .boundary=b};
  p->hw = p->peak = 0;
  set_appl(p, 0);
  p->control->avail_min = c.period;
  p->state = PCM_SETUP;
  return 0;
}

static int drain(struct stream *p, vtask_t *t) {
  if (capture(p)) { stop(p, PCM_SETUP); return 0; }
  if (p->state == PCM_XRUN) return -EPIPE;
  if (p->state == PCM_SETUP) return 0;
  if (p->state == PCM_PREPARED) {
    if (!queued(p)) { stop(p, PCM_SETUP); return 0; }
    int e = start(p, PCM_DRAINING);
    if (e) return e;
  }
  if (!active(p)) return BAD_STATE;
  p->state = PCM_DRAINING;
  publish(p);
  while (p->state == PCM_DRAINING) {
    int e = wait_pcm(p, t);
    if (e) return e;
  }
  return p->state == PCM_SETUP ? 0 : -EIO;
}

static int pcm(struct stream *p, unsigned nr, void *arg, uint64_t value, vtask_t *t) {
  unsigned *v = arg;
  uint64_t *frames = arg;
  tick(p);
  if (nr >= 0x13 && nr != 0x20 && nr != 0x23 && nr != 0x24 && p->state == PCM_OPEN) return BAD_STATE;
  switch (nr) {
    case 0: *v = 0x2000f; return 0;
    case 1: return info(arg, capture(p), p->slot % SUBSTREAMS);
    case 2: p->sw.timestamps = *v; return 0;
    case 3: if (*v > 2) return -EINVAL; p->sw.clock = *v; return 0;
    case 4: return 0;
    case 0x10: return snd_refine(arg, NULL);
    case 0x11: return configure(p, arg);
    case 0x12:
      if (active(p) || p->state == PCM_PAUSED) return BAD_STATE;
      release_pcm(p);
      return 0;
    case 0x13: {
      struct sw *sw = arg;
      if (!sw->avail_min || sw->timestamps > 1 || sw->clock > 2) return -EINVAL;
      sw->boundary = p->sw.boundary;
      p->sw = *sw;
      p->control->avail_min = sw->avail_min;
      return 0;
    }
    case 0x20: case 0x24:
      *(struct pcm_status *)arg = (struct pcm_status){.state=p->state, .trigger=p->trigger, .now=stamp(p),
          .appl=appl(p), .hw=p->hw, .delay=queued(p), .avail=available(p), .peak=p->peak};
      p->peak = 0;
      return 0;
    case 0x21: case 0x22:
      if (p->state == PCM_XRUN) return -EPIPE;
      if (p->state == PCM_DISCONNECTED) return -EIO;
      if (nr == 0x21) *frames = queued(p);
      return 0;
    case 0x23: {
      struct pcm_sync *s = arg;
      if (!(s->flags & 2)) {
        if (s->control.appl >= p->sw.boundary) return -EINVAL;
        set_appl(p, s->control.appl);
      }
      if (!(s->flags & 4)) p->control->avail_min = s->control.avail_min;
      s->status = *p->status;
      s->control = *p->control;
      return 0;
    }
    case 0x32:
      if (*v >= p->cfg.channels) return -EINVAL;
      frames[1] = 0;
      v[4] = *v * (p->cfg.bytes / p->cfg.channels) * 8;
      v[5] = p->cfg.bytes * 8;
      return 0;
    case 0x40:
      if (active(p) || p->state == PCM_PAUSED) return BAD_STATE;
      if (p->state == PCM_DISCONNECTED) return -EIO;
      stop(p, PCM_PREPARED);
      p->trigger = (struct pcm_time){0};
      p->hw = p->peak = 0;
      set_appl(p, 0);
      return 0;
    case 0x41:
      if (p->state != PCM_PREPARED && p->state != PCM_RUNNING && p->state != PCM_PAUSED) return BAD_STATE;
      // RESET discards queued frames and keeps the hardware position in the ring.
      if (p->started && !fake) {
        if (command(p, AQ_STOP) || command(p, AQ_START) || (p->state == PCM_PAUSED && command(p, AQ_PAUSE))) {
          stop(p, PCM_DISCONNECTED);
          return -EIO;
        }
        p->completed = 0;
        p->last = now_ns();
      }
      p->hw %= p->cfg.size;
      set_appl(p, p->hw);
      p->peak = 0;
      p->generation++;
      return 0;
    case 0x42: return p->state == PCM_PREPARED ? start(p, PCM_RUNNING) : BAD_STATE;
    case 0x43: stop(p, PCM_SETUP); return 0;
    case 0x44: return drain(p, t);
    case 0x45:
      if (p->state != (value ? PCM_RUNNING : PCM_PAUSED)) return BAD_STATE;
      if (command(p, value ? AQ_PAUSE : AQ_RESUME)) return -EIO;
      p->state = value ? PCM_PAUSED : PCM_RUNNING;
      p->last = now_ns();
      return 0;
    case 0x46: case 0x49: {
      if (p->state == PCM_XRUN) return -EPIPE;
      int rewind = nr == 0x46;
      uint64_t limit = rewind ? p->cfg.size - available(p) : available(p);
      if (!fake && rewind && !capture(p) && p->started) {
        uint64_t pending = snd_fifos[p->slot].written - p->completed;
        limit = pending < limit ? limit - pending : 0;
      }
      if (*frames > limit) *frames = limit;
      set_appl(p, appl(p) + (rewind ? p->sw.boundary - *frames : *frames));
      return 0;
    }
    case 0x48: stop(p, PCM_XRUN); return 0;
    case 0x50: case 0x51: case 0x52: case 0x53: return transfer(p, nr, arg, t);
    default: return -ENOTTY;
  }
}

// Validate the whole ioctl number. Direction bits alone do not describe
// ALSA: READI takes an input pointer, WRITEI writes the result, PAUSE is scalar.
#define IO(d,t,n,s) (((uint32_t)(d)<<30) | ((s)<<16) | ((t)<<8) | (n))
#define A(d,n,s) [n] = IO(d,'A',n,s)
#define U(d,n,s) [n] = IO(d,'U',n,s)
static const uint32_t pcm_ops[256] = {
  A(2,0,4), A(2,1,288), A(1,2,4), A(1,3,4), A(1,4,4), A(3,0x10,608), A(3,0x11,608),
  A(0,0x12,0), A(3,0x13,136), A(2,0x20,152), A(2,0x21,8), A(0,0x22,0), A(3,0x23,136),
  A(3,0x24,152), A(2,0x32,24), A(0,0x40,0), A(0,0x41,0), A(0,0x42,0), A(0,0x43,0),
  A(0,0x44,0), A(1,0x45,4), A(1,0x46,8), A(0,0x48,0), A(1,0x49,8),
  A(1,0x50,24), A(2,0x51,24), A(1,0x52,24), A(2,0x53,24),
};
static const uint32_t ctl_ops[256] = {
  U(2,0,4), U(2,1,376), U(3,0x10,80), U(3,0x11,272), U(3,0x12,1224), U(3,0x13,1224),
  U(3,0x16,4), U(3,0x20,4), U(2,0x30,4), U(3,0x31,288), U(1,0x32,4), U(3,0x40,4),
};
int snd_ioctl(vtask_t *t, int g, uint64_t req, uint64_t addr, int64_t *result) {
  unsigned type = (req >> 8) & 255, nr = req & 255;
  if (!enabled || (type != 'A' && type != 'U')) return 0;
  pthread_mutex_lock(&proc_lock);
  int h = fd_host(t->proc, g);
  struct stream *p = lookup(h);
  if (p) href_get(h);
  pthread_mutex_unlock(&proc_lock);
  if (!p) return 0;
  _Alignas(8) char buf[1224] = {0};
  unsigned size = (req >> 16) & 0x3fff;
  int ctl = p->node == SND_CTL;
  int e = -ENOTTY;
  if (req == (ctl ? ctl_ops : pcm_ops)[nr]) {
    int input = (req & (1u << 30)) || (ctl ? nr == 0x30 : nr >= 0x50 || nr == 0x32);
    if (input && nr != 0x45 && user_read(t->mm, addr, buf, size)) e = -EFAULT;
    else {
      pthread_mutex_lock(&lock);
      e = ctl ? control(p, nr, buf, t->mm) : pcm(p, nr, buf, addr, t);
      if (!ctl) publish(p);
      pthread_mutex_unlock(&lock);
      if (!e && ((req & (1u << 31)) || nr == 0x46 || nr == 0x49 || nr >= 0x50))
        e = user_write(t->mm, addr, buf, nr >= 0x50 ? 8 : size);
    }
  }
  DBG("snd ioctl %#llx => %d\n", req, e);
  pthread_mutex_lock(&proc_lock);
  href_put(h);
  pthread_mutex_unlock(&proc_lock);
  *result = e;
  return 1;
}
