# EL0 execution

Dockless is the kernel. A backend executes one arm64 user thread until the host has work to do.
[vcpu.h](../Sources/CDockless/vm/vcpu.h) declares direct C functions. The build links one
implementation, [vcpu_hvf.c](../Sources/CDockless/vm/vcpu_hvf.c). The fields of the task's
embedded `vcpu_t` belong to the backend.

## Lifetime and state

The startup thread allocates RAM and its chunk counts, then calls `vcpu_vm_init` once before
starting tasks. Later, `lay_ipa` calls `vcpu_vm_map_layer` under the layer lock to expose a
file mapping for reads and execution. Failure leaves the file on the ordinary read path.

Each task has a host thread. It acquires a slot, calls `vcpu_create` with its address space
and memory order, restores registers, then publishes `has_vcpu`. Only that thread runs the
vCPU, accesses its registers, changes its settings or calls `vcpu_destroy`. Parking saves the
registers and releases the vCPU and slot. Unparking creates a fresh vCPU. Some waits keep
the slot while enough are free. A task can therefore finish a syscall on a different vCPU.

* `vcpu_get_regs` and `vcpu_set_regs` transfer X0–X30, SP_EL0, PC, PSTATE including NZCV,
  TPIDR_EL0, TPIDRRO_EL0, FPCR, FPSR and Q0–Q31. Fork copies this state. Exec installs a
  fresh image and calls `vcpu_switch_mm` to select its address space.
* At an SVC, `vcpu_get_call` reads X0–X8, X29, X30, SP and PC. The frame pointer and link
  register let the host dump a blocked thread. `vcpu_set_x` writes individual results.
  Tests without a VM supply the call context directly and read the result there.
* `vcpu_sp`, `vcpu_set_sp`, `vcpu_pc`, `vcpu_set_pc`, `vcpu_set_pstate` and `vcpu_set_fp`
  support syscall restart and signal frames. Sigreturn accepts only NZCV from the saved
  PSTATE and restores FP and SIMD state when the frame has an FPSIMD record. The next
  `vcpu_run` resumes with the edits.
* `vcpu_read_id` supplies the value for an emulated ID register read, or zero if unavailable.
  The kernel decodes the MRS, writes the destination unless it is XZR and advances PC by four.
* `vcpu_set_tso` selects Arm ordering or x86-64 ordering for FEX. PR_SET_MEM_MODEL records
  the choice only on success and returns EINVAL on failure. Clone inherits the choice,
  recreation must honor it and exec selects the mode for the new image.
  [x86-64 tasks](x86.md) require TSO throughout execution.

## Exits and synchronization

The task loop calls `vcpu_run` once per exit. It sets `in_guest` before entry, clears it on
return and increments `guest_runs` on every return, including retries. All three operations
are sequentially consistent.

| Exit | Action |
| --- | --- |
| `VCPU_EXCEPTION` | Dispatch the arm64 syndrome (ESR), fault address (FAR when valid) and EL0 PC. PC points past SVC and at the faulting instruction for a retryable fault. |
| `VCPU_KICK` | Check for stop, death and pending signals at a resumable instruction boundary. |
| `VCPU_RETRY` | A cancellation caught an exception in progress. Run again before changing registers or delivering signals. |

`vcpu_kick` is the cross-thread operation. Signal senders and membarrier hold `proc_lock`
to keep the task alive. A kick requests a prompt exit and may race with parking or a
natural exit. It carries no signal data and does not wait. Signal code also interrupts
blocked host calls and retries while necessary. Membarrier waits until each target has
left guest execution, changed its run count or disappeared. A backend must provide the
memory barrier and instruction synchronization that this exit represents.

The task loop consumes its own `tlb_flush` and the address space's `tlb_dirty` after signal
delivery. `vcpu_flush` must invalidate stale translations across vCPUs before the caller
executes another EL0 instruction. A task keeps its own request through parking so another
thread cannot consume it early. An exiting task passes outstanding work to the shared flag.
Parking before a requested flush has run loses it with the vCPU, so the task requests it again.

Another vCPU can hold a stale translation until the flush runs. A chunk whose last reference
goes therefore waits in a quarantine, tagged with the latest flush generation from
`tlb_flush_issue`. `vcpu_flush` takes a new generation, and the backend calls `tlb_flush_done`
once that flush has completed on every vCPU. Chunks released before it then return to the
allocator. This is Linux's order: flush, then free. A release that asks for no flush (the entries
already invalid, a pin let go) or a flush lost with its vCPU still gets one: while chunks wait and
no flush issued since covers them, the next vCPU to run flushes first. With all of guest memory in
use and some of it waiting, the allocator first requires every vCPU to flush before it runs again
until a flush issued after the last of those chunks began waiting completes (an older pending
flush, which may be past its `tlbi`, begins again), then
checks whether any is in guest code. With none, the waiting chunks go at once. Otherwise it kicks
every vCPU out, so each flushes going back in and reports it at its next exit, and the allocator
takes the first chunk let go before it drops its lock. A vCPU going back in only to hand the host
an exception it has already taken does not flush: that would return past the exception.

## Hypervisor.framework

HVF maps RAM read/write/execute. TTBR0 selects the mm's root and ASID. ASIDs are 16 bits; a
dead mm's ASID is queued, in a ring, with the flush generation of its release and handed out
again once the 65535 fresh ones are used. If no flush has completed since, the new mm's first task flushes the
TLBs before it runs, so the old entries cannot serve it. TTBR1 maps a single
EL1 vector page at KERNEL_VA, also used for VBAR. Creation configures 4 KB page walks,
memory attributes, EL0 FP/SIMD and counter access, a zero virtual timer offset and, for
TSO, ACTLR_EL1.EnTSO.

Each of 16 entries executes `hvc #index` then `eret`. Vector 8 reports a synchronous EL0
exception. The backend reads ESR_EL1, FAR_EL1 and ELR_EL1. A cancellation at the first
instruction of a vector returns `VCPU_RETRY` so a signal handler cannot replace the
registers of a pending syscall. Unexpected vectors and other exits, including a virtual
timer exit, are fatal. Guest signal timers use host scheduling.

ELR_EL1 and SPSR_EL1 hold the return PC and PSTATE after an exception. A fresh vCPU or
one canceled at EL0 has live PC and PSTATE instead. When needed, the backend copies them
into the return registers and selects ERET_STUB. A pending flush selects FLUSH_STUB,
which runs `tlbi vmalle1is`, `dsb ish`, `isb` and `eret`. The flush has completed once the
vCPU has passed the `dsb`.

## A translating backend

An arm64-to-arm64 translator can keep the register image in host memory and select the
mm's page tables on creation and exec. It must handle 4 KB guest permissions within
16 KB host pages, copy-on-write faults and noncontiguous frames as described in
[guest memory](memory.md). It must reconstruct precise guest PCs and registers at exits,
synthesize the same syndromes and fault addresses, and expose consistent counters and ID
registers. A kick must reach even a tight guest loop. Flushes must cover cached address
translations and any translated code that depends on invalidated mappings. TSO requires
equivalent ordering or rejection of the request. None of these operations requires a
guest EL1.
