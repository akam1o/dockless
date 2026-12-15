// The engine profile grants no lookup of the audio services. Start a copy of
// dockless before Seatbelt, with one socket and an unlinked FIFO backing file.
#include "snd.h"
#include <AudioToolbox/AudioToolbox.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>

extern char **environ;
extern char self_exe[];
int snd_permission(void);
enum { SOCKET_FD = 3, MEMORY_FD = 4, COUNT = 2 * SUBSTREAMS, BUFFERS = 3 };
struct request { unsigned slot, op, rate, frames; };
struct audio_fifo *snd_fifos;
#define SHARED_BYTES (COUNT * sizeof(struct audio_fifo))

static pthread_mutex_t channel = PTHREAD_MUTEX_INITIALIZER;
static int connection = -1;
static pid_t helper;

static void disconnect(void) {
  if (connection < 0) return;
  close(connection);
  connection = -1;
  kill(helper, SIGKILL);
  while (waitpid(helper, NULL, 0) < 0 && errno == EINTR) {}
}
static void cleanup(void) {
  pthread_mutex_lock(&channel);
  disconnect();
  pthread_mutex_unlock(&channel);
}

int snd_spawn(void) {
  char path[512];
  snprintf(path, sizeof path, "%s/audio-XXXXXX", sys_private_dir());
  int fd = mkstemp(path);
  if (fd < 0) return 0;
  unlink(path);
  int pair[2] = {-1,-1}, ok = 0;
  if (ftruncate(fd, SHARED_BYTES) || socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) goto out;
  snd_fifos = mmap(NULL, SHARED_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (snd_fifos == MAP_FAILED) goto out;
  // Stage both above the target descriptors, including when stdin was closed.
  int mem = fcntl(fd, F_DUPFD_CLOEXEC, 5), sock = fcntl(pair[1], F_DUPFD_CLOEXEC, 5);
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  char *args[] = {self_exe, "__audio", NULL};
  if (!posix_spawnattr_init(&attr)) {
    if (!posix_spawn_file_actions_init(&actions)) {
      ok = mem >= 0 && sock >= 0 &&
           !posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) &&
           !posix_spawn_file_actions_adddup2(&actions, sock, SOCKET_FD) &&
           !posix_spawn_file_actions_adddup2(&actions, mem, MEMORY_FD) &&
           !posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO) &&
           !posix_spawn(&helper, self_exe, &actions, &attr, args, environ);
      posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attr);
  }
  if (mem >= 0) close(mem);
  if (sock >= 0) close(sock);
  if (ok) {
    connection = pair[0];
    int yes = 1;
    setsockopt(connection, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof yes);
    fcntl(connection, F_SETFD, FD_CLOEXEC);
    atexit(cleanup);
  }
out:
  close(fd);
  if (pair[1] >= 0) close(pair[1]);
  if (!ok && pair[0] >= 0) close(pair[0]);
  return ok;
}

static int rpc(struct request req) {
  int result = -EIO;
  pthread_mutex_lock(&channel);
  if (connection >= 0) {
    struct pollfd pf = {connection, POLLIN, 0};
    int64_t until = mono_ns() + 3000000000ll;
    int n = 0;
    if (send(connection, &req, sizeof req, MSG_DONTWAIT) == sizeof req) {
      do {
        int64_t left = until - (int64_t)mono_ns();
        if (left <= 0) break;
        n = poll(&pf, 1, (int)((left + 999999) / 1000000));
      } while (n < 0 && errno == EINTR);
    }
    if (n <= 0 || recv(connection, &result, sizeof result, MSG_DONTWAIT) != sizeof result) {
      fprintf(stderr, "[dockless audio] helper lost\n");
      disconnect();
      result = -EIO;
    }
  }
  pthread_mutex_unlock(&channel);
  return result;
}

int snd_command(int slot, int op, unsigned rate, unsigned frames) {
  struct request req = {slot, op, rate, frames};
  int e = rpc(req);
  if (op == AQ_PERMISSION) {
    uint64_t end = mono_ns() + 10000000000ull;
    while (e == -11 && mono_ns() < end) { usleep(50000); e = rpc(req); }
    if (e == -11) return -EACCES;
  }
  return e;
}

// Child. Each AudioQueue owns three buffers. mUserData counts real frames
// in a playback buffer, excluding silence used for the last partial one.
struct queue {
  AudioQueueRef aq;
  AudioQueueBufferRef buffers[BUFFERS];
  struct audio_fifo *f;
  unsigned frames;
  _Atomic int running;
};
static struct queue queues[COUNT];

