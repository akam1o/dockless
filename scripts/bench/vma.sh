#!/bin/sh
# The engine's area list under a W^X JIT's churn: vmabench.c in a container, about 17,000 areas changed by
# 8 threads (mmap, mprotect, munmap). VMABENCH_ARCH=x86_64 runs an x86-64 build (FEX, or the translator
# with DOCKLESS_TRANSLATE=1); arguments go to vmabench: [threads] [areas] [ops per thread].
set -eu
cd "$(dirname "$0")/../.."
DOCKLESS=${DOCKLESS:-$PWD/bin/dockless}
ARCH=${VMABENCH_ARCH:-aarch64}
ROOT=$PWD/.test-data/rootfs
scripts/fetch-rootfs.sh "$ROOT"
mkdir -p "$ROOT/tmp/dockless-bench"
zig cc -O2 -target "$ARCH-linux-musl" -static -o "$ROOT/tmp/dockless-bench/vmabench-$ARCH" scripts/bench/vmabench.c
"$DOCKLESS" run "$ROOT" "/tmp/dockless-bench/vmabench-$ARCH" "$@"
