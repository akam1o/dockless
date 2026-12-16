#!/bin/sh
# Build the GPU's two Mac libraries: scripts/build-gpu.sh [DIR] (default: bin, beside bin/dockless;
# make gpu). gfxstream replays the guest's Vulkan on KosmicKrisp, Mesa's Vulkan on Metal. dockless
# loads them by path. protobuf and abseil are linked into gfxstream, LLVM into build tools only.
# Needs Xcode, cmake, meson, ninja, pkg-config and Python 3.10+, and for Mesa Homebrew's llvm,
# spirv-llvm-translator, libclc, spirv-tools, glslang and bison (or their prefixes in MESA_DEPS).
# Sources, build and signed libraries are kept in .build/gpu.
set -eu
GFXSTREAM_COMMIT="cf47bd2660e7217f5729c91664d36d81c1b3282a"
GFXSTREAM_SHA256="cb3e512211701fb55dfcb94685945203db56656cee096981ca4ad66e1d463189"
ABSEIL_VERSION="20260817.0"
ABSEIL_SHA256="f7e05179df39c45434cad433f5783840bb3788ef322976f9138bc6b72b3a107d"
PROTOBUF_VERSION="36.2"
PROTOBUF_SHA256="3d9642a662d10e68ebae5e53f14dcce5105684212d5078f8e0d47d1ab3ae6b64"
MESA_COMMIT="fda2a4b55540f77e9b0963500933da7343c58ecc"
MESA_SHA256="66cc9a8c039b33a3fb7f2b224d4581cf8e2e2cc4e0d3bf676fd2d1546832a337"
export MACOSX_DEPLOYMENT_TARGET=26.0
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$HERE")
DIR=${1:-$ROOT/bin}
WORK=$ROOT/.build/gpu
PREFIX=$WORK/prefix
GFX=libgfxstream_backend.dylib
KK=libvulkan_kosmickrisp.dylib

# A release starts with an empty bin even when the build was restored.
publish() {
  mkdir -p "$DIR"
  for lib in "$GFX" "$KK"; do
    cp "$WORK/lib/$lib" "$DIR/.$lib.new.$$"
    mv -f "$DIR/.$lib.new.$$" "$DIR/$lib"
  done
  for project in abseil protobuf gfxstream; do
    cp "$WORK/$project/LICENSE" "$ROOT/LICENSES/$project.txt"
  done
  # Mesa and the Khronos headers compiled into it
  cat "$WORK/mesa/licenses/MIT" "$WORK/mesa/licenses/Apache-2.0" > "$ROOT/LICENSES/mesa.txt"
}

