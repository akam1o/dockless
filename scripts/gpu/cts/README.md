# Vulkan CTS through dockless and KosmicKrisp

From the repository root on an Apple silicon Mac, build dockless and its GPU
libraries with `make && make gpu`. Install the Xcode command-line tools, CMake,
Ninja, Python 3, the Docker CLI, and the Homebrew `vulkan-loader`.

Start a dedicated server with its own home and an unused socket. Keep it
running in this terminal. Always give the test server a separate
`DOCKLESS_HOME` and socket to protect the launchd server.

```bash
DOCKLESS_HOME="$PWD/.build/gpu-cts/server-home" \
  bin/dockless serve --socket /tmp/dockless-cts.sock
```

In a second terminal at the repository root, point the Docker CLI at that
socket and build the guest image, both CTS binaries, and the case lists.

```bash
export DOCKER_HOST=unix:///tmp/dockless-cts.sock
scripts/gpu/cts/build.sh all
```

Run `build.sh image|linux|mac|lists` for individual steps. The build reuses
existing outputs. Set `JOBS` to change the default of four build jobs.
The Linux build uses the `dockless-cts` image and stages CTS under
`.build/gpu-cts/linux`. The native build stages CTS under `.build/gpu-cts/mac`.

Try `quick.txt` first with separate output directories. Use the same list
for both sides of the full comparison. The core list has 54,254 cases. The native run
takes about 15 minutes and the dockless run about 90 minutes on an M4. The selected tests run without showing windows
on the Mac.

```bash
base=.build/gpu-cts
list=$base/lists/core.txt
scripts/gpu/cts/cts-mac.sh "$list" "$base/mac-out"
scripts/gpu/cts/cts-dkl.sh "$list" "$base/dkl-out"
scripts/gpu/cts/compare.sh "$base/mac-out" "$base/dkl-out"
```

Re-run a command with the same list and output directory to resume it.
Use a fresh output directory for a different list or a fresh run.
The dockless wrapper replaces a container after renderer loss or a nonzero
CTS exit and appends its output to `dkl-out/container.log`. It stops after
50 container attempts per invocation or when progress stops. It starts
deqp-vk again every 500 cases (`CTS_BATCH`), because the gfxstream guest
driver leaks a render node per VkInstance and dockless has 1024 of them.
`CTS_TIMEOUT` caps one deqp-vk run (default six hours). The runner
records interrupted cases as `Crash` and logs abnormal exits in `crashes.txt`.

Set `KK_LIB` to use a different KosmicKrisp dylib for the native run.
The comparison writes case-level transitions and problem lists under
`dkl-out/compare/`. A case with results on only one side appears as
`Missing` on the other side.
