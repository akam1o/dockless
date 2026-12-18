# The vDSO and the time data page

Every arm64, x86-64 and i386 process gets a vDSO, as on Linux. `AT_SYSINFO_EHDR` in the auxiliary vector
points at it. glibc and musl then read the clocks without a system call. Under Hypervisor.framework,
each system call is a vCPU exit.

## The object

[contrib/vdso/vdso.c](../contrib/vdso/vdso.c) is the source for all three architectures.
[build.sh](../contrib/vdso/build.sh) compiles it with zig and a linker script into small ELF shared
objects. It writes them into [vdso_image.h](../Sources/CDockless/vm/vdso_image.h), which is checked
in, so a build of dockless does not need zig. Run the script after changing the source, the linker
script, a version script or [vdso_data.h](../Sources/CDockless/vm/vdso_data.h).

| | arm64 | x86-64 | i386 |
| --- | --- | --- | --- |
| Version | `LINUX_2.6.39` | `LINUX_2.6` | `LINUX_2.6`; `LINUX_2.5` for the entry and the sigreturns |
| Time | `__kernel_clock_gettime`, `__kernel_gettimeofday`, `__kernel_clock_getres` | `__vdso_clock_gettime`, `__vdso_gettimeofday`, `__vdso_clock_getres`, `__vdso_time` | x86-64's (32-bit `time_t`), `__vdso_clock_gettime64`, `__vdso_clock_getres_time64` |
| Other | `__kernel_rt_sigreturn` | | `__kernel_vsyscall`, `__kernel_sigreturn`, `__kernel_rt_sigreturn` |
| Counter | `isb; mrs cntvct_el0` | `rdtscp`, shifted back by `tsc_shift` | as x86-64 |

Each object has one read-and-execute `PT_LOAD` from offset 0, `DT_HASH`, `DT_GNU_HASH` and version
definitions. It has no relocations, no writable data and no unwind tables. The i386 object also has
no 64-bit divisions or 128-bit products, which would call libgcc. vdso_data.h builds them from 32-bit
multiplies, and divides by 10^9 with the compilers' reciprocal.

`__vdso_getcpu` is missing from the x86 objects. Linux answers it from `RDTSCP` or `RDPID`. FEX built
for macOS gives 0 for both (`SupportsCPUIndexInTPIDRRO` is off, and its CPU topology is one core). The
engine's `getcpu` gives each thread `tid % ncpu`, which spreads per-CPU caches. A vDSO answering 0
would put every thread on one, so `getcpu` stays a system call.

The vDSO answers `CLOCK_REALTIME`, `CLOCK_REALTIME_COARSE`, `CLOCK_MONOTONIC`,
`CLOCK_MONOTONIC_RAW`, `CLOCK_MONOTONIC_COARSE` and `CLOCK_BOOTTIME` from the data page. These are
the clocks the engine's `clock_gettime` maps onto the Mac's `CLOCK_REALTIME` and `CLOCK_MONOTONIC`.
Every other clock id goes to the system call. `clock_getres` reports the system call's 1 µs for the
clocks it answers. A clock id is a 32-bit `clockid_t`: the vDSO and the system call ignore
the upper half of its register, which the ABI leaves unspecified.

## Placement

[vdso.c](../Sources/CDockless/vm/vdso.c) maps two areas when exec loads a program. It places them
below the program and its interpreter, in the highest free range:

- `[vvar]`: one 16 KiB chunk, read-only. It is a shared object with a single chunk that every address
  space in the engine maps. `mprotect` with `PROT_WRITE` fails with `EACCES`. `MADV_DONTNEED` fails with
  `EINVAL`, as on Linux's `VM_PFNMAP` page.
- `[vdso]`: the object, read and execute, directly above `[vvar]`. Its pages are private and are
  filled from the image on first touch, and again after `MADV_DONTNEED`. The code finds the data page 16 KiB below its own header.

`mm_t.vdso` holds the object's address. Fork keeps both areas. Exec maps them again. Moving the
vDSO with `mremap` moves `mm_t.vdso` with it, as Linux's `vdso_mremap` does, so a handler without
`SA_RESTORER` returns to the new address. Neither area grows (`EFAULT`), and `MREMAP_DONTUNMAP`
refuses both (`EINVAL`), as for Linux's `VM_DONTEXPAND` special mappings.

