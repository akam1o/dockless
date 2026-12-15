# dockless

**Docker on your Mac without a Linux VM.** No Linux kernel to boot, no memory to set aside for it,
no disk image to grow, no file sharing layer. The docker CLI, docker compose, devcontainers and
Testcontainers talk to dockless as they would to Docker. Linux arm64 programs run natively on Apple
Silicon. The built-in FEXCore translator runs 64-bit and 32-bit Linux x86 programs.

> [!IMPORTANT]
> If a program fails to run under dockless, please
> [open a dockless issue](https://github.com/tnayuki/dockless/issues) first.
> Contact the program's maintainers only if you can reproduce the problem on Linux without dockless.

```sh
docker run --rm -it alpine:3.22 sh    # 0.2 s, and nothing was booted for it
docker compose up -d                  # your compose.yaml as it is
docker build -t app .                 # requires the Docker Buildx plugin
```

## Why

|                                                    | dockless  | Docker Desktop |
| -------------------------------------------------- | --------- | -------------- |
| `docker run --rm alpine true`                      | 0.20 s    | 0.21 s         |
| the same, with nothing running before              | 0.3–0.6 s | 6–7 s          |
| Memory on the Mac for an idle `postgres:17-alpine` | 160 MB    | 3.5 GB         |

M4, 32 GB; Docker Desktop 4.101 as installed; memory is the resident size of all their processes.
Nothing to boot, nothing to size in advance, and a stopped container's memory is the Mac's again.

- **Disk is what your files use.** An image is kept as its layers, each layer's files once however
  many images share it; a container starts as an empty directory over its image and holds only what
  it changes, so ten take the disk of one, and there is no VM disk image that only grows. The
  libraries and programs they map are shared the same way: one copy in memory, the Mac's page cache's.
- **An image's files read where they are.** dockless maps a table of each image's tree and reads its
  layers without unpacking them: a `stat` of a file of the image takes 2.4 µs (2.9 natively),
  opening and reading one 7.4 µs (19 natively), listing a directory 23 µs (90), so `require`,
  `import` and `node_modules` cost what they do on the Mac.
- **Your files, not a copy.** `-v .:/app` is your directory itself (a single file works too), and
  inotify sees your editor's changes, so hot reload just works.
- **Nothing running when nothing runs.** launchd starts the server when a client connects, and it
  ends once idle.
- **Docker's own tools, unchanged**: compose, `docker build`, Testcontainers. 21 widely used official
  images, postgres, mysql, mariadb, redis, mongo, node, python, ruby, php, java and tomcat among them,
  pass Docker Hub's own tests for them (docker-library/official-images's) in `make compat` (all but
  registry's push and pull, Docker itself in a privileged container).
- **Sandboxed.** Each container runs in a Hypervisor.framework VM of its own, and dockless itself in a
  Seatbelt profile limited to the container's files ([Security](#security)).

## Trade-offs

dockless is an early prototype, for development. A runtime with a real Linux kernel in a VM
([Related work](#related-work)) is the one to choose when you need:

- **x86 images that start many programs or generate code at runtime.** The built-in
  [FEXCore translator](docs/x86.md) translates x86 code as each program runs. Repeated
  launches and JIT compilation can be costly. Prefer a linux/arm64 image when available.
- **A real Linux kernel**: privileged containers, namespaces, cgroups, iptables, FUSE, ptrace,
  io_uring.
- **Isolation you can rely on.** dockless keeps containers in ([Security](#security)), but is no kernel:
  do not run untrusted images.
- **Fast system calls.** Each one leaves the VM for dockless: on what a container wrote and on mounted
  files, a `stat` takes 6.8 µs against 1.5 natively. Computation runs at native speed.
- **BuildKit.** Buildx accepts local, HTTP(S), Git and digest-pinned OCI layout contexts. Some exporters and remote sources are unavailable.

The full list is in [What it cannot do](#what-it-cannot-do).

## Install

On an Apple Silicon Mac with macOS 26 or later, from Homebrew (the docker CLI and compose come
with it):

```sh
brew install --cask tnayuki/dockless/dockless
dockless service install              # launchd starts dockless serve on ~/.dockless/docker.sock when needed
docker context create dockless --docker host=unix://$HOME/.dockless/docker.sock
docker context use dockless
```

For `docker compose`, Docker looks for the plugin where Homebrew puts it once
`~/.docker/config.json` says `"cliPluginsExtraDirs": ["/opt/homebrew/lib/docker/cli-plugins"]`.

`brew upgrade` needs nothing more: a server running from the old version ends once it is answering no
request, and launchd starts the new one on the next connection (running containers go on).
`dockless service uninstall` takes the launchd job away again; `brew uninstall --cask --zap dockless`
removes `~/.dockless` too. To build it yourself instead, see [Build from source](#build-from-source).

## Use

Docker's tools as usual:

```sh
docker run --rm -it alpine:3.22 sh
docker run -d --name db -e POSTGRES_PASSWORD=pw -p 5432:5432 postgres:17-alpine
docker exec -it db psql -U postgres
docker compose up -d && docker compose logs -f
docker build -t app .
```

- Images come from any OCI registry, for linux/arm64, linux/amd64 and linux/386 (layers gzip- or
  zstd-compressed), into `~/.dockless` (`$DOCKLESS_HOME`): each layer's files once (`layers/`), the
  tree up to each layer as a table (`chains/`), and containers, each a directory of what it changed
  over its image. The path is kept short because a container's unix sockets become host paths, which
  macOS caps at 104 bytes. The store's format changed in 0.3: images dockless 0.2 pulled, built or
  committed are not read (nor listed), and neither are the containers made of them: pull or build them
  again (an image made by `docker commit` or `docker build` has to be made again); a pull writes the
  image's layers anew in place of 0.2's.
- `~/.dockless` must be on an APFS volume (dockless stops otherwise). See [docs/storage.md](docs/storage.md)
  for the home directory, images and the container file system.
- Time Machine leaves out what can be pulled or built again, and the containers' changes: dockless
  excludes `blobs/`, `refs/`, `i/`, `layers/`, `chains/`, `b/` (builds and their cache), `tmp/`, and the
  containers' roots (`store.noindex/c/`), and builds' cache mounts (`store.noindex/m/`), as `tmutil addexclusion`
  does (`tmutil isexcluded PATH` shows it). Named volumes (`store.noindex/v/`, and `volumes/` for those
  made before 0.4.0) are backed up, as data only they may hold; `tmutil addexclusion` on that directory
  (or on one volume's) leaves them out, and dockless never clears an
  exclusion. Spotlight skips `~/.dockless` as a hidden directory, and the containers' roots
  (`store.noindex/`) wherever `$DOCKLESS_HOME` is.
- Experimental [audio support](docs/audio.md) gives a container an ALSA card with
  `--device /dev/snd`. This enables playback and microphone capture, subject to Mac permission.
  Use trusted images only. The CoreAudio helper runs outside the engine sandbox.
- Experimental [GPU support](docs/gpu.md) exposes `/dev/dri/renderD128` with `--gpus all` or
  `--device /dev/dri`. Use trusted images only. The renderer runs outside the engine sandbox.
- Use `--platform linux/amd64` for 64-bit x86 or `--platform linux/386` for 32-bit x86.
  For example, `docker run --rm --platform linux/386 alpine:3.22 uname -m` prints `i686`.
  On each exec, dockless checks the ELF class and machine type. You can run a 32-bit Linux
  executable inside an amd64 image if it includes the executable's interpreter and libraries.
  [FEXCore](docs/x86.md) translates both x86 modes. The VM runs the translated blocks with
  hardware TSO. A set-ID x86 program runs as its caller.
- Builds default to arm64. A tag keeps each platform pulled under it. Without an explicit
  platform, dockless prefers arm64, then amd64, then 386 among the available images.
- `--init` (compose's `init: true`) runs the command under `docker-init` as Docker does: tini, at the
  version Docker's is, read-only at `/sbin/docker-init` as the container's first process, which reaps
  the orphans that end up under it. It comes with dockless, beside it (a build from source makes it
  with `make init`).
- `-v HOST:GUEST` shows a Mac directory or a single file at GUEST (`:ro` makes writes fail with
  EROFS); it is the Mac's own files, not a copy. A [named volume](docs/storage.md#volumes-and-cache-mounts)
  starts as a copy of the directory where it is mounted. It keeps Linux names like a container's
  root and lives in `~/.dockless/store.noindex/v`. A volume made before 0.4.0 stays in
  `~/.dockless/volumes`.
- `-p 15432:5432` publishes on the Mac's `127.0.0.1:15432`; an unpublished port stays on loopback
  under another number, so two containers can both listen on 5432.
- A network is a set of names: every container shares one virtual network, 10.89.0.0/16, and a
  container's `/etc/hosts` names those on its networks (and their aliases); `host.docker.internal`
  is the Mac. A container's `localhost` is its own.
- `-t` gives the container a terminal of its own: Linux programs see `/dev/pts/0` with their own
  settings (raw mode, echo, the window size) and job control (`^Z`, `fg`, `bg`, a background read
  stopping its job).
- Root is the Mac user, the way a rootless container maps it. `chown` and files a non-root guest
  creates record their owner in an extended attribute, which `stat` reports; `setuid` and friends
  are tracked, and setuid programs (`su`, `sudo`) take effect. Modes the Mac user could not work with
  (a 0444 file, a 0555 directory) are kept usable on the Mac and recorded the same way.
- Like Docker, dockless provides `/etc/resolv.conf` (the Mac's IPv4 name servers, else public ones).

What the API has: containers, execs (`-it` too), logs (`-f`, `--tail`, timestamps), wait, attach,
stop and kill (any of Linux's signals, real-time ones too), pause, stats (CPU and memory), restart
policies, healthchecks, published ports, networks, volumes, `docker cp`, images (pull, tag, remove),
BuildKit sessions and events (while a server runs). Tried with the docker CLI 29.10, docker
compose 5.8 (healthchecks, `depends_on`, builds, `exec -T`, `down -v`) and Testcontainers for Go
(its Ryuk reaper reaches the server through the mounted socket).

### Building images

Install Docker's Buildx plugin and use the default Docker driver on the dockless socket.
Unset `DOCKER_BUILDKIT` and `COMPOSE_BAKE` if you disabled them for an earlier release.

```sh
docker build -t app .
docker buildx build --platform linux/arm64,linux/amd64,linux/386 -t app .
docker buildx bake
docker compose build
```

On first use dockless pulls a digest-pinned version of Docker's official `docker/dockerfile:1`
frontend. It runs as a Linux arm64 program and translates the Dockerfile into BuildKit's LLB
graph. The Swift solver runs each target platform separately and updates the local tag after
all platforms succeed. The engine runs amd64 and 386 commands through its built-in FEXCore translator.

Use the default Buildx `docker` driver with the dockless context. Both the CLI and
Compose can use the built-in builder. Workflows that create a separate builder with
`--driver docker-container` run another BuildKit daemon and nested runc. This mode
is unsupported. In CI, select the dockless context's default builder and omit the
step that creates a separate builder.

Buildx connects over `POST /grpc` and `POST /session`. The old `dockless build` command and
`POST /build` have been removed. `POST /build/prune` remains available.

This implements a subset of BuildKit. Local and named contexts, multi-stage builds, build arguments,
cache mounts, file secrets, extra hosts and `--ulimit` are supported.
`COPY` supports wildcards, `--chown`, `--chmod`, `--exclude` and `--parents`. Named owners
are resolved from the build stage's user and group files.
Predefined proxy arguments such as `HTTP_PROXY` and `NO_PROXY` are passed to `RUN` in
both upper and lower case. Changing these arguments alone preserves the build cache.

Git contexts use the Mac's `/usr/bin/git`. Tags, branches and subdirectories work.
HTTPS contexts can use session authentication. SSH contexts require a client-provided
agent and known host keys. Recursive submodules use anonymous HTTPS and the commits pinned
by the parent repository. Git redirects and private submodule authentication are unsupported.

Use `docker buildx build --ssh default .` with `RUN --mount=type=ssh,required=true …`
to expose an SSH agent for one step. Only forward an agent to a build you trust.
The socket and its connections close at the end of the step. No host key files are copied
into the image.

For OCI layout contexts, use `--build-context base=oci-layout://layout@sha256:…`
with a manifest or image index digest. Buildx serves the blobs over the build session.

Use `docker buildx build --check .` or `--call=outline` for Dockerfile checks and inspection.
Buildx can evaluate source policies over the session, including HTTP sources and registry
image configuration. Source rewrites, source signature checks and network proxy
policies are unsupported.

Buildx `--shm-size` and Dockerfile `RUN --mount=type=tmpfs,target=/work,size=64m`
use a temporary host directory for each RUN. The limit counts the logical sizes of named
regular files across the mount. Deleted files still open and sparse files can therefore
differ from Linux tmpfs accounting. The host filesystem may store data on disk.

`docker buildx du` counts stored layer data and tar metadata once per diff ID.
It excludes cache mounts and does not track last use.
`docker buildx prune -f` keeps snapshots shared with stored images. Add `--all`
to remove the remaining build cache entries. Prune filters are unsupported.

To export the final filesystem to the client,
use `docker buildx build -o type=local,dest=out .` or
`docker buildx build -o type=tar,dest=out.tar .`. The tar contains the files of the final stage.
Multi-platform outputs have one directory per target, such as `linux_arm64/`, `linux_amd64/` and `linux_386/`.
Merging platforms with `platform-split=false` is unsupported.

Use `docker buildx build -o type=oci,dest=image.tar .` for an OCI image archive or
`docker buildx build --push -t localhost:5000/app:dev .` to publish an image.
Use `-o type=oci,tar=false,dest=layout` for an OCI layout directory.
For a single-platform Docker image archive, use
`docker buildx build -t app:dev -o type=docker,dest=image.tar .`.
The tag goes into the archive. Use `--load` to put an image in the local store.
Image exports preserve layer boundaries and diff IDs for newly pulled and built layers.
A base stored before tar metadata was recorded may be combined into a single layer.
Recompression can change registry blob digests. See [storage](docs/storage.md).

Registry uploads use HTTP on loopback and HTTPS elsewhere. Buildx supplies Basic credentials
or fetches a Bearer token through the build session. Token endpoints must share the registry
origin, with an exception for Docker Hub's authentication service. Upload redirects and custom
frontends are unsupported.

Registry pushes and OCI archives support `--annotation` on the index, manifests and
per-platform manifest descriptors. Buildx requests minimal provenance by default.
The exporter attaches an unsigned in-toto statement to each platform manifest.
Use `--provenance=false` to omit these statements or
`BUILDX_NO_DEFAULT_OCI_ARTIFACT=true` for the older attestation manifest format.
The local image store retains the image filesystem and configuration only.

Use `--provenance=mode=max` with a registry or OCI exporter to include SLSA v1
provenance for a Dockerfile build. The statement includes the LLB operations,
build arguments, labels, source URLs, resolved materials and secret or SSH IDs.
Treat it as public when pushing. Keep credentials out of build arguments,
Dockerfile commands and URLs. Pass secret values through `--secret`.
Build history continues to store minimal provenance.

Max mode requires registry-resolvable base images.

Use `--sbom=true` with a registry or OCI output to scan the final filesystem
of each image with `docker/buildkit-syft-scanner:stable-1`. To select a different
BuildKit-compatible scanner, pass `--sbom=generator=IMAGE`. The scanner runs
in a Linux guest with a read-only copy of the final filesystem. Only use a
scanner you trust with the image contents. The exporter attaches SPDX statements
to the image alongside any provenance. Scanning extra stages and contexts is
unsupported.

Use `--cache-to=type=inline` or `--build-arg BUILDKIT_INLINE_CACHE=1` to embed cache
records in the image config. Inline cache covers only layers in the final image.
To reuse it on another dockless worker, push the image and import its registry tag.

```sh
docker buildx build --cache-to=type=inline --push -t localhost:5000/app:latest .
docker buildx build --cache-from=type=registry,ref=localhost:5000/app:latest .
```

For a separate cache, use a local directory outside the context or an OCI registry tag.

```sh
docker buildx build --cache-to=type=local,dest=../app-cache .
docker buildx build --cache-from=type=local,src=../app-cache .
docker buildx build --cache-to=type=registry,ref=localhost:5000/app:cache,mode=max .
docker buildx build --cache-from=type=registry,ref=localhost:5000/app:cache .
```

The cache uses gzip layers and the BuildKit cache configuration format with dockless
operation keys. Reuse is tested between dockless workers. Import only trusted caches.
The default mode exports layers in the final image. For separate caches, `mode=max`
also publishes intermediate steps, which can include files omitted from the final image.
Cache mounts are excluded.
Re-pull older base images missing tar metadata before exporting. Registry cache imports
can use the Buildx session for authentication. If a cache index is unavailable, for
example on the first build, Buildx shows a warning and the build continues.

Use `docker buildx history ls`, `inspect`, `export` and `rm` to manage build records.
History includes naming fields, timing, status, step counts and output digests.
For successful image builds, Buildx can read an unsigned SLSA v0.2 predicate per platform
with `--metadata-file`. It records the frontend, platform and build times. The materials list
and build arguments are omitted. History omits console logs and traces.

Use `--progress=plain` to see Dockerfile loading, named LLB operations, stdout and stderr
from RUN commands, and export progress. A stalled client can lose log output once the
pending log buffer reaches 4 MiB.

### From other tools and libraries

Anything that speaks the Docker Engine API can use dockless: Docker's SDKs (Go's `client`, Python's
`docker`, Node's `dockerode`), Testcontainers, IDEs and their devcontainers. What they need to know:

- **Point them at the socket with `DOCKER_HOST`.** A tool that reads the docker CLI's contexts
  needs nothing more: it uses the one `docker context use dockless` chose, or the one
  `DOCKER_CONTEXT=dockless` names. Most libraries do not read them; they read `DOCKER_HOST`, else
  try `/var/run/docker.sock` (which may be Docker Desktop's, or not there at all):

  ```sh
  export DOCKER_HOST=unix://$HOME/.dockless/docker.sock
  ```

  A tool that knows only `/var/run/docker.sock` can be given dockless's with
  `sudo ln -sf $HOME/.dockless/docker.sock /var/run/docker.sock`, in place of Docker Desktop's link
  there (Docker Desktop puts its own back when it starts with that setting on).
- **Testcontainers** needs only `DOCKER_HOST`, as above: its Ryuk reaper, a container that mounts
  the server's socket, then reaches dockless's. Published ports are on `127.0.0.1`, where
  Testcontainers looks for them on a unix socket host.

### When a result may not be Linux's

dockless records what a container asked for that it does not have or only approximates: a system call
it has no answer for, an ioctl or `fcntl` it does not know, a `prctl` or socket option Linux has that it
refuses, a socket option it keeps and reads back but does not apply, a `MAP_SHARED` mapping it cannot
share as Linux would.
The program usually goes on, but its result (a test run, a benchmark, a built layer) may not be the
one it would have on Docker. What programs try first and do as well without (`io_uring` where they
fall back to epoll, a thread's name) is left out. The record is the container's, its execs' included:

```sh
docker inspect -f '{{json .Dockless.Unsupported}}' app   # [] when there is nothing
dockless unsupported app                                  # a line each: kind, name, the processes
```

A build says it after the `RUN` step: `unsupported here: prctl PR_SET_PDEATHSIG (postgres)`.

## Security

A container is kept in by three layers: its own VM, dockless's checks, and a Seatbelt profile around
dockless. Still, do not run untrusted images: dockless is young, unaudited and acts with your user's rights.

- The guest's memory is a VM's: guest code cannot touch dockless's memory or the Mac's, and every system
  call is a Linux one dockless answers. The large part of dockless that does so — paths, files, sockets — is
  the attack surface, not a kernel.
- So every dockless process also enters a Seatbelt profile before any guest code runs: files only within
  the container's root, its bind mounts (read-only ones read-only), its virtual network directory
  and a private scratch directory (plus the system libraries, read-only); exec only of dockless itself;
  listening only on loopback (Seatbelt lets a bind to 0.0.0.0 through but refuses connections
  arriving from other interfaces); outgoing IP connections allowed; unix sockets only within the
  container's root and its bind mounts (a socket shared read-only, such as
  `-v /var/run/docker.sock:/var/run/docker.sock:ro`, can still be connected to, as in Docker), so
  dockless cannot reach the server's socket or an ssh-agent nobody passed it. A profile that cannot be
  entered, or would be cut short, stops dockless rather than running unconfined.
- Paths are resolved inside the container root in user space, and the host call that then uses one
  refuses a symlink anywhere in it, so a guest thread that swaps a directory for a link in between
  gets an error, not the Mac's file. Fd numbers, address ranges and buffer spans a call carries are
  checked before dockless uses them, and fds a call makes or passes are never read back from guest
  memory (`Tests/IntegrationTests/Guest/boundary.c`). `/dev` shows a fixed set of host devices;
  processes, signals and SysV IPC are the container's own; without a virtual network, wildcard binds
  stay on loopback. Outgoing IP connections (including to the Mac at 10.89.255.254) are not confined.
- seccomp: a program's own filters (`seccomp(2)`, `prctl(PR_SET_SECCOMP)`) run as Linux runs them, and
  `docker run --security-opt seccomp=FILE` puts a Docker profile on a container's processes and its
  execs. **Unlike Docker, dockless puts no profile on by default**: a container without
  `--security-opt seccomp=FILE` runs unconfined, as with `seccomp=unconfined` (Docker's default profile
  may follow once its effect on images is known). There is no user notification (`SCMP_ACT_NOTIFY`).
- The server's socket (`~/.dockless/docker.sock`) is your user's alone (mode 0600): whoever can
  connect to it can run anything as you, as with Docker's.
- Pulling verifies every manifest, config and layer digest (a layer's uncompressed one too, against
  the config's diff ID), accepts only canonical SHA-256 digests,
  talks HTTPS only (redirects too, and the registry's token is not carried to another host; a
  registry on loopback that does not answer HTTPS is spoken to over HTTP, as Docker allows), reads
  no more than a descriptor declares, refuses paths and whiteouts that would leave the root, and
  fails on any error reading a layer. A layer's device nodes are kept for the guest to see; the Mac
  never has them.

## In an app

An app can run containers itself, without the server, through the Swift package's `DocklessKit`
library. The engine never runs in the app's own process: the process it runs in becomes the
container's kernel (sandboxed to the container's files, its signals taken, its one VM), so each
container is an engine process the app spawns. The app's own executable can be that engine: it calls
`Engine.runIfInvoked()` first thing in `main` and is signed with the `com.apple.security.hypervisor`
entitlement (`signing/dockless.entitlements`). SwiftPM links [FEXCore](docs/x86.md) statically
through `DocklessKit`, so the app can run 64-bit and 32-bit x86 programs without a separate FEX installation.

```swift
import DocklessKit

Engine.runIfInvoked()  // `MyApp run ...`: this process is a container's kernel, and exits with it

// a root filesystem's tar (ubuntu-base, say) made an image; no registry
for d in ["chains", "upper"] { try FileManager.default.createDirectory(atPath: "\(store)/\(d)", withIntermediateDirectories: true) }
try Layers.importLayer(parent: nil, blob: "rootfs.tar.gz", diffID: "sha256:<its uncompressed digest>", out: "\(store)/chains/<digest>")
var c = Configuration(root: "\(store)/upper", image: "\(store)/chains/<digest>", command: ["/bin/bash", "-l"])
c.mounts = [.init(host: projectDir, guest: "/project")]
let ctr = try Container.start(c)  // ctr.input, ctr.output, ctr.error; ctr.signal(15); ctr.waitUntilExit()
```

What the container writes goes to `root`, over the image. With no virtual network, what it listens
on is the Mac's loopback. Pulls and builds stay the server's (`DklCore`).

## How it works

Each container gets one Hypervisor.framework VM with no kernel in it: its programs run natively at
EL0, and the dockless process is their kernel. Every exception (a system call, a page fault) leaves the VM
for dockless, which keeps the page tables, schedules the threads and answers Linux system calls with
Darwin ones. An image's files are read from its layers where they are; what a container writes, and
what it mounts, are the Mac's own files, and sockets the Mac's own sockets, which is where the start,
the memory and the file sharing above come from. The command is `dockless`; the library is
`libdockless`.

- **The VM** (`Sources/CDockless/vm`). One Hypervisor.framework VM per container. Its EL1 holds only
  a vector table whose every entry is `hvc`; the guest runs at EL0 with 4 KB pages and a 48-bit
  address space. Each guest thread is a host thread with its own vCPU, kept while it waits in a
  system call as long as plenty are free and given back once they run short (a VM has at most 64),
  so a container can have many more threads than that.
- **Memory.** Guest memory is one host region handed out in 16 KB chunks. Each address space is also
  mirrored at a 512 GB host window, 1 GB region by region as regions come into use (a region's
  neighbours in the neighbouring slots where those are free), so the system call layer reaches guest
  memory with plain pointers. `fork` shares chunks copy-on-write, a run of them through the window at
  a time; `MAP_SHARED` memory, files mapped shared and SysV segments are objects every mapping shares.
- **Processes.** Processes, threads, `fork`/`clone`/`exec`/`wait`, signals (frames, `sigaltstack`,
  `signalfd`, timers, stops and `SIGCONT`), futexes, fd tables and `/proc` are dockless's own, per
  container. A terminal (`-t`) is the Mac's own, its line discipline Darwin's: dockless converts termios
  and keeps the foreground group and session as guest ids (`Sources/CDockless/vm/tty.c`). Faults and
  undefined instructions reach the guest as signals, so JITs (V8, the JVM, BEAM) and programs that
  probe CPU features work; ID registers are answered as Linux emulates them for EL0.
- **System calls** (`Sources/CDockless/sys`): errno, signal numbers, flags and structures are
  converted; paths are resolved inside the root like a chroot would; epoll runs on kqueue, eventfd on
  a pipe, timerfd on dispatch timers, inotify on FSEvents (so it sees changes the Mac makes to
  mounted directories too).
- **Images** (`Sources/CDockless/sys/index.c`, `overlay.c`, `vfd.c`). A pull reads each layer's tar
  once (gzip and zstd as it streams; its digest checked against the config's diff ID): the files'
  contents go to `layers/<diffID>`, the tree up to that layer to a table at `chains/<chainID>`
  (canonical path → the stat Linux gives, a link's target, a directory's children, where a file's
  bytes are). A container's root is its own directory over that table: a path is looked up in the
  directory, then in the table, which dockless maps (a whiteout, an empty file flagged `UF_OPAQUE`, hides
  the image's entry; a directory so flagged hides the image's below it), and what the directory
  lacks is remembered until it changes. An image's file opened to read needs no host fd: its guest
  fd stands for a range of the layer's file, read with `pread`. Mapped privately (a program, a
  library), its pages are the layer's own: each layer's file is mapped read-only into guest memory
  past RAM as it is first needed, shared by every process and container and the Mac's page cache,
  and copied only when written. For that a layer's file gives the files likely to be mapped (ELF
  files, and any of 1 MB or more) 16 KB pages of their own; the rest it packs. Writing to one,
  or changing its metadata, copies it into the container's directory first; removing one leaves a
  whiteout. A build step's changes become a layer the same way back: its directory as a tar.
- **Lookups.** Outside the image's table (a container's own files, mounts) resolving a path costs a
  readlink per component; in a root only dockless changes (a container's, a build stage's)
  directories proven to be no symlink are remembered until anything is removed or renamed (in any
  engine on that root), and whether a file carries dockless's attributes is
  remembered against its ctime. A guest that swaps an ancestor directory away and back in the instant
  a file's attributes are listed can have that file show the Mac's owner and mode until its ctime
  changes; nothing outside the root is reachable that way.
- **The server** (`Sources/DklCore/API`, Swift, behind a thin `Sources/dockless`): `dockless serve` answers
  the Docker Engine API and keeps no container going itself. Each container has a monitor, dockless in a
  session of its own (`Monitor.swift`): it starts the engine (`dockless run [options] ROOTFS PATH`, the
  engine's own entry, which a build's RUN uses too), writes its output to the container's log and
  its state to a file, applies the restart policy, runs the healthcheck, and on a socket of its own
  takes attach, signals (passed to the guest's first process through the engine's control fd), stop,
  pause and resize. A server reads the files and asks the monitors, so it can end, and be started
  again, while containers run. The store, pulls and builds are there too.
- **Execs** (`vm/exec.c`): `docker exec`'s process (a healthcheck's too) is one the container's engine
  makes, as runc makes one in the container's namespaces: in its pid namespace, its sockets, eventfds and
  futexes the other processes'. The exec's monitor runs a client in an engine's place (`dockless run --exec
  ROOTFS PATH`), which hands the engine its stdin, stdout and stderr on a unix socket with the command, and
  stands for the process until it ends (signals passed on, its exit code its own); with `-t`, a pty of its
  own, `/dev/pts/1` on inside. A container a dockless before 0.4 started takes no execs: restarted, it does.

## Related work

- [Noah](https://github.com/linux-noah/noah) (2016–2020) ran Linux x86_64 programs on Intel Macs
  the same way: a Hypervisor.framework VM with no kernel in it, its system calls answered by the
  host process with Darwin ones. dockless does that on Apple Silicon, and puts images, builds and the
  Docker Engine API on top.
- WSL 1 and gVisor also answer Linux system calls without a Linux kernel: in Windows's kernel, and
  in a user-space kernel on Linux.
- Docker Desktop, OrbStack, colima and Apple's `container` run a real Linux kernel in a VM:
  everything a kernel has, for a VM's start, memory and file sharing.

## What it cannot do

By design, or not without much more work:

- 32-bit x86 programs; a process whose memory is spread over more than 512 GB of its address space.
- More than about a hundred containers at once: macOS allows 128 VMs, shared with every other
  hypervisor user on the Mac.
- Isolation you can rely on; namespaces, cgroups, mount, iptables, raw sockets, ptrace.
- Real users underneath: every file is your uid's on the Mac. Inside, guest users' permissions are
  judged as Linux judges them (owner, group and supplementary groups, mode bits, sticky and
  set-group-ID directories, Docker's default capabilities with `--cap-add` and `--cap-drop`), a
  bind mount's files by the owner and mode the container sees (yours show as root's); but a Mac
  program, or anything outside dockless, is not held to them, and a directory's mode changed from
  the Mac is seen by lookups only after the container's next chmod, chown, rename or removal.

Not yet:

- io_uring, `/sys` beyond the CPU count; pseudo-terminals made inside a container (`/dev/ptmx`:
  `script`, tmux, an sshd).
- A file mapped `MAP_SHARED` agrees with `read` and `write` inside the container: a read of a range
  the mappings hold writes those bytes to the file first (one copy, as Linux keeps), so a Mac program
  changing the same bind-mounted file at the same time can lose to them. Otherwise it reaches the
  file on `msync` and `munmap`: the Mac, other containers and a `MAP_PRIVATE` mapping of the same
  file see the mapping's writes only after one. Every shared mapping of one file is the same memory,
  at any 4 KB offset and address (CoreCLR's W^X views of its memfd: its code written through one, run
  through another). A mapping that lines the file up in 16 KB chunks differently from its first one
  (fixed where it does not) has its pages one by one: dockless's own access to them goes through the
  page tables (system calls' buffers, futexes, signal frames); a host call it hands such a page to
  directly may answer EFAULT or miss the page, and the calls whose arguments dockless still reads
  through its window (some structures) end the engine with a message naming the address. Two threads reading or
  writing through one shared file offset at the same moment can have a write reach the mapping at
  the other's offset.
- A lock on an image's file open to read does not see a lock on the same file once a write copied
  it into the container. `COPY --from` a stage or an image writes that tree out once per build.
- In the API: network and block I/O numbers in
  stats; networks keep names apart, not addresses (a container that knows another's address
  reaches it); events only while a server runs.

## Build from source

Use Xcode's Swift 6 toolchain. SwiftPM compiles [FEXCore](BUILDING.md#fex) and its dependencies
from the sources included in dockless. See [Updating FEXCore](BUILDING.md#updating-fexcore).

```sh
make release && make install   # bin/dockless, signed with the hypervisor entitlement (and make init's bin/docker-init, make gpu's libraries), into /usr/local/bin (DEST_DIR=... elsewhere)
dockless service install            # then the docker context, as above; brew install docker docker-compose for the CLI
```

```sh
make               # bin/dockless (debug)
make test          # unit tests (the server, builds, pulls, the engine without a VM)
make integration   # dockless on Linux programs, and Docker's own CLI and compose on dockless serve; needs zig
make init          # bin/docker-init, what --init runs a container's command under (make install takes it too); needs zig
```

[BUILDING.md](BUILDING.md) has the rest: configurations, coverage, compatibility and benchmarks,
installing, formatting, debugging.

## License

[MIT License](LICENSE). dockless includes Zstandard's decompressor (BSD,
`Sources/CZstd`), FEXCore and its dependencies, and `--init`'s tini; [NOTICE](NOTICE)
lists them, [LICENSES/](LICENSES) has their texts, and the release's dockless.zip carries all three.
