# Build on the dockless BuildKit worker for linux/arm64.
FROM ubuntu:24.04
RUN test "$(dpkg --print-architecture)" = arm64 && apt-get update && \
    apt-get install -y --no-install-recommends \
      ca-certificates curl xz-utils git cmake ninja-build gcc g++ pkg-config patch \
      python3 python3-pip python3-mako python3-yaml python3-packaging bison flex \
      glslang-tools libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev libudev-dev \
      libglvnd-dev libx11-dev libx11-xcb-dev libxcb1-dev libxcb-glx0-dev \
      libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev \
      libxcb-shm0-dev libxcb-xfixes0-dev libxcb-randr0-dev libxshmfence-dev \
      libxrandr-dev libxext-dev libxfixes-dev libxxf86vm-dev libwayland-dev \
      wayland-protocols libpng-dev libvulkan1 && \
    rm -rf /var/lib/apt/lists/*
RUN hash=f824ab770c041a202f532f69e114c971918ed2daff7ea56583d80642564598d0 && \
    printf 'meson==1.9.1 --hash=sha256:%s\n' "$hash" | \
      pip3 install --no-cache-dir --break-system-packages --only-binary=:all \
        --require-hashes -r /dev/stdin

# Match the guest stage in contrib/gpu/Dockerfile.
ARG REV=df1275b06a309052cc7425a37292b3c1df4c2fbc
ARG JOBS=4
WORKDIR /build
RUN curl -fL --retry 4 -o src.tar.gz \
      "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$REV/mesa-$REV.tar.gz" && \
    echo '73dc8b614ee8654a8dcf818c573b886890d94b0ddc1a8e7e403bee629741e68a  src.tar.gz' \
      | sha256sum -c - && \
    tar -xzf src.tar.gz --strip-components=1
COPY mesa-gfxstream-guest.patch wsi-x11-trace.patch /patches/
RUN patch -p1 -F0 < /patches/mesa-gfxstream-guest.patch && \
    patch -p1 -F0 < /patches/wsi-x11-trace.patch && \
    meson setup out --prefix=/opt/guest --libdir=lib --buildtype=release --strip \
      -Dvulkan-drivers=gfxstream -Dgallium-drivers= -Dplatforms=x11 \
      -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false \
      -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dvideo-codecs= \
      -Dvalgrind=disabled -Dlibunwind=disabled && \
    ninja -C out -j "$JOBS" install && \
    ln -s /opt/guest/share/vulkan/icd.d/gfxstream_vk_icd.*json /opt/guest/icd.json && \
    test -s /opt/guest/icd.json
ENV VK_DRIVER_FILES=/opt/guest/icd.json
WORKDIR /
