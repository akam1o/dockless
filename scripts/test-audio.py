#!/usr/bin/env python3
"""Offline ALSA tests for a prepared Debian root. See docs/audio.md."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import tempfile
import wave

repo = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--pulse", action="store_true", help="also run PulseAudio and paplay in the guest")
parser.add_argument("--coreaudio", action="store_true", help="also run a muted speaker-test on the Mac")
parser.add_argument("--amd64", action="store_true", help="smoke test with the built-in x86-64 translator")
args = parser.parse_args()
root = repo / ".build/snd-roots" / ("amd64" if args.amd64 else "arm64") / "root"
command = [repo / "bin/dockless", "run"]



def run(*argv, device=True, real=False, dump=None, stdin=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("DOCKLESS_TEST_AUDIO")}
    if not real:
        env["DOCKLESS_TEST_AUDIO"] = "1"
    if dump:
        env["DOCKLESS_TEST_AUDIO_WAV"] = str(dump)
    cmd = command + (["--device", "/dev/snd"] if device else []) + [root, *argv]
    r = subprocess.run(cmd, env=env, text=True, input=stdin, stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=20)
    if r.returncode or "Transfer failed" in r.stdout or "Write error" in r.stdout or "[dockless audio]" in r.stdout:
        raise RuntimeError(f"{argv[0]} exited {r.returncode}\n{r.stdout}")
    return r.stdout


def audio(path):
    with wave.open(str(path)) as w:
        assert w.getsampwidth() == 2
        return w.getframerate(), w.getnchannels(), w.readframes(w.getnframes())


def playback(index, mmap=False):
    path = tmp / f"out{index}.wav"
    run("aplay", *(["-M"] if mmap else []), "-D", "hw:0,0", f"{guest}/tone.wav", dump=path)
    rate, channels, data = audio(path)
    assert (rate, channels) == (48000, 2)
    # aplay pads its last period with silence.
    assert data.startswith(samples) and not any(data[len(samples):])


xrun = """
import ctypes as c, time
a = c.CDLL("libasound.so.2")
p = c.c_void_p()
assert a.snd_pcm_open(c.byref(p), b"hw:0", 0, 0) == 0
assert a.snd_pcm_set_params(p, 2, 3, 1, 48000, 0, 40000) == 0
buf = (c.c_short * 4800)()
assert a.snd_pcm_writei(p, buf, 4800) == 4800
time.sleep(0.1)
assert a.snd_pcm_writei(p, buf, 4800) == -32
assert a.snd_pcm_prepare(p) == 0
assert a.snd_pcm_writei(p, buf, 4800) == 4800
assert a.snd_pcm_close(p) == 0
"""

# The sink opens at the tone's rate: a rate change reopens the PCM, and the WAV dump keeps the first stream only.
pulse = """
set -eu
export XDG_RUNTIME_DIR="$1"
export PULSE_SERVER="unix:$1/pulse/native"
cat > "$1/start.pa" <<'PA'
load-module module-native-protocol-unix auth-anonymous=1
load-module module-alsa-sink device=hw:0,0 sink_name=dockless mmap=1 tsched=1 rate=48000
set-default-sink dockless
PA
pulseaudio -n -F "$1/start.pa" --exit-idle-time=-1 --daemonize=no --disable-shm -vv > "$1/log" 2>&1 &
pid=$!
trap 'kill "$pid" 2>/dev/null || true; wait "$pid" || true' EXIT
# Fail with the server log if socket creation failed (e.g. a sandbox that denies bind).
for i in $(seq 1 50); do
    pactl list short sinks 2>/dev/null | grep -q dockless && break
    kill -0 "$pid" 2>/dev/null || break
    sleep .1
done
pactl list short sinks | grep -q dockless || { cat "$1/log"; exit 1; }
grep 'device.access_mode = "mmap+timer"' "$1/log"
paplay "$1/tone.wav" || { tail -100 "$1/log"; exit 1; }
grep -F 'application.name = "paplay"' "$1/log"
"""

run("sh", "-ec", "test ! -e /dev/snd && test ! -e /proc/asound", device=False)
for tool in ("aplay", "arecord"):
    listing = run(tool, "-l")
    assert "card 0: Dockless" in listing and "Subdevices: 16/16" in listing
assert "Dockless" in run("cat", "/proc/asound/cards")
assert "116:16" in run("cat", "/sys/class/sound/pcmC0D0p/dev")
print("discovery OK", flush=True)
with tempfile.TemporaryDirectory(dir=root / "tmp", prefix="audio-") as path:
    tmp = Path(path)
    guest = "/tmp/" + tmp.name
    run("sox", "-n", "-r", "48000", "-b", "16", "-c", "2", guest + "/tone.wav",
        "synth", "0.375", "sine", "440", "vol", "0.1")
    _, _, samples = audio(tmp / "tone.wav")
    assert any(samples)
    playback(0)
    playback(1, mmap=True)
    print("RW and mmap PCM samples OK", flush=True)
    if args.amd64:
        raise SystemExit(0)
    run("sh", "-ec", """
        amixer set Master 32% mute
        amixer get Master | grep -F '[32%] [off]'
        amixer set Capture 80% cap
        amixer get Capture | grep -F '[80%] [on]'
        aplay "$1/tone.wav"
    """, "sh", guest, dump=tmp / "mute.wav")
    muted = audio(tmp / "mute.wav")[2]
    assert len(muted) >= len(samples) and not any(muted)
    run("arecord", "-d", "1", "-f", "S16_LE", guest + "/rec.wav")
    assert audio(tmp / "rec.wav") == (8000, 1, bytes(16000))
    run("speaker-test", "-t", "sine", "-l", "1", dump=tmp / "sine.wav")
    assert any(audio(tmp / "sine.wav")[2])
    print("mixer, capture and speaker-test OK", flush=True)
    run("sh", "-ec", 'aplay "$1" & pid=$!; aplay -M "$1"; wait "$pid"', "sh", guest + "/tone.wav")
    # PulseAudio sends SCM_CREDENTIALS as its only ancillary data on connect.
    run("python3", "-", stdin="""
import os, socket, struct
a, b = socket.socketpair()
cred = struct.pack("iii", os.getpid(), os.getuid(), os.getgid())
assert a.sendmsg([b"hello"], [(socket.SOL_SOCKET, socket.SCM_CREDENTIALS, cred)]) == 5
assert b.recv(5) == b"hello"
""")
    with ThreadPoolExecutor(2) as pool:
        list(pool.map(playback, (2, 3)))
    print("two players, one and two engines OK", flush=True)
    run("python3", "-", stdin=xrun)
    print("xrun recovery and mid-stream close OK", flush=True)
    if args.pulse:
        run("sh", "-s", "--", guest, stdin=pulse, dump=tmp / "pulse.wav")
        assert any(audio(tmp / "pulse.wav")[2])
        print("PulseAudio mmap+timer and paplay OK", flush=True)
    if args.coreaudio:
        run("sh", "-ec", """
            amixer set Master 0% mute
            amixer get Master | grep -F '[0%] [off]'
            speaker-test -t sine -l 1
        """, real=True)
        print("muted CoreAudio OK", flush=True)
