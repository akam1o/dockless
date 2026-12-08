# Building dockless

dkl builds on Apple Silicon Macs with macOS 26 or later and Xcode's Swift 6 toolchain. SwiftPM
builds it (`Package.swift`: the engine `CDockless` in C, the server, its monitors, pulls and builds
`DklCore` in Swift, a thin `dkl`); the Makefile signs the result and stages it in `bin/`. The
integration tests also need [zig](https://ziglang.org) (`brew install zig`), which builds their
Linux programs.

## Build

```sh
make                          # bin/dkl, a debug build
make release                  # bin/dkl, optimized: what to run containers and measure with
make BUILD_CONFIGURATION=release
```

`bin/dkl` is signed ad hoc with `signing/dkl.entitlements`, which grants the hypervisor; nothing
else can create VMs. Warnings fail the build (`WARNINGS_AS_ERRORS=false` to see them only); there
are no dependencies beyond the SDK.

## Test

```sh
make test           # unit tests, no VM: the server and builds (Tests/DklCoreTests), the engine (Tests/CDocklessTests)
make integration    # Tests/IntegrationTests: bin/dkl on Linux programs
make verify         # all of the above
make coverage       # the unit tests' coverage, per file
```

Unit tests run the API server, its monitors (in threads) and builds in process, on a store of their
own (a temporary directory) and a stand-in for the engine (`Tests/DklCoreTests/TestSupport.swift`):
a script that runs a container's command on the Mac in its root, so no VM is needed. Coverage is the
unit tests' alone.

The integration tests run `bin/dkl` (or `$DKL`) on an Alpine root filesystem fetched once into
`.test-data/` (network access the first time), and on the programs in
`Tests/IntegrationTests/Guest`, built with zig: processes and signals, a non-PIE binary, the virtual
network, bind mounts, shared unix sockets, the guest boundary, an interactive shell on a pseudo-terminal (job control,
`^C`, a resize), and system calls with tests of their own. The API's tests start `dkl serve` on a
store of their own (`.test-data/api-home`) and use Docker's own CLI and compose plugin, which
`scripts/fetch-docker-tools.sh` fetches into `.test-data/tools` (checksums pinned).

## Compatibility and benchmarks

```sh
make compat                    # the widely used images through docker and dkl serve, each pulled, checked and removed
make compat IMAGES="redis php" # the ones whose name matches
make bench                     # where time goes: scripts/bench
```

Both build release first. `make compat` writes `.test-data/compat.md`; `DKL_UNIMPL=1` in the
environment makes dkl name each system call it does not implement, once. `make bench` runs
`scripts/bench/bench.c` (computation, system calls, files, threads, fork) and `fsbench.c` (the file
calls Ruby's require makes) in a container, and `fsbench.c` natively on the same files.

## Install, format, clean

```sh
make install                   # bin/dkl (release) into /usr/local/bin; DEST_DIR=... elsewhere
dkl service install            # launchd starts dkl serve on demand (uninstall, status)
make fmt                       # swift format, .swift-format
make check                     # swift format lint, .swift-format-nolint
make clean                     # bin, .build and .test-data
```

## Debugging

- `DKL_DEBUG=1` traces every system call; `DKL_VMLOG=1` the VM's exits.
- `DKL_STATS=1` says where a container's time went: guest time, system calls by number, faults,
  parks, forks.
- `kill -INFO` on dkl lists the container's processes and threads and what each is waiting in.
- `DKL_API_LOG=1` (or a file's path) logs every API request; a launchd-started server writes to
  `~/.dockless/serve.log`. A container's monitor keeps its state in `~/.dockless/c/ID/state.json`.
- `DKL_NO_SANDBOX=1` runs without the Seatbelt profile; `DKL_SANDBOX_SELFTEST=1` shows what host
  code is refused (a connect to dkl serve's socket among it; `=PATH` names another unix socket); `DKL_SANDBOX_EXTRA` appends rules while working them out.
