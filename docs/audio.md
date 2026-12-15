# Audio

## Enabling audio per container

`docker run --device /dev/snd` gives a container one ALSA card, including **microphone
capture**. Use trusted images only. The CoreAudio helper runs outside the engine sandbox.
Playback requires neither a Mac sound server set up by the user nor PulseAudio in the
container. For example, in an image with alsa-utils installed,

```sh
docker run --rm --device /dev/snd my-image aplay -l
docker run --rm --device /dev/snd my-image aplay -D plughw:0,0 /media/music.wav
```

The same in Compose appears under the service.

```yaml
services:
  player:
    image: my-image
    devices: ["/dev/snd"]
```

- dockless checks `PathOnHost` in `HostConfig.Devices`. The entire directory maps to the
  same path with read and write access (`rwm` or `rw`). The engine rejects remapping and
  restricted access at create time. Requesting an individual node fails with Docker's
  missing-device error. A request for just a playback node must never grant capture.
- Inspect returns the original device mappings. An exec runs in the container's engine
  and sees the same card, open streams and mixer settings. Without the mapping, even
  with `--privileged`, dockless adds no card and starts no helper.
- For a rootfs, use `bin/dockless run --device /dev/snd ROOT aplay -l`. ALSA's
  `hw:0,0` talks to the card directly. `plughw:0,0` also lets libasound convert formats.
  The image's ALSA configuration determines what `default` means.

## The card

`vm/snd_node.c` builds a private tree for each engine. As with the [GPU](gpu.md), path
lookup includes the tree even over image layers. The files in `/dev/snd` appear as
character devices with mode 0666.

| Node | Major and minor | Purpose |
| --- | --- | --- |
| `controlC0` | 116:0 | Card and PCM enumeration, mixer |
| `pcmC0D0p` | 116:16 | Playback |
| `pcmC0D0c` | 116:24 | Capture |

`/proc/asound` has cards, devices, pcm, modules, version, card0/id and both PCM info
files. `/sys/class/sound` has the card's id and number and each node's dev and uevent.
These are discovery files. Ask the control device for current substream availability.
Debian bookworm's aplay, arecord, amixer, speaker-test and PulseAudio with an explicit
ALSA sink need no `/dev/snd/timer` for these paths.

Each open of a PCM gets its own ring and, once configured, its own AudioQueue.
There are 16 playback and 16 capture substreams per engine. Unlike a typical hardware
PCM, concurrent opens of `hw:0,0` work directly. macOS mixes playback across opens
and across containers. There is no need for dmix. Duplicating a descriptor or
inheriting it on fork shares the open.

`amixer set Master 30%`, `amixer set Master mute`, `amixer set Capture 50%` and
`amixer set Capture nocap` affect this container alone. Both gains are linear, start
at 100% and have a separate switch initially on. The engine applies gain during
conversion. Samples already handed to the helper keep their previous gain.

## PCM and timing

- `vm/snd.h` describes the LP64 Linux ALSA layouts. `vm/snd.c` checks the complete
  ioctl number, pins the open across guest copies and waits, and handles control and
  PCM requests. `proc_lock` and the mm lock precede the sound lock. Guest copies and
  vCPU waits run with the sound lock released.
- `vm/snd_params.c` intersects masks and propagates interval constraints in both
  directions. Formats are S16_LE, S24_LE (24 bits in a 32-bit word), S32_LE and
  FLOAT_LE. Rates are 8000–192000 Hz with 1–8 channels. A period is at least 16
  frames and 100 µs, at most one second and 4 MiB. The ring spans 2–1024 periods,
  up to two seconds and 8 MiB.
- READI/WRITEI, READN/WRITEN and MMAP_INTERLEAVED use the same ring. Status,
  control and data are separate shared guest memory objects. Mappings retain their
  storage after close. The last fd closes the queue, even mid-stream.
