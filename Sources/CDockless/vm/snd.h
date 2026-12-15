// Linux sound/asound.h, LP64 (both guest architectures).
#pragma once
#include "vm.h"

enum { SND_CTL = 1, SND_PLAY, SND_REC, SUBSTREAMS = 16 };
enum { PCM_OPEN, PCM_SETUP, PCM_PREPARED, PCM_RUNNING, PCM_XRUN, PCM_DRAINING, PCM_PAUSED, PCM_SUSPENDED, PCM_DISCONNECTED };
enum { PCM_S16 = 2, PCM_S24 = 6, PCM_S32 = 10, PCM_FLOAT = 14 };
enum { ACCESS, FORMAT, SUBFORMAT };
enum { SAMPLE, FRAME, CHANNELS, RATE, PERIOD_US, PERIOD, PERIOD_BYTES, PERIODS, BUFFER_US, BUFFER, BUFFER_BYTES, TICK };
struct interval { uint32_t lo, hi, flags; };
struct hw {
  uint32_t flags, mask[8][8];
  struct interval range[21];
  uint32_t rmask, cmask, info, msbits, rate_num, rate_den;
  uint64_t fifo;
  char reserved[64];
};
struct sw {
  uint32_t timestamps, step, sleep, pad;
  uint64_t avail_min, align, start, stop, silence_threshold, silence_size, boundary;
  uint32_t proto, clock;
  char reserved[56];
};
struct pcm_time { int64_t sec, ns; };
struct pcm_status {
  uint32_t state, pad;
  struct pcm_time trigger, now;
  uint64_t appl, hw;
  int64_t delay;
  uint64_t avail, peak, over;
  uint32_t suspended, data;
  struct pcm_time audio, driver;
  char reserved[24];
};
struct pcm_page { uint32_t state, pad; uint64_t hw; struct pcm_time now; uint64_t suspended; struct pcm_time audio; };
struct pcm_control { uint64_t appl, avail_min; };
struct pcm_sync {
  uint32_t flags, pad;
  union { struct pcm_page status; char s[64]; };
  union { struct pcm_control control; char c[64]; };
};
struct pcm_info {
  unsigned device, sub, direction, card;
  char id[64], name[80], subname[32];
  unsigned cls, subclass, count, avail;
  char reserved[80];
};
struct pcm_config { unsigned access, format, channels, rate, period, size, bytes; };
_Static_assert(sizeof(struct hw) == 608 && sizeof(struct sw) == 136 && sizeof(struct pcm_status) == 152 &&
               sizeof(struct pcm_sync) == 136 && sizeof(struct pcm_info) == 288, "ALSA ABI");

int snd_refine(struct hw *hw, struct pcm_config *cfg);
int snd_tree(int cleanup);
void snd_cleanup(void);
extern struct stat snd_nodes[4];
extern const char *const snd_paths[4];

// The helper gets only this private FIFO and fixed-size commands, never guest pages.
enum { AQ_OPEN, AQ_START, AQ_PAUSE, AQ_RESUME, AQ_STOP, AQ_DRAIN, AQ_CLOSE, AQ_PERMISSION };
enum { FIFO_SIZE = 8192 };
struct audio_fifo {
  _Atomic uint64_t written, taken, completed;
  _Atomic int error;
  float samples[FIFO_SIZE][2];
};
extern struct audio_fifo *snd_fifos;
int snd_spawn(void);
int snd_command(int slot, int op, unsigned rate, unsigned frames);