static void output(void *ctx, AudioQueueRef aq, AudioQueueBufferRef b) {
  struct queue *q = ctx;
  if (!q->running) return;
  struct audio_fifo *f = q->f;
  f->completed += (uintptr_t)b->mUserData;
  uint64_t at = f->taken, count = f->written - at;
  if (count > q->frames) count = q->frames;
  float *out = b->mAudioData;
  for (unsigned k = 0; k < count; k++) memcpy(out + 2*k, f->samples[(at+k) % FIFO_SIZE], 8);
  memset(out + 2*count, 0, 8 * (q->frames - count));
  f->taken = at + count;
  b->mUserData = (void *)(uintptr_t)count;
  b->mAudioDataByteSize = q->frames * 8;
  if (AudioQueueEnqueueBuffer(aq, b, 0, NULL) && q->running) f->error = 1;
}
static void input(void *ctx, AudioQueueRef aq, AudioQueueBufferRef b, const AudioTimeStamp *ts,
                  UInt32 packets, const AudioStreamPacketDescription *descs) {
  struct queue *q = ctx;
  if (!q->running) return;
  struct audio_fifo *f = q->f;
  uint64_t at = f->written, count = b->mAudioDataByteSize / 4;
  if (at - f->taken + count > FIFO_SIZE) { f->error = EPIPE; return; }
  float *in = b->mAudioData;
  for (unsigned k = 0; k < count; k++) f->samples[(at+k) % FIFO_SIZE][0] = in[k];
  f->written = at + count;
  if (AudioQueueEnqueueBuffer(aq, b, 0, NULL) && q->running) f->error = 1;
}

static int handle(struct request r) {
  if (r.slot >= COUNT) return -EINVAL;
  if (r.op == AQ_PERMISSION) return snd_permission();
  int rec = r.slot >= SUBSTREAMS;
  struct queue *q = queues + r.slot;
  struct audio_fifo *f = snd_fifos + r.slot;
  if (r.op == AQ_OPEN) {
    if (q->aq || r.rate < 8000 || r.rate > 192000 || !r.frames || r.frames > 768) return -EINVAL;
    if (rec && snd_permission()) return -EACCES;
    unsigned ch = rec ? 1 : 2;
    AudioStreamBasicDescription desc = {
      .mSampleRate = r.rate, .mFormatID = kAudioFormatLinearPCM,
      .mFormatFlags = kAudioFormatFlagsNativeFloatPacked, .mChannelsPerFrame = ch,
      .mFramesPerPacket = 1, .mBytesPerPacket = ch*4, .mBytesPerFrame = ch*4, .mBitsPerChannel = 32,
    };
    q->f = f;
    q->frames = r.frames;
    memset(f, 0, sizeof *f);
    OSStatus e = rec ? AudioQueueNewInput(&desc, input, q, NULL, NULL, 0, &q->aq) :
                       AudioQueueNewOutput(&desc, output, q, NULL, NULL, 0, &q->aq);
    if (e) { fprintf(stderr, "[dockless audio] new queue: %d\n", (int)e); return -ENODEV; }
    for (int j = 0; j < BUFFERS; j++)
      if (AudioQueueAllocateBuffer(q->aq, r.frames * ch * 4, &q->buffers[j])) return -ENOMEM;
    return 0;
  }
  if (!q->aq) return -ENODEV;
  switch (r.op) {
    case AQ_START:
      if (q->running) return -EINVAL;
      q->running = 1;
      for (int j = 0; j < BUFFERS; j++) {
        AudioQueueBufferRef b = q->buffers[j];
        b->mUserData = NULL;
        if (!rec) output(q, q->aq, b);
        else if (AudioQueueEnqueueBuffer(q->aq, b, 0, NULL)) return -EIO;
      }
      {
        OSStatus err = AudioQueueStart(q->aq, NULL);
        if (!err) return 0;
        fprintf(stderr, "[dockless audio] AudioQueueStart: %d\n", (int)err);
        q->running = 0;
        return err == kAudioQueueErr_InvalidDevice ? -ENODEV : -EIO;
      }
    case AQ_PAUSE: return AudioQueuePause(q->aq) ? -EIO : 0;
    case AQ_RESUME: return AudioQueueStart(q->aq, NULL) ? -EIO : 0;
    case AQ_DRAIN:
    case AQ_STOP:
      q->running = 0;
      // An output callback returns the buffer for reuse. The last samples
      // may still be in the device. Only DROP and xruns discard them.
      if (AudioQueueStop(q->aq, r.op == AQ_STOP)) return -EIO;
      if (r.op == AQ_DRAIN) {
        UInt32 running, size = sizeof running;
        do {
          if (AudioQueueGetProperty(q->aq, kAudioQueueProperty_IsRunning, &running, &size)) return -EIO;
          if (running) usleep(1000);  // bounded by the engine's command deadline
        } while (running);
      }
      memset(f, 0, sizeof *f);
      return 0;
    case AQ_CLOSE:
      q->running = 0;
      if (AudioQueueDispose(q->aq, true)) return -EIO;
      q->aq = NULL;
      return 0;
    default: return -EINVAL;
  }
}

int dkl_audio_main(void) {
  struct stat st;
  if (fstat(MEMORY_FD, &st) || st.st_size != SHARED_BYTES) return 1;
  snd_fifos = mmap(NULL, SHARED_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, MEMORY_FD, 0);
  if (snd_fifos == MAP_FAILED) return 1;
  close(MEMORY_FD);
  struct request r;
  while (recv(SOCKET_FD, &r, sizeof r, MSG_WAITALL) == sizeof r) {
    int result = handle(r);
    if (write(SOCKET_FD, &result, sizeof result) != sizeof result) break;
  }
  return 0;
}
