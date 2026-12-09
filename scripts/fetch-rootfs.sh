#!/bin/sh
# Fetch and unpack an Alpine aarch64 minirootfs for tests: scripts/fetch-rootfs.sh DIR
set -eu
DIR=${1:?usage: fetch-rootfs.sh DIR}
VERSION=3.25.0
SHA256=d5b86450b26f7c28fd3a9384615e5b7054d1fb16addcabd8444478598dfb7672
TARBALL=alpine-minirootfs-$VERSION-aarch64.tar.gz
CACHE=${XDG_CACHE_HOME:-$HOME/Library/Caches}/dockless
[ -f "$DIR/etc/alpine-release" ] && exit 0
mkdir -p "$CACHE" "$DIR"
if [ ! -f "$CACHE/$TARBALL" ]; then
  curl -fsSL --connect-timeout 30 --max-time 600 -o "$CACHE/$TARBALL.part" "https://dl-cdn.alpinelinux.org/alpine/v${VERSION%.*}/releases/aarch64/$TARBALL"
  mv "$CACHE/$TARBALL.part" "$CACHE/$TARBALL"
fi
echo "$SHA256  $CACHE/$TARBALL" | shasum -a 256 -c - >/dev/null
tar -xzf "$CACHE/$TARBALL" -C "$DIR"
echo "nameserver 1.1.1.1" > "$DIR/etc/resolv.conf"
# the host user, so tools that look up their uid find it
echo "user:x:$(id -u):$(id -g):user:/root:/bin/sh" >> "$DIR/etc/passwd"
grep -q ":$(id -g):" "$DIR/etc/group" || echo "staff:x:$(id -g):" >> "$DIR/etc/group"
