#!/bin/sh
set -eu
cd "$(dirname "$0")/../../.."
out="$PWD/.build/fex-host/tests"
mkdir -p "$out/root" "$out/tmp"
export TMPDIR="$out/tmp" ZIG_GLOBAL_CACHE_DIR="$PWD/.build/zig-global" ZIG_LOCAL_CACHE_DIR="$PWD/.build/zig-local"
for src in scripts/fex/host/tests/*.c; do
  name=$(basename "$src" .c)
  zig cc -target x86_64-linux-musl -static -O2 -ffp-contract=off -pthread \
    -fPIE -pie "$src" -o "$out/root/$name"
done
zig cc -target x86_64-linux-musl -static -O2 -fno-pie -no-pie \
  scripts/fex/host/tests/a.c -o "$out/root/exec"
zig cc -target x86_64-linux-musl -static -O2 Tests/IntegrationTests/Guest/x86.c -o "$out/root/x86"
