#!/bin/bash
# Usage: build.sh [image|linux|mac|lists|all]. Docker steps require the test DOCKER_HOST.
set -eu

tag=vulkan-cts-1.4.7.2
image=dockless-cts
jobs=${JOBS:-4}

cts_ready() {
    [ -x "$1/deqp-vk" ] && [ -d "$1/vulkan" ] &&
        [ "$(cat "$1/.cts-tag" 2>/dev/null)" = "$tag" ]
}

build_cts() (
    dest=$1
    shift
    if cts_ready "$dest"; then
        return
    fi
    mkdir -p "$dest"
    cd "$dest"
    if [ ! -d "src-$tag/.git" ]; then
        git clone --depth 1 --branch "$tag" https://github.com/KhronosGroup/VK-GL-CTS.git "src-$tag"
    fi
    (
        cd "src-$tag"
        python3 external/fetch_sources.py
    )
    cmake -S "src-$tag" -B "build-$tag" -G Ninja -DCMAKE_BUILD_TYPE=Release "$@"
    cmake --build "build-$tag" --parallel "$jobs" --target deqp-vk
    rm -rf vulkan
    cp -R "src-$tag/external/vulkancts/data/vulkan" .
    mkdir -p vk-default
    cp "src-$tag"/external/vulkancts/mustpass/main/vk-default/*.txt vk-default/
    cp "build-$tag/external/vulkancts/modules/vulkan/deqp-vk" .
    printf '%s\n' "$tag" > .cts-tag
)

if [ "${1:-}" = _linux-build ]; then
    build_cts /output -DDEQP_TARGET=default
    exit
fi

here=$(cd -- "$(dirname -- "$0")" && pwd -P)
root=$(cd "$here/../../.." && pwd -P)
output=$root/.build/gpu-cts

build_image() {
    : "${DOCKER_HOST:?Set DOCKER_HOST to the isolated dockless test socket}"
    unset DOCKER_CONTEXT
    if docker image inspect "$image" >/dev/null 2>&1; then
        return
    fi
    context=$output/context
    mkdir -p "$context"
    cp "$here/Dockerfile" "$root/contrib/gpu/mesa-gfxstream-guest.patch" \
        "$root/contrib/gpu/wsi-x11-trace.patch" "$context/"
    DOCKER_BUILDKIT=0 docker build --platform linux/arm64 --build-arg "JOBS=$jobs" \
        -t "$image" "$context"
}

build_linux() {
    if cts_ready "$output/linux"; then
        return
    fi
    : "${DOCKER_HOST:?Set DOCKER_HOST to the isolated dockless test socket}"
    unset DOCKER_CONTEXT
    mkdir -p "$output/linux"
    docker run --rm --platform linux/arm64 -e "JOBS=$jobs" \
        -v "$output/linux:/output" -v "$here/build.sh:/build-cts.sh:ro" \
        "$image" bash /build-cts.sh _linux-build
}

build_lists() {
    if [ -s "$output/lists/core.txt" ] && [ -s "$output/lists/quick.txt" ]; then
        return
    fi
    mustpass=$output/linux/vk-default
    if [ ! -d "$mustpass" ]; then
        mustpass=$output/mac/vk-default
    fi
    "$here/lists.sh" "$mustpass" "$output/lists"
}

case ${1:-all} in
    image) build_image ;;
    linux) build_linux ;;
    mac) build_cts "$output/mac" ;;
    lists) build_lists ;;
    all)
        build_image
        build_linux
        build_cts "$output/mac"
        build_lists
        ;;
    *) echo "Usage: $0 [image|linux|mac|lists|all]" >&2; exit 2 ;;
esac
