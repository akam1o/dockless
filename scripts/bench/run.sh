#!/bin/sh
# Where time goes: bench.c (computation, system calls, files, threads, fork) in a container, and
# fsbench.c (the file calls Ruby's require makes) in a container and natively on the same root.
set -eu
cd "$(dirname "$0")/../.."
DOCKLESS=${DOCKLESS:-$PWD/bin/dockless}
ROOT=$PWD/.test-data/rootfs
OUT=$PWD/.test-data/bench
scripts/fetch-rootfs.sh "$ROOT"
mkdir -p "$OUT" "$ROOT/tmp/dockless-bench"
for p in bench fsbench; do zig cc -O2 -target aarch64-linux-musl -static -o "$ROOT/tmp/dockless-bench/$p" "scripts/bench/$p.c"; done
clang -O2 -DPREFIX="\"$ROOT\"" -o "$OUT/fsbench-mac" scripts/bench/fsbench.c
echo "== bench (in a container)"
"$DOCKLESS" run "$ROOT" /tmp/dockless-bench/bench
echo "== fsbench (in a container)"
"$DOCKLESS" run "$ROOT" /tmp/dockless-bench/fsbench
echo "== fsbench (natively, same files)"
"$OUT/fsbench-mac"