An arm64 handler without `SA_RESTORER` returns to `__kernel_rt_sigreturn`, which runs
`mov x8, #139; svc #0`. An i386 one returns to `__kernel_rt_sigreturn` (`movl $173, %eax; int $0x80`).
Without `SA_SIGINFO`, it returns to `__kernel_sigreturn` (`popl %eax; movl $119, %eax; int $0x80`),
which pops the signal number. The pages that used to hold these stubs above the stack are gone.
Unwinders recognize the instructions, as they did with those pages. The x86-64 signal return page
stays, unnamed in `/proc/PID/maps`. Linux's x86-64 has none: x86-64 handlers have `SA_RESTORER`.

i386 processes also get `AT_SYSINFO`, the address of `__kernel_vsyscall` (`int $0x80; ret`). glibc
makes every system call through it.

## The data page

```
seq         odd while the engine writes
tsc_shift   FEX's TSCScale: an x86 task's RDTSC is the counter shifted left by this
cycle_last  the guest counter at the anchor
clock[2]    realtime, monotonic: base_ns at the anchor, mult in ns per tick (32.32)
```

A reader computes `base_ns + ((counter - cycle_last) * mult >> 32)` with a 128-bit product (or its
32-bit pieces). It
loads `seq` with acquire ordering, reads the fields and the counter, and checks that `seq` did not
change. A counter reading before the anchor counts as the anchor.

The guest counter depends on the backend:

- Hypervisor.framework: the virtual counter, with a zero offset, is `mach_absolute_time`
  ([vcpu.md](vcpu.md#hypervisorframework)).
- Translator: the guest's `mrs cntvct_el0` is copied, so it reads the dockless process's own counter.
  That counter can have another base, and on some Macs another frequency, than `mach_absolute_time`.
  The engine reads it the same way. `CNTFRQ_EL0` gives the nominal rate.

A thread redraws the two lines once a second. Each new line starts where the old one is at the
anchor, so a reading never jumps. Its rate is the rate the Mac's clock had over the last interval,
corrected to make up the remaining error by the next redraw. On a Mac, `CLOCK_MONOTONIC` is
frequency-adjusted, like the realtime clock, so both clocks need this. An error over 50 ms is a step:
the Mac's clock was set, or the Mac slept. The line jumps to the clock. Only the realtime clock steps
backwards. In practice the lines stay within a few microseconds of the Mac's clocks. For up to a
second after the Mac wakes, the lines lag by the time it slept.

The engine's own `clock_gettime` for these clocks, and `gettimeofday`, read the same lines
(`vdso_now`). A vDSO reading and a system call reading therefore never go backwards relative to each
other. x86 programs' system calls use the same path. Internal deadlines, such as futex and timerfd
deadlines, still use the Mac's clocks. They differ from the lines by the tracking error.

## x86

FEX translates `RDTSC` to a read of the same virtual counter, shifted left by `TSCScale`. FEX takes
the scale from the engine process's `CNTFRQ_EL0`, doubled until it reaches 1 GHz. The engine computes
the same value into `tsc_shift`. The x86 vDSOs subtract `cycle_last << tsc_shift` and shifts the
result back. This survives the counter's top bits, which the shift drops. It uses `RDTSCP`, which FEX reads
after the preceding loads (`CNTVCTSS_EL0`, or `isb` first). FEX reads plain `RDTSC` without that ordering,
even after `LFENCE`. Another thread could then see a reading behind one already published. FEX runs the vDSO as
ordinary guest code. Its own vDSO thunks are not part of the engine build.

## Tests

`ContainerTests3.vdsoClocks` runs [Guest/vdso.c](../Tests/IntegrationTests/Guest/vdso.c) for arm64,
x86-64 and i386 (all musl), under Hypervisor.framework and the translator. The program checks:

- the header, the symbols by name and version, and the maps entries
- on i386, the 32-bit calls against the 64-bit ones, `AT_SYSINFO`, and a call through `__kernel_vsyscall`
- ordering between vDSO, libc and system call readings, across four threads
- `clock_getres`, and the fallback for a CPU-time clock
- the returns without `SA_RESTORER` (on i386, with and without `SA_SIGINFO`), the read-only data page,
  and a fork

The test then compares the program's realtime with the Mac's. It also checks with `DOCKLESS_STATS`
that libc's 200000 `clock_gettime` calls made no system call. The same program built against glibc
passed on Debian bookworm, for arm64, amd64 and 386.