inputs=$(cd "$HERE" && shasum -a 256 build-gpu.sh gpu/*.patch)
stamp=$(printf '%s' "$inputs" | shasum -a 256)
if [ -f "$WORK/stamp" ] && [ "$(cat "$WORK/stamp")" = "$stamp" ] &&
   [ -f "$WORK/lib/$GFX" ] && [ -f "$WORK/lib/$KK" ]; then
  publish
  echo "the GPU libraries in $DIR (cached)"
  exit 0
fi

need() {
  command -v "$1" >/dev/null || { echo "build-gpu: $1 is needed" >&2; exit 1; }
}
for t in cmake meson ninja pkg-config curl tar patch xcrun install_name_tool codesign otool; do need "$t"; done
# Xcode's Python 3.9 can precede Homebrew on PATH. Mesa needs its modules
# installed in the same Python 3.10+ environment that runs its generators.
python=python3
python_ok() { "$python" -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null; }
if ! python_ok; then
  if command -v brew >/dev/null; then python="$(brew --prefix)/bin/python3"; fi
  python_ok || { echo "build-gpu: Python 3.10 or later is needed" >&2; exit 1; }
fi
DEPS=${MESA_DEPS:-}
if [ -z "$DEPS" ]; then
  need brew
  for formula in llvm spirv-llvm-translator libclc spirv-tools glslang bison; do
    prefix=$(brew --prefix "$formula")
    [ -d "$prefix" ] || { echo "build-gpu: brew install $formula" >&2; exit 1; }
    DEPS="$DEPS $prefix"
  done
fi
for prefix in $DEPS; do
  [ -d "$prefix" ] || { echo "build-gpu: missing Mesa prefix $prefix" >&2; exit 1; }
done
SDKROOT=$(xcrun --show-sdk-path)
export SDKROOT

# Start from unpatched sources when a pin or patch changes.
rm -rf "$WORK"
mkdir -p "$WORK/lib"
fetch() { # fetch URL SHA256 DIR
  curl --retry 3 -fsSL "$1" -o "$WORK/archive.tar.gz"
  echo "$2  $WORK/archive.tar.gz" | shasum -a 256 -c - >/dev/null
  mkdir -p "$3"
  tar -xzf "$WORK/archive.tar.gz" -C "$3" --strip-components 1
  rm "$WORK/archive.tar.gz"
}


"$python" -m venv "$WORK/venv"
"$WORK/venv/bin/python" -m pip install --quiet --no-cache-dir mako pyyaml packaging
export PATH="$WORK/venv/bin:$PATH"

static_build() {
  src=$1
  shift
  cmake -S "$src" -B "$src-build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_PREFIX_PATH="$PREFIX" -DCMAKE_CXX_STANDARD=17 \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF "$@"
  cmake --build "$src-build"
  cmake --install "$src-build" >/dev/null
}

echo "==> abseil $ABSEIL_VERSION"
fetch "https://github.com/abseil/abseil-cpp/archive/refs/tags/$ABSEIL_VERSION.tar.gz" \
  "$ABSEIL_SHA256" "$WORK/abseil"
static_build "$WORK/abseil" -DABSL_PROPAGATE_CXX_STD=ON

echo "==> protobuf $PROTOBUF_VERSION"
fetch "https://github.com/protocolbuffers/protobuf/releases/download/v$PROTOBUF_VERSION/protobuf-$PROTOBUF_VERSION.tar.gz" \
  "$PROTOBUF_SHA256" "$WORK/protobuf"
# protoc too, from the same source as the library its generated code is compiled against.
static_build "$WORK/protobuf" -Dprotobuf_BUILD_TESTS=OFF \
  -Dprotobuf_ABSL_PROVIDER=package -Dprotobuf_BUILD_SHARED_LIBS=OFF

echo "==> gfxstream $GFXSTREAM_COMMIT"
fetch "https://github.com/google/gfxstream/archive/$GFXSTREAM_COMMIT.tar.gz" "$GFXSTREAM_SHA256" \
  "$WORK/gfxstream"
patch -d "$WORK/gfxstream" -p1 --quiet < "$HERE/gpu/gfxstream.patch"
patch -d "$WORK/gfxstream" -p1 --quiet < "$HERE/gpu/gfxstream-fault-signals.patch"
patch -d "$WORK/gfxstream" -p1 --quiet < "$HERE/gpu/gfxstream-cts.patch"
PATH="$PREFIX/bin:$PATH" PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" \
  meson setup "$WORK/gfx-build" "$WORK/gfxstream" --buildtype release -Db_ndebug=true \
  -Dgfxstream-build=host -Ddefault_library=shared -Dstrip=true
PATH="$PREFIX/bin:$PATH" ninja -C "$WORK/gfx-build"

cp -L "$WORK/gfx-build/host/$GFX" "$WORK/lib/$GFX"

for prefix in $DEPS; do
  PATH="$prefix/bin:$PATH"
  PKG_CONFIG_PATH="$prefix/lib/pkgconfig:$prefix/share/pkgconfig:${PKG_CONFIG_PATH:-}"
done
export PATH PKG_CONFIG_PATH
echo "==> Mesa $MESA_COMMIT"
fetch "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$MESA_COMMIT/mesa-$MESA_COMMIT.tar.gz" \
  "$MESA_SHA256" "$WORK/mesa"
patch -d "$WORK/mesa" -p1 --quiet < "$HERE/gpu/mesa-kosmickrisp-transform-feedback.patch"
patch -d "$WORK/mesa" -p1 --quiet < "$HERE/gpu/mesa-kosmickrisp-rgb32-texel-buffer.patch"
patch -d "$WORK/mesa" -p1 --quiet < "$HERE/gpu/mesa-kosmickrisp-polygon-mode.patch"

COMMON="--buildtype release -Db_ndebug=true -Dplatforms=macos -Degl=disabled -Dglx=disabled \
  -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dgallium-drivers= \
  -Dvulkan-drivers=kosmickrisp -Dgallium-rusticl=false -Dvideo-codecs= -Dtools= -Dvulkan-layers="

echo "==> The build-time compilers (with LLVM)"
# shellcheck disable=SC2086
meson setup "$WORK/tools-build" "$WORK/mesa" $COMMON -Dllvm=enabled
ninja -C "$WORK/tools-build" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 \
  src/kosmickrisp/clc/kk_clc
mkdir -p "$WORK/tools"
cp "$WORK/tools-build/src/compiler/clc/mesa_clc" "$WORK/tools-build/src/compiler/spirv/vtn_bindgen2" \
  "$WORK/tools-build/src/kosmickrisp/clc/kk_clc" "$WORK/tools/"

echo "==> KosmicKrisp (without LLVM)"
# shellcheck disable=SC2086
PATH="$WORK/tools:$PATH" meson setup "$WORK/mesa-build" "$WORK/mesa" $COMMON -Dllvm=disabled \
  -Dmesa-clc=system -Dprecomp-compiler=system -Dspirv-tools=disabled -Dzstd=disabled \
  -Dstrip=true
PATH="$WORK/tools:$PATH" ninja -C "$WORK/mesa-build" src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib

cp "$WORK/mesa-build/src/kosmickrisp/vulkan/$KK" "$WORK/lib/$KK"

# Drop build-time search paths. Nothing but the system beneath either library.
for name in "$GFX" "$KK"; do
  lib=$WORK/lib/$name
  set -- -id "@rpath/$name"
  otool -l "$lib" > "$WORK/load-commands"
  awk '/cmd LC_RPATH/ { getline; getline; sub(/^ *path /, ""); sub(/ \(offset .*/, ""); print }' \
    "$WORK/load-commands" > "$WORK/rpaths"
  while IFS= read -r path; do
    set -- "$@" -delete_rpath "$path"
  done < "$WORK/rpaths"
  install_name_tool "$@" "$lib"
  codesign -f -s - "$lib"
  otool -L "$lib" > "$WORK/dependencies"
  awk -v id="@rpath/$name" '
    NR == 2 && $1 != id { exit 1 }
    NR > 2 && $1 !~ /^\/(usr\/lib|System)\// { print "build-gpu: unexpected dependency", $1; exit 1 }
    END { if (NR < 2) exit 1 }
  ' "$WORK/dependencies" >&2
done
publish
echo "$stamp" > "$WORK/stamp"
echo "the GPU libraries in $DIR"
