# dockless

Run Linux arm64 containers on Apple Silicon macOS without a Linux VM, with Docker's own tools: the
docker CLI, docker compose, devcontainers and Testcontainers talk to dkl as they would to Docker. The
command is `dkl`; the library is `libdockless`.

Each container gets one Hypervisor.framework VM with no kernel in it: its programs run natively at
EL0, and the dkl process is their kernel. Every exception (a system call, a page fault) leaves the VM
for dkl, which keeps the page tables, schedules the threads and answers Linux system calls with
Darwin ones. Files are the Mac's own files and sockets the Mac's own sockets, so a container starts
in milliseconds and takes the memory and disk its processes actually use. Nothing stays running when
no container does: launchd starts the server when a client connects, and it ends once idle.

Early prototype. Its scope is the widely used Docker Hub images that have arm64 builds, for
development. What needs a real Linux kernel — amd64-only images, privileged containers, kernel
features such as iptables or FUSE, isolation you can rely on — is left to VM-based runtimes.

## Security

Do not run untrusted images. Guest code runs in its own VM, so it reaches nothing of the Mac but
through dkl; but dkl acts for it with your user's rights:

- The guest's memory is a VM's: guest code cannot touch dkl's memory or the Mac's, and every system
  call is a Linux one dkl answers. The large part of dkl that does so — paths, files, sockets — is
  the attack surface, not a kernel.
- So every dkl process also enters a Seatbelt profile before any guest code runs: files only within
  the container's root, its bind mounts (read-only ones read-only), its virtual network directory
  and a private scratch directory (plus the system libraries, read-only); exec only of dkl itself;
  listening only on loopback (Seatbelt lets a bind to 0.0.0.0 through but refuses connections
  arriving from other interfaces); outgoing connections allowed. A profile that cannot be entered,
  or would be cut short, stops dkl rather than running unconfined.
- Paths are resolved inside the container root in user space, and the host call that then uses one
  refuses a symlink anywhere in it, so a guest thread that swaps a directory for a link in between
  gets an error, not the Mac's file. Fd numbers, address ranges and buffer spans a call carries are
  checked before dkl uses them, and fds a call makes or passes are never read back from guest
  memory (`Tests/IntegrationTests/Guest/boundary.c`). `/dev` shows a fixed set of host devices;
  processes, signals and SysV IPC are the container's own; without a virtual network, wildcard binds
  stay on loopback. Outgoing connections (including to the Mac at 10.89.255.254) are not confined.
- The server's socket (`~/.dockless/docker.sock`) is your user's alone (mode 0600): whoever can
  connect to it can run anything as you, as with Docker's.
- Pulling verifies every manifest, config and layer digest, accepts only canonical SHA-256 digests,
  talks HTTPS only (redirects too, and the registry's token is not carried to another host; a
  registry on loopback that does not answer HTTPS is spoken to over HTTP, as Docker allows), reads
  no more than a descriptor declares, refuses whiteouts that would leave the root, excludes device
  nodes and fails on any extraction error.

## Install

On an Apple Silicon Mac with macOS 26 or later, from Homebrew (the docker CLI and compose come
with it):

```sh
brew install --cask tnayuki/dockless/dockless
dkl service install              # launchd starts dkl serve on ~/.dockless/docker.sock when needed
docker context create dockless --docker host=unix://$HOME/.dockless/docker.sock
docker context use dockless
```

For `docker compose`, Docker looks for the plugin where Homebrew puts it once
`~/.docker/config.json` says `"cliPluginsExtraDirs": ["/opt/homebrew/lib/docker/cli-plugins"]`.

