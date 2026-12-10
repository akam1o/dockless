#!/bin/bash
# A FEX-Emu bundle for linux/amd64 images (Sources/DklCore/Fex.swift): bin/FEX and bin/FEXServer from the
# FEX PPA, linked against /.dockless/fex/lib, where the engine shows the bundle (run --fex); lib/ with their
# aarch64 libraries from Ubuntu's base image; share/fex-emu. Needs a docker that runs linux/arm64 Ubuntu
# (for patchelf). Writes DEST (default ~/.dockless/fex).
#
#   scripts/fex-bundle.sh [DEST]
set -euo pipefail
DEST="${1:-${DOCKLESS_HOME:-$HOME/.dockless}/fex}"
FEX_VERSION="${FEX_VERSION:-2612-1~n}"
FEX_FLAVOR="${FEX_FLAVOR:-armv8.4}"
UBUNTU_BASE="${UBUNTU_BASE:-ubuntu-base-24.04.5-base-arm64.tar.gz}"
UBUNTU_BASE_SHA256="${UBUNTU_BASE_SHA256:-a91d5a93010193712d346d761372b7c9db6dfcf093893161c64ca107f05914f2}"

work=$(mktemp -d /tmp/fex-bundle.XXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/dl" "$work/root" "$work/deb" "$work/out"

curl -fsSL -o "$work/dl/fex.deb" \
    "https://ppa.launchpadcontent.net/fex-emu/fex/ubuntu/pool/main/f/fex-emu-$FEX_FLAVOR/fex-emu-${FEX_FLAVOR}_${FEX_VERSION}_arm64.deb"
curl -fsSL -o "$work/dl/base.tar.gz" "https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/$UBUNTU_BASE"
echo "$UBUNTU_BASE_SHA256  $work/dl/base.tar.gz" | shasum -a 256 -c - >/dev/null

tar -xzf "$work/dl/base.tar.gz" -C "$work/root" 2>/dev/null || true
(cd "$work/deb" && tar -xf "$work/dl/fex.deb" && tar -xf data.tar.* -C "$work/root")

docker run --rm --platform linux/arm64 -v "$work:/w" ubuntu:24.04 sh -c '
set -e
apt-get -qq update >/dev/null && apt-get -qq install -y patchelf >/dev/null 2>&1
R=/w/root B=/w/out
mkdir -p $B/bin $B/lib $B/share
cp $R/usr/bin/FEX $R/usr/bin/FEXServer $B/bin/
cp -a $R/usr/share/fex-emu $B/share/
for l in ld-linux-aarch64.so.1 libc.so.6 libm.so.6 libstdc++.so.6 libgcc_s.so.1; do cp -L $R/lib/aarch64-linux-gnu/$l $B/lib/; done
for b in FEX FEXServer; do patchelf --set-interpreter /.dockless/fex/lib/ld-linux-aarch64.so.1 --force-rpath --set-rpath /.dockless/fex/lib $B/bin/$b; done
'

rm -rf "$DEST"
mkdir -p "$(dirname "$DEST")"
cp -R "$work/out" "$DEST"
echo "$DEST"
