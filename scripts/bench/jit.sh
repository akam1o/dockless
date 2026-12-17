#!/bin/sh
# The translator's own costs: jitbench.c, an x86-64 program writing, running and rewriting W^X code
# from 8 threads, in a container. "lookup": 32768 functions every thread shares and 4096 of its own
# (the lookup tables); "compile": 16384 functions of its own, rewritten eight times (the compiler and
# its locks). DOCKLESS_TRANSLATE=1 runs them under the translator; DOCKLESS_STATS=1 adds the counts.
set -eu
cd "$(dirname "$0")/../.."
DOCKLESS=${DOCKLESS:-$PWD/bin/dockless}
ROOT=$PWD/.test-data/rootfs
scripts/fetch-rootfs.sh "$ROOT"
mkdir -p "$ROOT/tmp/dockless-bench"
zig cc -O2 -target x86_64-linux-musl -static -o "$ROOT/tmp/dockless-bench/jitbench" scripts/bench/jitbench.c
echo "== lookup"
"$DOCKLESS" run "$ROOT" /tmp/dockless-bench/jitbench 8 32768 4096 4 4
echo "== compile"
"$DOCKLESS" run "$ROOT" /tmp/dockless-bench/jitbench 8 1 16384 8 1