Nothing stays running: launchd holds the socket and starts the server when a client connects, and
the server ends once idle. `dkl service uninstall` takes it away again; `brew uninstall --cask
--zap dockless` removes `~/.dockless` too. To build it yourself instead, see
[Build from source](#build-from-source).

## Use

Docker's tools as usual:

```sh
docker run --rm -it alpine:3.22 sh
docker run -d --name db -e POSTGRES_PASSWORD=pw -p 5432:5432 postgres:17-alpine
docker exec -it db psql -U postgres
docker compose up -d && docker compose logs -f
docker build -t app .
```

- Images come from any OCI registry, linux/arm64 only, into `~/.dockless` (`$DKL_HOME`): blobs,
  unpacked images, and containers, each an APFS clone of its image. The path is kept short because a
  container's unix sockets become host paths, which macOS caps at 104 bytes.
- `-v HOST:GUEST` shows a Mac directory or a single file at GUEST (`:ro` makes writes fail with
  EROFS); a named volume is a directory in `~/.dockless/volumes`, which starts as a copy of what the
  image has where it is mounted. Both are the Mac's own files, not a copy.
- `-p 5432:15432` publishes on the Mac's `127.0.0.1:15432`; an unpublished port stays on loopback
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
- Like Docker, dkl provides `/etc/resolv.conf` (the Mac's IPv4 name servers, else public ones).

What the API has: containers, execs (`-it` too), logs (`-f`, `--tail`, timestamps), wait, attach,
stop and kill (any of Linux's signals, real-time ones too), pause, stats (CPU and memory), restart
policies, healthchecks, published ports, networks, volumes, `docker cp`, images (pull, tag, remove),
the classic `/build` and events (while a server runs). Tried with the docker CLI 29.10, docker
compose 5.8 (healthchecks, `depends_on`, builds, `exec -T`, `down -v`) and Testcontainers for Go
(its Ryuk reaper reaches the server through the mounted socket).

Builds take Dockerfiles as BuildKit reads them: stages, `ARG` scoping (`TARGETARCH` and friends),
heredocs, `COPY --from`/`--chown`/`--chmod`/`--parents`/`--exclude`, `.dockerignore` with `!` and
`**`, `ADD` of local archives and of URLs (`--checksum`), `HEALTHCHECK`, `ONBUILD`, and `RUN
--mount` with `type=cache` (kept between builds), `type=bind`, `type=secret` (from `docker build
--secret`; never in the image or the cache) and `type=tmpfs`. Each step's result is an APFS clone
kept in a cache keyed by the steps before it and, for copies, the files' contents. Clients that
want BuildKit itself (`docker buildx`, compose's bake) are given the classic builder:
`DOCKER_BUILDKIT=0` and `COMPOSE_BAKE=false` say so where a client does not fall back on its own.

## Build from source

With Xcode's Swift 6 toolchain:

```sh
make release && make install   # bin/dkl, signed with the hypervisor entitlement, into /usr/local/bin (DEST_DIR=... elsewhere)
dkl service install            # then the docker context, as above; brew install docker docker-compose for the CLI
```

```sh
make               # bin/dkl (debug)
make test          # unit tests (the server, builds, pulls, the engine without a VM)
make integration   # dkl on Linux programs, and Docker's own CLI and compose on dkl serve; needs zig
```

[BUILDING.md](BUILDING.md) has the rest: configurations, coverage, compatibility and benchmarks,
installing, formatting, debugging.

## How it works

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
  `signalfd`, timers, stops and `SIGCONT`), futexes, fd tables and `/proc` are dkl's own, per
  container. A terminal (`-t`) is the Mac's own, its line discipline Darwin's: dkl converts termios
  and keeps the foreground group and session as guest ids (`Sources/CDockless/vm/tty.c`). Faults and
  undefined instructions reach the guest as signals, so JITs (V8, the JVM, BEAM) and programs that
  probe CPU features work; ID registers are answered as Linux emulates them for EL0.
- **System calls** (`Sources/CDockless/sys`): errno, signal numbers, flags and structures are
  converted; paths are resolved inside the root like a chroot would; epoll runs on kqueue, eventfd on
  a pipe, timerfd on dispatch timers, inotify on FSEvents (so it sees changes the Mac makes to
  mounted directories too).
- **Lookups.** Resolving a path costs a readlink per component; in a root only dkl changes (a
  container's, a build stage's) directories proven to be no symlink are remembered until anything is
  removed or renamed (in any engine on that root), and whether a file carries dkl's attributes is
  remembered against its ctime. A guest that swaps an ancestor directory away and back in the instant
  a file's attributes are listed can have that file show the Mac's owner and mode until its ctime
  changes; nothing outside the root is reachable that way.
- **The server** (`Sources/DklCore/API`, Swift, behind a thin `Sources/dkl`): `dkl serve` answers
  the Docker Engine API and keeps no container going itself. Each container has a monitor, dkl in a
  session of its own (`Monitor.swift`): it starts the engine (`dkl run [options] ROOTFS PATH`, the
  engine's own entry, which a build's RUN uses too), writes its output to the container's log and
  its state to a file, applies the restart policy, runs the healthcheck, and on a socket of its own
  takes attach, signals (passed to the guest's first process through the engine's control fd), stop,
  pause and resize. A server reads the files and asks the monitors, so it can end, and be started
  again, while containers run. The store, pulls and builds are there too.

## What it cannot do

By design, or not without much more work:

- x86_64 binaries; a process whose memory is spread over more than 512 GB of its address space.
- More than about a hundred containers at once: macOS allows 128 VMs, shared with every other
  hypervisor user on the Mac.
- Isolation you can rely on; namespaces, cgroups, mount, iptables, raw sockets, ptrace.
- Real users: everything is your uid underneath; permissions between guest users are not enforced.

Not yet:

- io_uring, `/sys` beyond the CPU count; pseudo-terminals made inside a container (`/dev/ptmx`:
  `script`, tmux, an sshd).
- A file mapped `MAP_SHARED` agrees with `read` and `write` inside the container: a read of a range
  the mappings hold writes those bytes to the file first (one copy, as Linux keeps), so a Mac program
  changing the same bind-mounted file at the same time can lose to them. Otherwise it reaches the
  file on `msync` and `munmap`: the Mac, other containers and a `MAP_PRIVATE` mapping of the same
  file see the mapping's writes only after one. A shared mapping not on a 16 KB boundary (in the file
  and in memory) is its process's alone and agrees with nothing until then. Two threads reading or
  writing through one shared file offset at the same moment can have a write reach the mapping at
  the other's offset.
- In the API: BuildKit itself (`docker buildx`, compose's bake); network and block I/O numbers in
  stats; networks keep names apart, not addresses (a container that knows another's address
  reaches it); events only while a server runs.
