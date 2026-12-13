# Vulkan and OpenGL on dockless with X11

This Ubuntu 24.04 arm64 image runs `vkcube` (Vulkan) and `glxgears` (OpenGL
through GLX and Zink) against a local TigerVNC server. Both clients render
through gfxstream on Metal. For direct display they pass dma-bufs over the
Unix X socket using DRI3 and schedule frames with Present. Xvnc still reads
the pixels through GBM and copies them into its VNC framebuffer.

## Build and run

On a Linux Docker host with an arm64 builder, run these commands from the
repository root. Substitute a registry and repository you can push to and
dockless can pull from. No GPU is needed for the build. The two Mesa builds
can run concurrently, so lower `JOBS` if memory is tight.

```sh
image=registry.example.com/team/gpu-x:arm64
docker build --platform linux/arm64 --build-arg JOBS=4 -t "$image" contrib/gpu
docker push "$image"
```

Use a registry because dockless does not support `docker load`. Its classic
builder supports multiple stages, but this Mesa build is unverified there.

On the Mac, put `libgfxstream_backend.dylib` and `libvulkan_kosmickrisp.dylib`
beside `dockless` (included in the release zip, or run `make && make gpu`).
Developers can override the library directory with `DOCKLESS_GPU` on
`dockless serve`. Each container still needs `--gpus all` or
`--device /dev/dri`. Use trusted images only. The renderer
runs in a separate process outside the engine sandbox.

```sh
DOCKLESS_HOME="$PWD/.build/gpu-test/home" \
  bin/dockless serve --socket /tmp/dkl-gpu-d5.sock
```

In another terminal on the Mac, use the same image name as above.

```sh
export DOCKER_HOST=unix:///tmp/dkl-gpu-d5.sock
image=registry.example.com/team/gpu-x:arm64
docker pull "$image"
docker run --rm --gpus all "$image"
```

The default command, `gpu-x-demo`, needs read/write access to
`/dev/dri/renderD128`. It starts Xvnc on `:1` and stops it on exit.
TigerVNC 1.15.0 advances Present at **1 Hz** without a VNC viewer. The demo
keeps a shared loopback RFB connection open without requesting pixels.
To inspect the animation, connect a second shared viewer to the container's
loopback port 5901 through a trusted tunnel. VNC has no authentication.
Keep it on loopback. X11 TCP is disabled.

## Check the output

1. Look for DRI3, Present and GLX, gfxstream over KosmicKrisp,
   `nullDescriptor = true` and a Zink renderer in `glxinfo -B`.
2. In the direct run, check **both** applications for lines like these.

   ```text
   gpu-x: DRI3 PixmapFromBuffer accepted stride=2048 PRIME-buffer-blit=no
   gpu-x: Present complete serial=1 mode=0 msc=42 ust_us=1234567
   ```

   A Metal run on an M4 reached about 60 fps for both applications with
   correct colors and motion. Compare successive `ust_us` timestamps for
   the first six frames. Later samples are logged every 60 frames. The cube
   rate includes startup. A completion can include a skipped frame, so check
   the pixels in VNC too.
3. The comparison uses `MESA_VK_WSI_DEBUG=sw` for clients only. Rendering
   stays on the GPU. Expect `SW WSI PutImage` or `SW WSI MIT-SHM`. The demo
   exits nonzero if a workload fails or expected path evidence is missing.

## Troubleshooting

Pass these settings with `docker run --rm --gpus all -e NAME=value "$image"`.

- `GPU_X_VIEWER=0` disables the RFB connection. With no other viewer,
  300 FIFO frames take about 300 seconds and hit the 45-second timeout.
- `GPU_X_SW_MODE=sw,noshm` forces PutImage in the comparison. MIT-SHM is
  optional and unverified on dockless. Its presence in `xdpyinfo` is insufficient.
- `VK_LOADER_DEBUG=error,warn,driver` shows ICD selection. The default
  `/opt/guest/icd.json` uses Mesa df1275b for Zink's null descriptors.
  `VK_DRIVER_FILES=/opt/mesa/icd.json` tries the older 25.2.8 guest instead.
- `ZINK_GFXSTREAM_LINEAR_IMPORT=0` tests without the import workaround.
  Stock Xvnc passes an fd without a layout modifier. The demo sets this
  option to 1 for Xvnc alone so Zink accepts it as LINEAR. Only use this
  with trusted producers of compatible images. An unknown modifier does
  not guarantee linear layout and a mismatch can corrupt pixels.
- For `PRIME-buffer-blit=yes`, check that the client and server see the same
  DRM node and PCI identity. Set `DOCKLESS_GPU_TRACE=1` on serve to trace
  PRIME imports. See [container requirements and tracing](../../docs/gpu.md#what-the-container-needs).

## Patches and licenses

All five patches follow the [Mesa MIT license](../../LICENSES/mesa.txt).
The Dockerfile applies the line location fix before wide-line emulation,
then the linear import workaround to Mesa 25.2.8. The separate df1275b
guest patch handles device identification, Linux fds and missing row pitches.
Both builds include `wsi-x11-trace.patch` for **diagnostic logging**.
The demo sets `GPU_X_TRACE=1` and checks the resulting DRI3, Present and
software WSI messages. Leave it unset for ordinary applications.

TigerVNC 1.15.0 (GPLv2) is downloaded as an unmodified arm64 binary deb
during the build. No TigerVNC source or binary is vendored or patched here.
