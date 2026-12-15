#!/usr/bin/env python3
"""Offline engine checks. Compare a separately built int-0.4.0 engine on the same rootfs."""
import argparse
import hashlib
import os
import re
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

base = Path(__file__).resolve().parents[3]
work = base / ".build/fex-host/tests"
root = work / "root"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--reference", type=Path, help="int-0.4.0 executable with its runner alongside")
parser.add_argument("--before", type=Path, help="unmodified in-engine FEX build for the timed comparison")
parser.add_argument("--samples", type=int, default=0, help="timed repetitions after warmup")
parser.add_argument("--engine", type=Path, default=base / "bin/dockless")
args = parser.parse_args()
env = os.environ.copy()
env.update(DOCKLESS_HOME=str(work / "store"), TMPDIR=str(work / "tmp"))
for key in ("DOCKLESS_DEBUG", "DOCKLESS_VMLOG", "DOCKLESS_STATS"):
    env.pop(key, None)
work.mkdir(parents=True, exist_ok=True)
for sub in ("store", "tmp"):
    (work / sub).mkdir(exist_ok=True)
subprocess.run([base / "scripts/fex/host/build-tests.sh"], env=env, check=True)
block = bytes(4 << 20)
(work / "input").write_bytes(block)
expected = {
    "a world": "hello world (99999, 99011)",
    "b": "one two three (13 bytes)",
    "c": "median=80b6e88b9038ca08 hash=9f9f24d97131e011 sums=11151912.2109375000 11184951.7890625000",
    "d": "threads=4 mutex=4000 atomic=200000",
    "f": hashlib.sha256(block).hexdigest(),
    "fork": "hello child (99999, 99011)\nwait=0 parent=7",
    "exec world": "hello world (99999, 99011)",
    "kick": "kick",
    "signal": "signal=2 altstack=1",
    "x87": "x87=3.375",
}


def run(case, mode="guest", fault=None, directory=root):
    settings = env.copy()
    cmd = [args.before if mode == "before" else args.engine, "run"]
    if mode == "reference":
        cmd = [args.reference, "run", "--amd64", args.reference.resolve().with_name("dkl-amd64")]
    if case == "low cache":
        settings["DOCKLESS_STATS"] = "1"
    if fault:
        settings["DOCKLESS_VMLOG"] = "1"
    cmd.extend(["-e", "MESSAGE=hello", directory, *("/" + case).split()])
    with (work / "input").open("rb") as data:
        start = time.perf_counter_ns()
        proc = subprocess.run(cmd, env=settings, stdin=data, capture_output=True, timeout=20)
        ms = (time.perf_counter_ns() - start) / 1e6
    if fault:
        ok = proc.returncode == 139 and fault in proc.stderr.decode()
    else:
        ok = proc.returncode == 0 and proc.stdout == (expected[case] + "\n").encode()
    if case == "low cache":
        ok = ok and re.search(rb"FEX reuse [1-9]\d* ", proc.stderr) and re.search(rb"FEX cache [1-9]\d* blocks [1-9]\d* bytes", proc.stderr)
    if not ok:
        raise SystemExit(f"{mode} {case} exit {proc.returncode}\n{proc.stdout!r}\n{proc.stderr!r}")
    return ms


modes = ["guest", "reference"] if args.reference else ["guest"]
if args.before:
    modes.append("before")
timed = list(expected)
for case, output in expected.items():
    for mode in modes:
        run(case, mode)
    print(case, output, flush=True)
for _ in range(9):
    run("d")
expected["features"] = "ok"
for mode in modes:
    run("features", mode)
print("CPU features passed", flush=True)
expected["branches"] = "ok"
for mode in modes:
    run("branches", mode)
print("backward branches passed", flush=True)
expected["indirect"] = "ok"
for mode in modes:
    run("indirect", mode)
print("indirect branches passed", flush=True)
expected["low x"] = "ok"
run("low x")
expected["watch"] = "ok"
run("watch")
print("private JIT writes passed", flush=True)
expected["low group"] = "ok"
run("low group")
expected["low cache"] = "ok"
run("low cache")
for case, diagnostic in {
    "e": "0x123456789abc",
    "low r": "0x20000021",
    "low w": "0x20000008",
    "low b": "0x20001000",
    "low n": "0x21000000",
}.items():
    run(case, fault=diagnostic)
print("guest pthread x10, link remap and five faults passed", flush=True)

signals = "spin 1\nticks 1 kept 1 1 1 1\nsegv 1\nucontext 1 1 1"
extra = {
    "order": "tso=1",
    "x86": "x86_64 200000 /x86\nchild renamed\nchild viafd",
    "x86 cpuinfo": "cpuinfo 1",
    "x86 seccomp": "exec getppid -1 42\nseccomp 0 getppid -1 42 poll -1 43 brk -1 44 thread 1 child 7",
    "x86 lookup": "lookup ok",
    "x86 smc": "smc 1 1 1 1 1",
    "x86 clock": "clock 0 1 1 1 1 3",
    "x86 legacy": ("poll 0 1 1\nselect 0 0\nalarm 5 pause -1 1\ntime 1\nepoll -1 1 1 1\n"
                   "getdents 0 22 20\nutime 1 1\nmknod 0 1"),
    "x86 async": signals,
    "x86 ymm": "ymm 1 1 1",
    "x86 storm": "storm 0",
}
expected.update(extra)
for case in extra:
    if case == "x86 legacy":
        # The FIFO and directory entries must be new on every invocation.
        with tempfile.TemporaryDirectory(dir=work) as path:
            tmp = Path(path)
            (tmp / "tmp").mkdir()
            os.link(root / "x86", tmp / "x86")
            run(case, directory=tmp)
    else:
        run(case)
    print(case, "passed", flush=True)
run("x86 async die", fault="0x18")
print("guest fatal signal passed", flush=True)
if args.samples:
    with (work / "times.csv").open("w") as out:
        print("case,sample,mode,ms", file=out)
        for case in timed:
            times = {mode: [] for mode in modes}
            for i in range(args.samples):
                # With three engines cycle through all six orders.
                shift = i % 3 if len(modes) == 3 else 0
                order = modes[shift:] + modes[:shift]
                for mode in order[::1 if i % 2 == 0 else -1]:
                    ms = run(case, mode)
                    times[mode].append(ms)
                    print(case, i, mode, ms, sep=",", file=out)
            print(case, "median ms", {k: round(median(v), 3) for k, v in times.items()})
