# dockless

Run Linux arm64 containers on Apple Silicon macOS without a Linux VM. The command is `dkl`; the
library is `libdockless`.

Each container gets one Hypervisor.framework VM with no kernel in it: its programs run natively at
EL0, and the dkl process is their kernel. Every exception (a system call, a page fault) leaves the VM
for dkl, which keeps the page tables, schedules the threads and answers Linux system calls with
Darwin ones. Files are the Mac's own files and sockets the Mac's own sockets, so a container starts
in milliseconds and takes the memory and disk its processes actually use.

Early prototype. Its scope is the widely used Docker Hub images that have arm64 builds, for
development. What needs a real Linux kernel — amd64-only images, privileged containers, kernel
features such as iptables or FUSE, isolation you can rely on — is left to VM-based runtimes.

## Security

Do not run untrusted images. Guest code runs in its own VM, so it reaches nothing of the Mac but
through dkl; but dkl acts for it with your user's rights:

- The guest's memory is a VM's: guest code cannot touch dkl's memory or the Mac's, and every system
  call is a Linux one dkl answers. The large part of dkl that does so — paths, files, sockets — is
  the attack surface, not a kernel.
- Paths are resolved inside the container root in user space, and the host call that then uses one
  refuses a symlink anywhere in it, so a guest thread that swaps a directory for a link in between
  gets an error, not the Mac's file. Fd numbers, address ranges and buffer spans a call carries are
  checked before dkl uses them, and fds a call makes or passes are never read back from guest
  memory (`Tests/IntegrationTests/Guest/boundary.c`). `/dev` shows a fixed set of host devices;
  processes, signals and SysV IPC are the container's own; without a virtual network, wildcard binds
  stay on loopback. Outgoing connections (including to the Mac at 10.89.255.254) are not confined.

## Usage

```sh
make release
bin/dkl run ./some-rootfs /bin/sh -c 'uname -a; ls /'
bin/dkl run -t ./some-rootfs /bin/sh                   # an interactive shell
```

`dkl run [-t] [-e K=V]... [-v HOST:GUEST[:ro]]... [--net DIR --ip IP [--hosts FILE]] [-p GUEST:HOST]...
ROOT PATH [ARGS...]` runs a program of a Linux root filesystem as its container's first process.

- `-v HOST:GUEST` shows a Mac directory or a single file at GUEST (`:ro` makes writes fail with
  EROFS); it is the Mac's own file, not a copy.
- `--net DIR --ip 10.89.x.y` puts the container on a virtual network: its listening sockets really
  bind `127.0.0.1` on a free port, and `DIR` records which virtual address and port that is, so two
  containers can both listen on 5432 and be reached by address. `DIR/hosts` (or `DIR/FILE` with
  `--hosts`) is the container's `/etc/hosts`. A container's `localhost` is its own; `10.89.255.254`
  is the Mac.
- `-p 5432:15432` publishes a port on the Mac's `127.0.0.1:15432`.
- `-t` gives the container the terminal dkl runs in: Linux programs see `/dev/pts/0` with their own
  settings (raw mode, echo, the window size) and job control (`^Z`, `fg`, `bg`, a background read
  stopping its job).
- Root is the Mac user, the way a rootless container maps it. `chown` and files a non-root guest
  creates record their owner in an extended attribute, which `stat` reports; `setuid` and friends
  are tracked, and setuid programs (`su`, `sudo`) take effect. Modes the Mac user could not work with
  (a 0444 file, a 0555 directory) are kept usable on the Mac and recorded the same way.
- Like Docker, dkl provides `/etc/resolv.conf` (the Mac's IPv4 name servers, else public ones).

## Build and test

```sh
make               # bin/dkl (debug), signed with the hypervisor entitlement; make release for speed
make test          # unit tests (the engine without a VM)
make integration   # dkl on Linux programs; needs zig
```

[BUILDING.md](BUILDING.md) has the rest: configurations, coverage, installing, formatting,
debugging.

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
- Images and a Docker-compatible way to run them.
