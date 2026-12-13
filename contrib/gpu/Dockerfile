# Build with --platform linux/arm64. No GPU is needed at build time.
FROM ubuntu:24.04 AS fetch
RUN test "$(dpkg --print-architecture)" = arm64 && apt-get update && \
    apt-get install -y --no-install-recommends ca-certificates curl xz-utils
WORKDIR /build

FROM fetch AS vnc
RUN curl -fL --retry 4 -o /tigervncserver.deb \
      https://downloads.sourceforge.net/project/tigervnc/stable/1.15.0/ubuntu-24.04LTS/arm64/tigervncserver_1.15.0-1ubuntu1_arm64.deb && \
    echo 'b1a6083506e8c23fd73d9b6b44301441649e4fb0f26ada0e2eb7496656c4c863  /tigervncserver.deb' | sha256sum -c -

FROM fetch AS toolchain
RUN apt-get install -y --no-install-recommends \
    gcc g++ ninja-build pkg-config patch python3-pip python3-mako python3-yaml \
    python3-packaging bison flex glslang-tools libdrm-dev libexpat1-dev \
    zlib1g-dev libzstd-dev libudev-dev libglvnd-dev libx11-dev libx11-xcb-dev \
    libxcb1-dev libxcb-glx0-dev libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev \
    libxcb-sync-dev libxcb-shm0-dev libxcb-xfixes0-dev libxcb-randr0-dev \
    libxshmfence-dev libxrandr-dev libxext-dev libxfixes-dev libxxf86vm-dev && \
    echo 'meson==1.9.1 --hash=sha256:f824ab770c041a202f532f69e114c971918ed2daff7ea56583d80642564598d0' | \
    pip3 install --no-cache-dir --break-system-packages --only-binary=:all: --require-hashes -r /dev/stdin
ARG JOBS=4

FROM toolchain AS mesa
RUN curl -fL --retry 4 -o src.tar.xz https://archive.mesa3d.org/mesa-25.2.8.tar.xz && \
    echo '097842f3e49d996868b38688db87b006f7d4541e93ce86d2f341d8b3e7be7c93  src.tar.xz' | sha256sum -c - && \
    tar -xJf src.tar.xz --strip-components=1
COPY zink-line-emulation-location.patch zink-wide-lines.patch zink-gfxstream-linear-import.patch wsi-x11-trace.patch /patches/
RUN set -eu; for p in zink-line-emulation-location zink-wide-lines zink-gfxstream-linear-import wsi-x11-trace; do \
      patch -p1 -F0 < "/patches/$p.patch"; done; \
    meson setup out --prefix=/opt/mesa --libdir=lib --buildtype=release --strip \
      -Dgallium-drivers=zink -Dvulkan-drivers=gfxstream -Dplatforms=x11 \
      -Dglx=dri -Dglvnd=enabled -Degl=enabled -Dgbm=enabled \
      -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dvideo-codecs= \
      -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false; \
    ninja -C out -j "$JOBS" install; \
    ln -s /opt/mesa/share/vulkan/icd.d/gfxstream_vk_icd.*json /opt/mesa/icd.json; \
    test -s /opt/mesa/icd.json

# X11 guest with nullDescriptor support for Zink.
FROM toolchain AS guest
ARG REV=df1275b06a309052cc7425a37292b3c1df4c2fbc
RUN curl -fL --retry 4 -o src.tar.gz "https://gitlab.freedesktop.org/mesa/mesa/-/archive/$REV/mesa-$REV.tar.gz" && \
    echo '73dc8b614ee8654a8dcf818c573b886890d94b0ddc1a8e7e403bee629741e68a  src.tar.gz' | sha256sum -c - && \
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

FROM ubuntu:24.04
COPY --from=vnc /tigervncserver.deb /tmp/
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    /tmp/tigervncserver.deb xkb-data xfonts-base x11-utils vulkan-tools mesa-utils \
    libgbm1 libvulkan1 libgl1-mesa-dri libglx0 libegl1 libdrm2 libudev1 \
    libx11-xcb1 libxcb-glx0 libxcb-dri2-0 libxcb-dri3-0 libxcb-present0 libxcb-sync1 \
    libxcb-shm0 libxcb-xfixes0 libxcb-randr0 libxxf86vm1 libexpat1 libzstd1 && \
    mkdir -p /var/lib/xkb && \
    ln -sf /usr/bin/Xtigervnc /usr/local/bin/Xvnc && \
    rm -rf /var/lib/apt/lists/* /tmp/tigervncserver.deb
COPY --from=mesa /opt/mesa /opt/mesa
COPY --from=guest /opt/guest /opt/guest
ENV LD_LIBRARY_PATH=/opt/mesa/lib \
    LIBGL_DRIVERS_PATH=/opt/mesa/lib/dri \
    GBM_BACKENDS_PATH=/opt/mesa/lib/gbm \
    __GLX_VENDOR_LIBRARY_NAME=mesa \
    __EGL_VENDOR_LIBRARY_FILENAMES=/opt/mesa/share/glvnd/egl_vendor.d/50_mesa.json \
    MESA_LOADER_DRIVER_OVERRIDE=zink \
    VK_DRIVER_FILES=/opt/guest/icd.json
COPY gpu-x-demo /usr/local/bin/
RUN set -eu; chmod +x /usr/local/bin/gpu-x-demo; \
    test -s "$__EGL_VENDOR_LIBRARY_FILENAMES"; \
    for lib in /opt/guest/lib/libvulkan_gfxstream.so /opt/mesa/lib/libvulkan_gfxstream.so \
        /opt/mesa/lib/libGLX_mesa.so.0 /opt/mesa/lib/libEGL_mesa.so.0 \
        /opt/mesa/lib/gbm/dri_gbm.so /opt/mesa/lib/dri/zink_dri.so /usr/bin/Xtigervnc; do \
      ldd "$lib" > /tmp/deps; if grep 'not found' /tmp/deps; then exit 1; fi; done; \
    command -v vkcube; command -v glxgears
CMD ["/usr/local/bin/gpu-x-demo"]
