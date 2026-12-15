// ALSA repeatedly narrows one mask or interval at a time. Propagate both ways,
// including open endpoints (a period need not last a whole microsecond).
#include "snd.h"

enum { OPEN_LO = 1, OPEN_HI = 2, INTEGER = 4, EMPTY = 8 };

static int narrow(struct interval *i, unsigned lo, unsigned hi, unsigned flags) {
  if (i->flags & EMPTY) return -EINVAL;
  if (lo > i->lo) { i->lo = lo; i->flags &= ~OPEN_LO; }
  if (hi < i->hi) { i->hi = hi; i->flags &= ~OPEN_HI; }
  if (lo == i->lo) i->flags |= flags & OPEN_LO;
  if (hi == i->hi) i->flags |= flags & OPEN_HI;
  i->flags |= flags & INTEGER;
  if (i->flags & INTEGER) {
    if ((i->flags & OPEN_LO) && i->lo++ == UINT32_MAX) return -EINVAL;
    if ((i->flags & OPEN_HI) && i->hi-- == 0) return -EINVAL;
    i->flags = INTEGER;
  }
  if (i->lo > i->hi || (i->lo == i->hi && (i->flags & 3))) return -EINVAL;
  if (i->lo == i->hi) i->flags = INTEGER;
  return 0;
}

static unsigned bounded(uint64_t v) { return v > UINT32_MAX ? UINT32_MAX : (unsigned)v; }

// c = a*b/div. Bounds for c and for each factor. All factors are positive.
static int ratio(struct interval *c, uint64_t l, unsigned ld, uint64_t h, unsigned hd, int flags) {
  if (!ld || !hd) return -EINVAL;
  return narrow(c, bounded(l / ld), bounded((h + hd - 1) / hd),
                flags | (l % ld ? OPEN_LO : 0) | (h % hd ? OPEN_HI : 0));
}
static int factor(struct interval *a, struct interval b, struct interval c, unsigned div) {
  return ratio(a, (uint64_t)c.lo * div, b.hi, (uint64_t)c.hi * div, b.lo,
               (c.flags & 3) | ((b.flags & OPEN_HI) >> 1) | ((b.flags & OPEN_LO) << 1));
}
static int product(struct interval *c, struct interval *a, struct interval *b, unsigned div) {
  return ratio(c, (uint64_t)a->lo * b->lo, div, (uint64_t)a->hi * b->hi, div, (a->flags | b->flags) & 3) ||
         factor(a, *b, *c, div) || factor(b, *a, *c, div);
}

int snd_refine(struct hw *h, struct pcm_config *cfg) {
  static const unsigned masks[] = {1 | (1 << 3) | (1 << 4), (1 << PCM_S16) | (1 << PCM_S24) | (1 << PCM_S32) | (1 << PCM_FLOAT), 1};
  static const struct interval limits[] = {
    [SAMPLE] = {16,32,INTEGER}, [FRAME] = {16,256,INTEGER}, [CHANNELS] = {1,8,INTEGER},
    [RATE] = {8000,192000,INTEGER}, [PERIOD_US] = {100,1000000}, [PERIOD] = {16,192000,INTEGER},
    [PERIOD_BYTES] = {32,4194304,INTEGER}, [PERIODS] = {2,1024}, [BUFFER_US] = {200,2000000},
    [BUFFER] = {32,384000,INTEGER}, [BUFFER_BYTES] = {64,8388608,INTEGER}, [TICK] = {0,0,INTEGER},
  };
  struct hw before = *h;
  struct interval *i = h->range;
  for (int k = 0; k < 3; k++) {
    h->mask[k][0] &= masks[k];
    memset(&h->mask[k][1], 0, 28);
    if (!h->mask[k][0]) return -EINVAL;
  }
  for (int k = 0; k <= TICK; k++)
    if (narrow(&i[k], limits[k].lo, limits[k].hi, limits[k].flags)) return -EINVAL;
  unsigned *fmt = h->mask[FORMAT];
  for (int n = 0; n < 32; n++) {
    struct interval last[12];
    memcpy(last, i, sizeof last);
    if (i[SAMPLE].lo > 16) *fmt &= ~(1 << PCM_S16);
    if (i[SAMPLE].hi < 32) *fmt &= 1 << PCM_S16;
    if (!*fmt || narrow(i + SAMPLE, *fmt & (1 << PCM_S16) ? 16 : 32, *fmt == (1 << PCM_S16) ? 16 : 32, INTEGER) ||
        product(i + FRAME, i + CHANNELS, i + SAMPLE, 1) ||
        product(i + PERIOD_BYTES, i + PERIOD, i + FRAME, 8) ||
        product(i + BUFFER_BYTES, i + BUFFER, i + FRAME, 8) ||
        product(i + BUFFER, i + PERIOD, i + PERIODS, 1) ||
        product(i + PERIOD, i + RATE, i + PERIOD_US, 1000000) ||
        product(i + BUFFER, i + RATE, i + BUFFER_US, 1000000)) return -EINVAL;
    if (!memcmp(last, i, sizeof last)) break;
  }
  for (int k = 0; k < 3; k++) if (memcmp(h->mask[k], before.mask[k], 32)) h->cmask |= 1u << k;
  for (int k = 0; k <= TICK; k++) if (memcmp(i+k, before.range+k, sizeof *i)) h->cmask |= 1u << (k+8);
  h->rmask = 0;
  h->info = 3 | 0x100 | 0x200 | 0x80000; // mmap, valid samples, interleaved, RW planar, pause
  h->fifo = 0;
  h->msbits = i[SAMPLE].lo == i[SAMPLE].hi ? (*fmt == (1 << PCM_S24) ? 24 : i[SAMPLE].lo) : 0;
  h->rate_den = i[RATE].lo == i[RATE].hi;
  h->rate_num = h->rate_den ? i[RATE].lo : 0;
  if (cfg) {
    if (__builtin_popcount(*fmt) != 1 || __builtin_popcount(*h->mask[ACCESS]) != 1 ||
        i[CHANNELS].lo != i[CHANNELS].hi || !h->rate_den ||
        i[PERIOD].lo != i[PERIOD].hi || i[BUFFER].lo != i[BUFFER].hi) return -EINVAL;
    *cfg = (struct pcm_config){__builtin_ctz(*h->mask[ACCESS]), __builtin_ctz(*fmt), i[CHANNELS].lo,
                               i[RATE].lo, i[PERIOD].lo, i[BUFFER].lo, i[FRAME].lo / 8};
  }
  return 0;
}