- PREPARE resets the pointers. The application commits frames through transfers,
  the mapped control page or SYNC_PTR. START or the start threshold starts the
  stream. The worker checks running streams about once a millisecond. Poll and
  select report playback space or captured frames against `avail_min`. An xrun
  reports POLLERR and EPIPE until recovery with PREPARE. DROP discards pending
  audio. DRAIN waits for playback or returns EAGAIN on a nonblocking descriptor.
- Playback advances `hw_ptr` as CoreAudio returns buffers. Data in transit to the
  helper still counts towards delay. Capture advances as samples arrive. Status
  timestamps use the requested wall or monotonic clock. Delay is in PCM frames,
  with callback granularity. It does not measure the speaker's acoustic latency.
  Rewind stops at the frames already handed to the helper.

## CoreAudio and microphone permission

The engine's Seatbelt profile allows no general lookup of Mac audio services.
As for the GPU, the engine spawns a copy of itself (`dockless __audio`) before
entering Seatbelt. The profile is unchanged. The helper inherits a command socket,
an unlinked shared file for fixed-size sample FIFOs and stderr. Guest memory and
paths are never sent to the helper. A failed command channel disables audio.
A three-second deadline bounds each command.

`vm/snd_backend.c` uses AudioQueue for its default-device selection, sample rate
conversion and callback buffers. One queue uses three buffers of at most 4 ms
each. The engine submits up to 16 ms of playback in total. It duplicates mono
to stereo, folds multichannel playback into stereo and copies mono input to each
capture channel. The callbacks move floats between the queues and FIFOs without
taking VM locks.

Only a real capture open asks for microphone permission. `vm/snd_permission.m`
checks AVFoundation authorization in the helper. A denial, restriction or unanswered
prompt (10 seconds) returns EACCES. If access was granted later, reopen the device.
No available input device can also cause PCM setup or start to fail. The Makefile
embeds `signing/Info.plist` with `NSMicrophoneUsageDescription` in the CLI and
signs with the audio-input entitlement. Apps using their own DocklessKit engine
should supply the usage description and enable audio input when signing. An
undetermined authorization without a usage description fails closed.

## Testing

The serialized AudioTests in CDocklessTests advance a manual clock and read back
samples without CoreAudio. The guest tests use a clock paced by the host and silent
capture. These host environment variables are for testing only.

- `DOCKLESS_TEST_AUDIO=1` selects the test backend. No audio helper starts.
- `DOCKLESS_TEST_AUDIO_WAV=/absolute/path/out.wav` also selects it and creates or
  truncates the file. It records the first playback stream to produce samples,
  through hardware free or close, as 16-bit PCM after gain, at the negotiated
  rate and channel count. Use a separate file per engine.

With Debian roots under `.build/snd-roots/{arm64,amd64}/root`, installed alsa-utils,
sox, python3, pulseaudio and pulseaudio-utils, and a built CLI, run from the checkout.

```sh
timeout 300 swift test --filter 'AudioTests|soundSelection'
timeout 120 python3 scripts/test-audio.py
timeout 120 python3 scripts/test-audio.py --pulse
timeout 120 python3 scripts/test-audio.py --coreaudio
timeout 120 python3 scripts/test-audio.py --amd64
```

The PulseAudio check needs permission to bind a local Unix socket. It starts
`pulseaudio -n -F`, checks for `mmap+timer`, runs paplay and checks the recorded
signal. The CoreAudio check mutes Master before speaker-test. It does not request
microphone access. The amd64 smoke test uses the built-in FEXCore translator.

## Open issues

- Real-device playback, latency, default-device changes and microphone authorization
  need testing in a logged-in Mac session. Device loss may require reopening the PCM.
- This is a subset of ALSA. There is no general udev discovery, ALSA timer, MIDI,
  channel map negotiation, mmap planar access or synchronized start of linked PCMs.
  Passing PCM descriptors over Unix sockets and epoll readiness are unimplemented.
- PulseAudio can use an explicitly configured module-alsa-sink. Automatic desktop
  sound server configuration, PipeWire and dmix remain unverified.
