#!/bin/bash
# Usage: cts-mac.sh LIST OUTDIR. Run directly against KosmicKrisp.
set -eu

list=${1:?Specify a case list}
out=${2:?Specify an output directory}
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
root=$(cd "$here/../../.." && pwd -P)
lib=${KK_LIB:-$root/bin/libvulkan_kosmickrisp.dylib}
lib=$(cd -- "$(dirname -- "$lib")" && pwd -P)/$(basename -- "$lib")
test -f "$lib"
loader=$(brew --prefix vulkan-loader)/lib
test -f "$loader/libvulkan.dylib"
export CTS=$root/.build/gpu-cts/mac
test -x "$CTS/deqp-vk"
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
export VK_DRIVER_FILES=$out/kosmickrisp.json
python3 - "$lib" > "$VK_DRIVER_FILES" <<'PY'
import json
import sys

json.dump({
    "file_format_version": "1.0.1",
    "ICD": {"library_path": sys.argv[1], "api_version": "1.3.0"},
}, sys.stdout)
PY
# deqp-vk dlopens libvulkan.dylib from its directory (the runner's cwd). DYLD_LIBRARY_PATH
# would not survive /usr/bin/timeout, which SIP protects.
ln -sf "$loader/libvulkan.dylib" "$CTS/libvulkan.dylib"
exec "$here/cts-run.sh" "$list" "$out"
