# JanOS Integrated Debugging Stack

**Status:** P0 implementation landed; host reporting and deadlock analysis are available

This document describes the integrated debugging stack implemented for JanOS and
the remaining extension points. It is intentionally more specific than a list of tools:
the pieces must share event IDs, process IDs, request IDs, timestamps, and
causal context so that one report can explain an IPC deadlock, a scheduler
decision, a lock wait, and the allocation that was later corrupted.

The repository now includes the binary trace, lock dependency graph, wait-for
graph, debug allocator, crash dump format, stack protection, VM hooks, and host
decoder described here. Optional compiler function tracing, UBSan trap builds,
schedule replay, and a dedicated trace transport remain future work.

## Design Principle

Use one causal timeline for the mechanisms that can participate in the same
bug:

```text
kernel and servers
    |
    +-- trace events
    +-- IPC hooks
    +-- scheduler and wait hooks
    +-- spinlock and lockdep hooks
    +-- allocator and VM hooks
    +-- exception and crash hooks
    +-- optional compiler function hooks
    |
    v
per-CPU fixed-size binary rings
    |
    +-- serial or QEMU debug channel dump
    |
    v
host decoder and symbolizer
    |
    +-- text report and deadlock analysis
    +-- Chrome Trace JSON / Perfetto output
```

Do not make formatted serial output the primitive debugging interface. A line
such as:

```c
mprint("ipc request from %u\n", sender);
```

is useful for a human during bring-up, but it cannot reliably be correlated
across CPUs, reconstructed after a crash, or joined to a later reply. The
primitive should instead be a fixed binary event such as:

```c
trace_ipc_receive(endpoint, request_id, sender, message_type, length);
```

The text report is a view generated from the binary data, not the data source.

## Priorities

| Area | Priority | Initial deliverable |
| --- | --- | --- |
| Binary event tracing | P0 | Per-CPU ring buffers and a versioned dump format |
| IPC causal tracing | P0 | Send, receive, reply, wait, timeout, cancellation, and capability events |
| Scheduler tracing | P0 | Run, block, wake, preempt, yield, switch, IRQ, and IPI events |
| Lock dependency checking | P0 | Lock ordering graph, cycle reports, and timing statistics |
| General wait-for graph | P0 | Combined lock, IPC, endpoint, and process wait dependencies |
| Debug allocator | P0 | Metadata, redzones, poisoning, invalid-free detection, and bounded quarantine |
| Crash and state dumps | P0 | Registers, VM state, process state, held locks, and recent trace events |
| Stack protection | P0 | Stack protector and selective guard pages |
| Function entry/exit tracing | P1 | Optional `-finstrument-functions` build with filtering |
| Typed arguments | P1 | Explicit tracepoints at ABI and subsystem boundaries |
| UBSan trap build | P1 | Freestanding undefined-behavior traps when the cross compiler supports them |
| Use-after-free detection | P1 | Allocator quarantine and poisoning, expanded after the basic allocator |
| Syscall/IPC decoder | P1 | Structured text equivalent of `strace` |
| Schedule fuzzing and replay | P1 | Seeded yield/delay injection and reproducible failure metadata |
| Host ASan/Valgrind harness | P2 | Linux compatibility layer for server-local tests |
| KASAN-like shadow memory | P2 | Later, after the lower-cost memory checks are stable |

The first five rows are the highest-value JanOS-specific work. In particular,
lock dependencies and IPC wait dependencies must be visible in the same report;
checking only whether one thread has been blocked for a long time will miss
many microkernel deadlocks.

## Current Repository Context

The design should fit the repository as it exists rather than assuming a Linux
kernel API.

### Kernel and build

- JanOS is a freestanding 32-bit x86 system. The target compiler is
  `i686-elf-gcc`; host tests use the native compiler.
- Kernel source files are listed explicitly in `kernel/meson.build`.
- Debug builds already add `-g3`, `-fno-omit-frame-pointer`, and `-fno-inline`
  in the root `meson.build`. These options are useful for symbolization and
  stack walking, but they do not create event tracing.
- `buildtype=debug` does not automatically imply that the preprocessor symbol
  `DEBUG` is defined. Existing `#ifdef DEBUG` allocator checks should not be
  treated as a complete feature switch. Add explicit Meson options and defines
  for new debugging facilities.
- `tools/run-qemu.sh` currently sends serial output to `stdio` and uses
  `-s -S` for the debug modes. `tools/debug-qemu.sh` connects GDB to port
  `1234`. The current implementation uses framed raw trace/crash records on
  the serial stream during explicit crash dumping; a separate trace channel is
  still a future transport improvement.

### Existing diagnostics to extend, not replace

- `kernel/src/core/boot_log.c` implements a 64 KiB byte ring. It is useful for
  boot text, but it has no event type, timestamp, CPU, process, or sequence
  metadata. Keep it for text and use a separate binary event ring.
- `kernel/src/core/display.c` and `kernel/src/drivers/console/serial.c` provide
  serial diagnostics. A trace writer must not call `kprintf`, `mprint`, or a
  display callback on its hot path.
- `kernel/src/core/interrupt.c` currently prints a short user-fault message and
  panics on kernel page faults. Extend this path to call a non-allocating crash
  recorder before the existing human-readable output.
- `kernel/src/syscall/syscall.c` already measures syscall cycles with `rdtsc`
  and records aggregate counters. Add enter/exit events while retaining the
  aggregate statistics.
- `kernel/src/syscall/resource.c` already exposes scheduler, IPC, memory, and
  process counters through a stable resource snapshot. Keep that ABI and use
  tracing for individual transitions rather than replacing the snapshot.

### Existing IPC model

The stable IPC ABI is in `sdk/include/janos/syscall.h`:

- The message has a 20-byte header and a 64-byte payload.
- The endpoint queue is bounded at eight messages.
- Endpoint handles contain a slot and generation.
- Request IDs are assigned by the endpoint and are only locally unique to that
  endpoint generation.
- Send, receive, reply, notify, grant, cancel, close, and synchronous call are
  registered in `kernel/src/ipc/ipc.c`.
- Pending waits are represented by `process_ipc_wait` in `process.h`, and
  `ipc_tick()` expires finite waits using the scheduler tick count.
- Endpoint cleanup wakes or cancels affected processes.

The local endpoint `request_id` must remain part of the trace, but it must not
be mistaken for a globally unique causal ID. The debugging layer needs a
separate trace/span identity described below.

### Existing scheduler and process model

- `kernel/src/process/scheduler.c` has one run queue array, a current process
  per CPU through `struct cpu_info`, affinity, timer ticks, scheduler IPIs, and
  context-switch accounting.
- Scheduler transitions are concentrated in `schedule()`,
  `scheduler_process_ready()`, `scheduler_block_current()`,
  `scheduler_wake()`, `scheduler_tick()`, and `scheduler_ipi()`.
- `kernel/src/process/process.c` owns process state, wait links, saved i386
  contexts, IPC continuations, CPU accounting, and process cleanup.
- JanOS currently has processes but not a separate kernel thread abstraction.
  Until that changes, use `tid == pid` in trace records and document that
  limitation.

### Existing synchronization and allocators

- `kernel/include/kernel/spinlock.h` contains the inline spinlock operations.
  The current lock has only a `locked` flag and has no owner, class, name, or
  timing metadata.
- Important locks include the process, scheduler, IPC, IRQ, console, buddy,
  and allocator locks. `allocator_lock_acquire()` has per-CPU recursion depth
  because the slab/GPA/VMM metadata domain calls back into itself.
- The allocation layers are `mem_gpa_alloc/free()`, the slab allocator, and the
  `allocator_t` interface returned by `get_gpa_allocator()` and
  `get_slab_allocator()`.
- The slab allocator already rejects cross-cache frees, unaligned frees, and
  double frees. Convert these diagnostics into structured events while keeping
  the existing checks.
- `kernel/src/mm/mem_allocs.c` has debug-only allocation-list inspection. It is
  valuable during early allocator bring-up, but it is too verbose and too
  dependent on formatted output to serve as the trace format.

## Non-Goals and Invariants

The next agent should preserve these constraints:

1. Do not change the stable syscall numbers, IPC message layout, endpoint
   handle encoding, or on-disk formats for the first tracing implementation.
2. Keep the normal event-recording path lock-free, allocation-free, and free of
   formatted output. A full ring may synchronously invoke the raw serial dump.
3. Do not make normal execution depend on a host decoder being present.
4. When a trace ring reaches capacity, emit a framed serial snapshot, clear the
   logical ring state, and continue recording. Events attempted while the
   snapshot is being written are counted as dropped; a configurable strict mode
   may panic in a test build.
5. Do not store raw user pointers as if they were durable ownership records.
   Addresses can be recorded as diagnostic values, but ownership must use a
   PID, allocation ID, endpoint handle, or other bounded identity.
6. Do not assume `rdtsc` is globally synchronized across CPUs. Per-CPU sequence
   order is authoritative; cross-CPU timestamp order is best effort unless a
   later clock calibration is added.
7. Do not instrument the trace implementation, dump path, stack-check failure
   path, or low-level context entry unless those paths explicitly suppress
   recursive instrumentation.
8. Keep serial text usable. Binary trace output must use a separate QEMU
   channel when possible, or a framed/escaped fallback.

## Trace Record Format

Start with a fixed 64-byte little-endian event. A fixed record keeps the hot
path simple on i386 and allows the host decoder to skip unknown future event
types by using the event size in the stream header.

The proposed logical layout is:

```c
enum trace_event_flags {
    TRACE_FLAG_NONE = 0,
    TRACE_FLAG_INTERNAL = 1u << 0,
    TRACE_FLAG_CONTENDED = 1u << 1,
    TRACE_FLAG_ERROR = 1u << 2,
    TRACE_FLAG_TRUNCATED = 1u << 3,
};

struct trace_event {
    uint64_t timestamp;       /* raw TSC or calibrated trace clock */
    uint32_t sequence;        /* monotonically increasing on this CPU */
    uint16_t event;           /* enum trace_event_type */
    uint8_t cpu;              /* 0xff when no CPU identity is available */
    uint8_t flags;

    uint32_t pid;             /* 0 for boot/idle/no-process events */
    uint32_t tid;             /* pid until JanOS has kernel threads */

    uint64_t trace_id;         /* root causal trace; zero when not applicable */
    uint32_t span_id;          /* operation/request identity within trace_id */
    uint32_t parent_span_id;   /* zero for a root operation */

    uint32_t arg[6];           /* event-specific integer fields */
};

_Static_assert(sizeof(struct trace_event) == 64,
               "trace events must remain 64 bytes");
```

The actual private type may use a JanOS-specific name, but the field order and
size should be fixed in version 1. The six arguments are deliberately typed by
the event registry rather than formatted strings. Pointers and instruction
addresses fit in an argument on i386. A 64-bit value should be represented by
two arguments or by a dedicated event version, not by an ABI-dependent cast.

Every record must contain enough information to answer these questions:

- On which CPU and in what per-CPU order did it happen?
- Which process was active?
- Which causal request or function span did it belong to?
- What operation-specific IDs and values were involved?

The host event registry should document the meaning of every `arg[]` position.
For example, `IPC_SEND` may use `arg[0] = endpoint`, `arg[1] = peer PID`,
`arg[2] = message type`, `arg[3] = length`, `arg[4] = timeout/deadline`, and
`arg[5] = result or reason`. The event's `span_id` is the global causal request
identity, while the local IPC `request_id` can be placed in `arg[0]` or
`arg[5]` according to the event definition. Prefer one consistent registry
definition for each event family.

### Event IDs

Reserve numeric ranges so the decoder can categorize events without strings in
the kernel:

| Range | Category |
| ---: | --- |
| 0x0000-0x00ff | boot, CPU, IRQ, exception, panic |
| 0x0100-0x01ff | syscall and context entry/exit |
| 0x0200-0x02ff | scheduler, process state, wait queues, IPIs |
| 0x0300-0x03ff | IPC, endpoints, capabilities, requests, replies |
| 0x0400-0x04ff | locks, lockdep, waitdep |
| 0x0500-0x05ff | allocation, slab, quarantine, redzones |
| 0x0600-0x06ff | VM mappings, CR3 changes, page faults |
| 0x0700-0x07ff | compiler function entry/exit |
| 0x0800-0x08ff | debug scheduling and replay metadata |

Unknown event IDs must be preserved by the decoder and rendered as
`UNKNOWN_0xNNNN`, not discarded.

### Causal IDs

Use three different identities:

```text
trace_id       one root operation and all descendants
span_id        one operation in that trace, globally unique for the boot
request_id     existing endpoint-local IPC request token
```

`parent_span_id` links a downstream operation to the operation that caused it.
The endpoint handle and local `request_id` remain in IPC event arguments so the
decoder can validate the relationship against the actual endpoint state.

Do not change `struct janos_ipc_header` just to add these fields. That header is
already a stable 20-byte user/kernel ABI. Instead, add causal metadata to the
kernel's pending-request record and to a private process debug context.

The first implementation should use a boot-local ID allocator. It must avoid
zero, record a boot identifier in the stream header, and define wrap behavior.
For the expected debugging lifetime, a 32-bit `span_id` plus a 64-bit boot
`trace_id` is sufficient. Allocate IDs at operation boundaries, not inside the
generic event writer, so the writer remains lock-free and non-allocating.

Until a server has multiple worker threads, the current process can hold one
active IPC parent context. A received request establishes that context; an
outgoing request made while handling it inherits the parent's `trace_id` and
uses a new `span_id`. A future threaded server needs an explicit per-thread
scope stack or a trace-context field in a versioned application protocol.
Do not silently reinterpret arbitrary payload bytes as trace context.

## Per-CPU Ring Buffers

Use one statically allocated ring per scheduler CPU. A single global ring would
require a lock in every event path and would itself become a source of SMP
contention and deadlock.

Each ring needs at least:

```c
struct trace_ring {
    struct trace_event events[TRACE_RING_CAPACITY];
    uint32_t next_sequence;
    uint32_t dropped;
    uint32_t generation;
    uint8_t enabled;
    uint8_t recursion_depth;
};
```

The exact capacity is a build option. A useful initial value is 4096 events per
CPU, which costs 256 KiB per CPU with 64-byte events. A smaller value is useful
for early boot or low-memory QEMU runs.

### Writer rules

`trace_emit()` must:

1. Check the category mask and return immediately when the event is disabled.
2. Identify the current CPU without allocating or acquiring a kernel lock.
3. Disable local interrupts briefly, or otherwise protect the per-CPU write
   reservation from an interrupt-level nested writer.
4. Reserve the next sequence number. When the ring reaches capacity, complete
   the record and trigger a framed serial dump before starting the next ring
   generation; do not silently overwrite the oldest record.
5. Fill every field, including zero values for unused arguments.
6. Publish the completed event last. A dump reader must be able to reject a
   partially written record.
7. Restore interrupt state and return.

The writer must not call `spin_lock`, `allocator_t`, `process_snapshot`,
`kprintf`, `memcpy` implementations that can trace, or a scheduler operation.
An event caused while interrupts are already disabled is still valid; the
writer must support nesting without changing the event order semantics.

For a first implementation, a local interrupt save around a CPU-local write is
acceptable. Later, a sequence publication protocol can reduce the critical
section. Do not use a lock around the ring.

### Reader and overflow rules

The host decoder should reconstruct each CPU ring by sequence number, accept
concatenated framed dumps from successive ring generations, discard torn
records, report gaps, and include the ring's `dropped` count in the final
report. A ring snapshot taken while another CPU is writing may contain one
in-flight record; the record's publish sequence must let the reader reject it.

On a normal dump, take a best-effort snapshot. On a crash, first mark the
kernel as panicking and, if possible, stop other CPUs before copying the rings.
The crash path must still work if another CPU cannot be stopped.

### Initialization

Initialize the static ring storage before the first event-producing subsystem
is active. A practical order is:

1. Zero and enable the BSP ring before or immediately after serial setup.
2. Initialize each AP ring as the AP becomes online in `smp.c`.
3. Enable scheduler, IPC, lock, and allocator event masks only after their
   metadata is initialized.
4. Emit a `TRACE_BOOT_PHASE` event for each major initialization boundary.

Early events may have `pid=0`, `tid=0`, or `cpu=0xff`; this is better than
silently losing the boot failure that happened before process creation.

### Filtering and recursion

Use a compile-time feature switch plus a runtime category mask. The default
debug trace mask should include IPC, scheduler, lock, wait, allocation errors,
exceptions, and crashes. Function entry/exit and successful allocation events
should be separately enabled because they generate much more data.

Maintain a per-CPU suppression depth. The dump path, panic path, stack-check
failure path, and trace hooks set it while operating on trace state. An event
that is intentionally suppressed may be counted in a diagnostic counter, but
must not recursively enter the ring.

## Event Taxonomy

The event list below is the minimum useful set. Every event should be emitted
at a state transition, not merely at an attempted print statement.

### Boot, CPU, IRQ, and exception events

| Event | Required information |
| --- | --- |
| `TRACE_BOOT_PHASE` | phase ID, success/failure, optional address |
| `TRACE_CPU_ONLINE` | logical CPU, APIC ID, stack address |
| `TRACE_IRQ_ENTER` | vector/IRQ, interrupt nesting, current PID |
| `TRACE_IRQ_EXIT` | vector/IRQ, nesting, whether reschedule is pending |
| `TRACE_IPI_SEND` | target CPU, IPI vector, reason |
| `TRACE_IPI_RECEIVE` | source/target CPU, vector, reason |
| `TRACE_EXCEPTION` | vector, error code, EIP, CS, CR2 or zero |
| `TRACE_PANIC` | panic class, source address, current PID |
| `TRACE_CRASH_DUMP_BEGIN/END` | dump kind, record count, dropped count |

### Syscall events

| Event | Required information |
| --- | --- |
| `TRACE_SYSCALL_ENTER` | syscall number, argument summary, user EIP |
| `TRACE_SYSCALL_EXIT` | syscall number, return value, elapsed cycles |
| `TRACE_SYSCALL_BLOCK` | syscall number, wait reason, deadline |
| `TRACE_USER_COPY_FAIL` | direction, address, length, fault result |

Do not copy arbitrary syscall buffers into the trace. Record numbers, lengths,
handles, IDs, and bounded hashes only when explicitly useful.

### Scheduler and process events

| Event | Required information |
| --- | --- |
| `TRACE_PROCESS_CREATE` | PID, parent PID, address-space ID |
| `TRACE_PROCESS_START` | PID, entry point, user stack, assigned CPU |
| `TRACE_PROCESS_STATE` | PID, old state, new state, reason |
| `TRACE_THREAD_RUN` | PID, CPU, run-queue reason |
| `TRACE_THREAD_BLOCK` | PID, wait-resource ID, block reason, deadline |
| `TRACE_THREAD_WAKE` | PID, wake reason, result, source CPU |
| `TRACE_THREAD_YIELD` | PID, CPU, yield reason |
| `TRACE_THREAD_PREEMPT` | PID, CPU, tick/quantum |
| `TRACE_CONTEXT_SWITCH` | old PID, new PID, CPU, switch reason |
| `TRACE_THREAD_EXIT` | PID, status, CPU |
| `TRACE_IDLE_ENTER/EXIT` | CPU and reason |

The existing state machine is `NEW`, `READY`, `RUNNING`, `BLOCKED`, `ZOMBIE`,
and `DEAD`. The report should flag impossible transitions and a process that
is simultaneously current, queued, and blocked.

### IPC events

| Event | Required information |
| --- | --- |
| `TRACE_IPC_ENDPOINT_CREATE` | handle, owner PID, generation |
| `TRACE_IPC_ENDPOINT_CLOSE` | handle, owner PID, pending/waiter counts |
| `TRACE_IPC_CAPABILITY_GRANT/REVOKE` | handle, target PID, rights |
| `TRACE_IPC_SEND_ATTEMPT` | handle, sender, type, length, timeout |
| `TRACE_IPC_QUEUED` | handle, local request ID, sender, receiver/owner |
| `TRACE_IPC_RECEIVE` | handle, request ID, sender, receiver, type |
| `TRACE_IPC_REPLY_ATTEMPT` | handle, request ID, replier, result |
| `TRACE_IPC_REPLY_DELIVERED` | handle, request ID, sender PID, result |
| `TRACE_IPC_CANCEL` | handle, request ID, actor PID, result |
| `TRACE_IPC_TIMEOUT` | handle, request ID, waiter PID, wait kind |
| `TRACE_IPC_BLOCK` | handle, request ID, waiter PID, queue/reply reason |
| `TRACE_IPC_WAKE` | handle, request ID, waiter PID, wake reason |
| `TRACE_IPC_REJECT` | handle, actor PID, error, reject reason |
| `TRACE_IPC_QUEUE_FULL` | handle, actor PID, queue depth, limit |

For a request, the event sequence should distinguish an attempt from a queued
request and from a delivered reply. A call that fails validation must not look
like a request that reached the server.

### Lock and wait events

| Event | Required information |
| --- | --- |
| `TRACE_LOCK_ATTEMPT` | lock class/ID, owner PID, call site |
| `TRACE_LOCK_CONTENDED` | lock class/ID, waiter PID, owner PID |
| `TRACE_LOCK_ACQUIRED` | lock class/ID, waiter PID, wait duration |
| `TRACE_LOCK_RELEASE` | lock class/ID, owner PID, hold duration |
| `TRACE_LOCK_ORDER` | held class, acquired class, call site |
| `TRACE_LOCKDEP_CYCLE` | cycle ID, participating classes, call site |
| `TRACE_WAIT_BEGIN` | waiter, resource kind/ID, reason, deadline |
| `TRACE_WAIT_END` | waiter, resource kind/ID, result, wake reason |
| `TRACE_WAITDEP_CYCLE` | cycle ID, node count, definite/possible flag |

### Memory and VM events

| Event | Required information |
| --- | --- |
| `TRACE_ALLOC` | allocation ID, size, owner PID, allocator, call site |
| `TRACE_FREE` | allocation ID/address, size, owner PID, call site |
| `TRACE_ALLOC_REJECT` | address, requested size, reject reason |
| `TRACE_REDZONE_FAILURE` | allocation ID/address, side, offset, call site |
| `TRACE_DOUBLE_FREE` | allocation ID/address, original and repeated free sites |
| `TRACE_QUARANTINE` | allocation ID, size, queue depth, eviction flag |
| `TRACE_MAP/UNMAP` | address, length, flags, owner/address-space ID |
| `TRACE_CR3_SWITCH` | old and new page-directory addresses, PID |
| `TRACE_PAGE_FAULT` | address, access bits, EIP, error code, PID |
| `TRACE_GUARD_FAULT` | guard kind, address, owner PID, stack/allocation ID |

## IPC Causal Tracing

### Preserve the ABI and extend kernel metadata

The current `struct ipc_pending` in `kernel/src/ipc/ipc.c` contains the local
request ID, sender PID, and process pointer. Extend its private metadata with
fields equivalent to:

```c
struct ipc_debug_request {
    uint64_t trace_id;
    uint32_t span_id;
    uint32_t parent_span_id;
    process_pid_t sender;
    process_pid_t receiver;
    uint32_t endpoint;
    uint32_t request_id;
    uint32_t message_type;
    uint32_t deadline;
};
```

The real pending structure may embed these fields instead of adding a separate
object. Keep it statically bounded with the existing `IPC_PENDING_LIMIT`; do
not make tracing introduce an unbounded allocation path.

When a request is queued:

1. Validate the user message exactly as before.
2. Assign the endpoint-local request ID exactly as before.
3. Allocate or inherit the debug `trace_id`, `span_id`, and `parent_span_id`.
4. Store the metadata before publishing the queued request.
5. Emit `TRACE_IPC_QUEUED` with the endpoint handle, local request ID, sender,
   peer/owner, type, and length.

When a server dequeues a request, emit `TRACE_IPC_RECEIVE` after the queue state
has been updated. When a reply is committed, emit `TRACE_IPC_REPLY_DELIVERED`
only after the blocked client's kernel-owned continuation contains the result
and reply. This ordering lets the decoder distinguish a reply that was merely
attempted from one that the client can actually observe.

### Parent propagation

The desired chain is:

```text
shell span 100
    |
    +-- filesystem span 221, parent 100
            |
            +-- block span 777, parent 221
```

For the current single-threaded server model, receiving a request sets the
server process's active debug IPC context. A later outgoing request inherits
that context. The context must be replaced when the server receives another
request, and an explicit scope helper should be available for code that starts
an asynchronous operation after the receive loop.

A future threaded server must maintain this context per thread rather than per
process. If automatic propagation becomes ambiguous, introduce a versioned
trace envelope in the application protocol or an explicit debug API. Never
change the 20-byte stable IPC header by appending hidden fields.

### Exact hook points in the current IPC path

The next agent should instrument these paths in `kernel/src/ipc/ipc.c`:

- `ipc_endpoint_create_for()`: endpoint creation and generation assignment.
- `ipc_grant_process()` and the grant syscall: capability grant, replacement,
  invalid rights, and capacity failure.
- `ipc_send()`: validation failure, capability failure, queue-full blocking,
  request publication, synchronous reply blocking, and nonblocking return.
- `ipc_receive()`: endpoint validation, receive blocking, wake-pending behavior,
  dequeue, sender promotion from the full queue, and user-copy failure.
- `ipc_reply()`: invalid request, stale request, reply commit, and client wake.
- `ipc_cancel()`: actor authorization, pending removal, and sender wake.
- `close_endpoint()` and `ipc_process_cleanup()`: every waiter and pending
  request cancelled by endpoint or process destruction.
- `ipc_tick()`: receive, sender, and reply timeouts, including the request/span
  identity before metadata is retired.

The report must expose all three different waits in this implementation:

```text
receiver waits for a message in endpoint->receivers
sender waits for queue capacity in endpoint->senders
caller waits for a reply in endpoint->replies
```

Do not collapse them into one generic `IPC_WAIT` event.

### IPC example

For a shell request that causes two downstream calls, the event stream should
be understandable even without symbols:

```text
IPC_SEND_ATTEMPT pid=3 endpoint=1 type=OPEN length=24
IPC_QUEUED       pid=3 endpoint=1 request=100 span=100
THREAD_BLOCK     pid=3 reason=IPC_REPLY request=100
IPC_RECEIVE      pid=7 endpoint=1 request=100 sender=3
IPC_SEND_ATTEMPT pid=7 endpoint=4 type=LOOKUP parent_span=100
IPC_QUEUED       pid=7 endpoint=4 request=221 span=221 parent_span=100
THREAD_BLOCK     pid=7 reason=IPC_REPLY request=221
IPC_RECEIVE      pid=9 endpoint=4 request=221 sender=7
IPC_REPLY        pid=9 endpoint=4 request=221
THREAD_WAKE      pid=7 reason=IPC_REPLY span=221
IPC_REPLY        pid=7 endpoint=1 request=100
THREAD_WAKE      pid=3 reason=IPC_REPLY span=100
```

The text above is an example host report, not a format that the kernel should
write directly.

## Scheduler Tracing

Instrument transitions at the point where the state and queue relationship is
already correct. Recommended locations are:

| Current code | Events to add |
| --- | --- |
| `scheduler_process_ready()` | ready publication, target CPU, IPI request |
| `scheduler_block_current()` | block reason, wait-resource ID, saved continuation |
| `scheduler_wake()` / `process_wake()` | detach, READY transition, target CPU |
| `schedule()` | old state, next process, switch reason, CR3 change |
| `scheduler_tick()` | tick, busy PID, timeout processing, quantum decision |
| `scheduler_yield()` | voluntary yield |
| `scheduler_ipi()` | received IPI and reschedule decision |
| idle entry/exit | CPU idle duration and wake source |

Use explicit reason codes such as:

```text
BLOCK_IPC_RECEIVE
BLOCK_IPC_QUEUE_FULL
BLOCK_IPC_REPLY
BLOCK_MUTEX
BLOCK_SLEEP
BLOCK_PAGE_FAULT
BLOCK_PROCESS_WAIT
WAKE_REPLY
WAKE_MESSAGE
WAKE_TIMEOUT
WAKE_ENDPOINT_CLOSE
WAKE_PROCESS_EXIT
WAKE_SCHEDULER_IPI
SWITCH_QUANTUM
SWITCH_YIELD
SWITCH_BLOCK
SWITCH_WAKE
SWITCH_IDLE
```

The current scheduler can run with one, two, or four QEMU CPUs. Every
cross-CPU wake should record both the source CPU and target CPU. The host
report should be able to answer why a PID is not running by showing its last
state transition, wait-resource, deadline, and assigned CPU.

A context switch event should be emitted after the scheduler has selected and
published the next process, but before an operation that can make the event
invisible to a crash dump. If the address space changes, pair it with a
`TRACE_CR3_SWITCH` event containing the old and new page-directory addresses.

## JanOS Lockdep

### Lock identity

Linux lockdep detects ordering dependencies rather than waiting for a real
deadlock. JanOS should adopt that core idea, but the implementation must fit
the existing very small `spinlock_t`.

The first version needs a bounded lock class registry. A lock class is more
stable than a raw lock address:

- Static locks should register a named or symbolizable class during subsystem
  initialization.
- Dynamically created locks need an explicit class key supplied by the creator.
- If no class is available, use the lock address as a diagnostic instance ID
  and mark the dependency as lower confidence.
- Debug-only lock metadata must not make the production spinlock ABI depend on
  heap allocation.

The implementation can extend `spinlock_t` under a debug define, or maintain a
side table keyed by `spinlock_t *`. A side table is less invasive but must have
bounded capacity and a clear overflow event.

At minimum, register these existing locks first:

```text
process_lock
scheduler_lock
scheduler_stats_lock
ipc_lock
ipc_stats_lock
irq_lock
console/display locks
buddy_lock
allocator_lock
```

The per-CPU recursive depth already used by `allocator_lock_acquire()` must be
understood by lockdep. Re-entering the same allocator lock from the same CPU
is intentional recursion for the current allocator design; it should update
depth but not create a false `A -> A` cycle. A different lock acquired while
the allocator lock is held must still create a dependency.

### Acquisition hooks

The hooks around `spin_lock()` must record:

1. `LOCK_ATTEMPT` before the first atomic test.
2. `LOCK_CONTENDED` once if the first test observes the lock held. Do not emit
   one event per spin iteration.
3. `LOCK_ACQUIRED` after ownership is logically established, including wait
   duration and current PID/CPU.
4. `LOCK_RELEASE` before or immediately after ownership is removed, including
   hold duration.

`spin_lock_irqsave()` must not double-count the same acquisition if it delegates
to `spin_lock()`. Lock and trace internals need an exclusion flag so that
instrumenting the hook cannot instrument its own metadata lock.

For each process or interrupt context maintain a bounded held-lock stack:

```c
struct debug_lock_state {
    uint16_t held[MAX_HELD_LOCKS];
    uint16_t count;
    uint16_t wait_lock;
    uint32_t wait_start;
};
```

Use a per-process state for normal process locks and a per-CPU/interrupt state
when no process is active. Holding a spinlock across a scheduler block is an
invalid condition and should be reported immediately.

### Dependency graph

When acquiring lock `B` while holding `A`, insert the directed edge:

```text
A -> B
```

Store the first observed call site and, if practical, a short stack of return
addresses for the edge. Before accepting a new edge, run bounded cycle
detection. A static adjacency bitset is appropriate for a small first version;
there is no reason to allocate graph nodes from the heap while a lock is held.

For example:

```text
process_lock -> address_space_lock
address_space_lock -> process_lock

LOCKDEP WARNING
possible circular dependency
```

The warning should emit a `TRACE_LOCKDEP_CYCLE` event and a concise serial
report containing the class names/addresses, edge call sites, CPU, PID, and
held-lock stack. Whether it panics should be a build/runtime policy. Default
debug behavior should report and continue if the kernel can safely continue;
lockdep test builds may use panic-on-warning.

### Lock timing statistics

Maintain bounded per-class counters:

```text
acquisitions
contentions
total wait time
maximum wait time
total hold time
maximum hold time
current owner PID/CPU
```

The text report should turn these into a useful warning, for example:

```text
process_lock
  acquisitions: 14209
  contentions: 914
  average wait: 1.2 us
  maximum wait: 82.4 ms
  average hold: 0.8 us
  maximum hold: 91.1 ms
  longest holder: pid=7 cpu=0 eip=0xc01082a1
```

## Combined Wait-For Graph

Lockdep alone is not sufficient for a microkernel. A server can synchronously
wait for another server without holding a mutex, and that dependency can
eventually lead back to a lock.

### Graph model

Use typed, bounded nodes and edges. Never keep an unvalidated raw process or
endpoint pointer in a graph node after the object can be destroyed.

```text
PROCESS/THREAD --waits for--> LOCK
LOCK           --owned by---> PROCESS/THREAD

PROCESS/THREAD --waits for--> IPC_REQUEST
IPC_REQUEST    --serviced by-> PROCESS/THREAD or ENDPOINT

PROCESS/THREAD --waits for--> ENDPOINT_QUEUE
ENDPOINT_QUEUE --received by-> PROCESS/THREAD

PROCESS/THREAD --waits for--> CHILD_PROCESS
```

For the current endpoint implementation:

- A receiver blocked on `endpoint->receivers` waits for an endpoint message.
- A sender blocked on `endpoint->senders` waits for queue capacity and eventual
  server dequeue.
- A caller blocked on `endpoint->replies` waits for the specific pending
  request to be replied to, cancelled, closed, or timed out.
- The pending request points to the endpoint owner or authorized receiver
  responsible for servicing it.

Each resource needs a stable diagnostic ID, for example:

```text
LOCK:<class-id>
ENDPOINT:<handle>
REQUEST:<handle,request-id,generation>
PROCESS:<pid>
QUEUE:<handle,wait-kind>
```

The handle generation is important: endpoint slot reuse must not connect a new
wait to an old endpoint in a later report.

### Update rules

Add and remove graph edges atomically with the state transition that they
describe:

- Before a process becomes `BLOCKED`, add its wait edge.
- After a process is detached and made `READY`, remove the wait edge and record
  the wake reason.
- On lock acquisition, remove the lock wait edge and add the ownership edge.
- On lock release, remove the ownership edge.
- On IPC reply, timeout, cancel, endpoint close, or process exit, remove all
  request edges before freeing or retiring request metadata.
- On process cleanup, remove every node owned by that PID and emit a diagnostic
  if any external edge still points at it.

Run cycle detection after adding a wait edge. Distinguish:

```text
DEFINITE CYCLE   every resource has one known owner/service path
POSSIBLE CYCLE   a capability or endpoint has multiple possible servers
```

The report should print both the cycle and the event that created each edge:

```text
WAITDEP DEADLOCK

pid=7 waits for IPC request endpoint=9 request=882
request=882 is serviced by pid=9
pid=9 waits for lock=process_lock
lock=process_lock is owned by pid=7

cycle: pid=7 -> request=882 -> pid=9 -> process_lock -> pid=7
```

This is the centerpiece of JanOS debugging. It catches synchronous server
cycles even when no ordinary mutex ordering inversion exists.

## Debug Allocator and Memory Checks

### Staged implementation

Do not start by porting Valgrind or implementing a full shadow-memory checker.
Use the existing allocator seams in stages:

1. Emit allocation/free events from the GPA and slab paths without changing
   allocation layout.
2. Add metadata and redzones to a selected debug allocator used by process,
   IPC, and server-facing allocations.
3. Add poisoning and bounded quarantine.
4. Add guard pages for selected stacks, IPC buffers, and large allocations.
5. Consider a KASAN-like shadow map only after these checks have stable tests.

The raw allocator must remain available for the debug allocator's own metadata.
Putting a wrapper directly around `mem_gpa_alloc()` without a non-instrumented
backend can recurse while the allocator is creating its own tags, slabs, or
VMM metadata.

### Allocation record

Every tracked allocation should have a bounded metadata record equivalent to:

```c
struct debug_allocation {
    uint32_t magic;
    uint32_t allocation_id;
    uintptr_t user_address;
    size_t requested_size;
    size_t reserved_size;
    process_pid_t owner_pid;
    uint8_t owner_cpu;
    uint8_t state;
    uintptr_t allocate_pc;
    uintptr_t free_pc;
    uint32_t allocate_sequence;
    uint32_t free_sequence;
};
```

The allocation ID is more useful than a pointer because the address may be
reused. Record the PID, CPU, call site, and sequence at allocation and free.
Boot/kernel allocations can use owner PID zero and a boot context value.

### Redzones and poisoning

A selected allocation should look conceptually like:

```text
header | left redzone | aligned user payload | right redzone
```

Use fixed canary patterns and verify both redzones on free, quarantine eviction,
and explicit debug checks. Suggested patterns are:

```text
new payload:       0xaa
freed payload:     0xdd
left redzone:      0xfa
right redzone:     0xfb
```

The byte values are conventions, not an ABI. A redzone failure should report
the allocation ID, address, requested size, offset from the payload, owner,
allocation call site, free call site if present, and recent trace events.

Keep the existing slab checks for cross-cache free, unaligned free, and double
free. Convert each failure to a structured event before the optional panic or
serial message.

### Quarantine

After `free()`:

1. Verify the header and both redzones.
2. Mark the allocation as freed and fill the payload with `0xdd`.
3. Keep it in a bounded FIFO quarantine rather than immediately returning it
   to a reusable free list.
4. On quarantine eviction, verify the poison and return it to the raw backend.

This increases the chance of catching a use-after-free before the address is
reused. The quarantine size must be bounded by bytes and count; an allocation
failure must not make the kernel recursively allocate metadata. A strict mode
can reject allocations when the debug metadata pool is exhausted, while the
default mode should emit `TRACE_ALLOC_REJECT` and remain diagnosable.

### Guard pages

Guard pages should be selective on a 32-bit address space. Prioritize:

- kernel and user process stacks;
- shared or large IPC buffers;
- large debug allocations;
- important kernel structures whose overflow is otherwise difficult to detect.

For a downward-growing stack, reserve an unmapped page immediately below the
mapped stack and keep the current top address stable where possible:

```text
higher addresses
    unmapped top guard (optional)
    mapped stack, grows downward
    unmapped lower guard
lower addresses
```

The current `process_stack.c` maps user stacks at a fixed top and allocates
kernel stacks through the general allocator. Adding guards will therefore
require changing stack reservation/mapping rather than merely adding a canary.
The reaper stacks and AP bootstrap stacks are separate special cases and must
not be forgotten.

A guard fault should be distinguishable from a generic page fault by checking
the VM mapping metadata and emitting `TRACE_GUARD_FAULT`.

### Ownership and fault correlation

When a page fault or invalid access occurs near an allocation, the crash report
should search the allocation history and state:

```text
write at 0x80203ffc

nearest allocation:
  id: 18292
  base: 0x80203f00
  size: 240
  owner: process_server pid=4
  state: FREED
  freed at: process_destroy+0x34
  allocated at: process_create+0x52
```

The lookup must be bounded and safe in a panic path. If the normal allocator
metadata is corrupt, report that fact instead of walking an untrusted list
forever.

## Crash and State Dumps

The current exception path has the raw data needed for a much better dump:
`struct i386_trap_frame` contains the vector, general registers, EIP, CS,
EFLAGS, user ESP, SS, and error code. Page faults can additionally read CR2.

At a minimum, a crash dump should capture:

```text
dump kind and reason
PID/TID and logical CPU
exception vector and error code
fault address (CR2 for page faults)
EIP, ESP, EBP, EFLAGS, CS, SS, CR3
all general registers from the trap frame
current syscall number and IPC span/request if known
process state, assigned CPU, and wait resource
held lock classes and lock wait state
VM mapping summary around EIP and fault address
bounded stack trace
last N trace events from every CPU
trace dropped/torn-record counts
allocation records near the fault address
```

### Crash path rules

- Capture raw state before calling `kprintf` or any helper that may acquire a
  lock or allocate.
- Set a global panic/crash state so a second CPU does not recursively overwrite
  the first dump. Record the second CPU as a secondary crash event if possible.
- Try to stop other CPUs, but do not make dump generation depend on a working
  IPI path.
- Use bounded loops for stack walking, VM lookup, allocation lookup, and ring
  copying.
- Validate every frame pointer for alignment, monotonic progress, and stack
  bounds. Walk a user stack only through safe address-space reads.
- Keep a human-readable serial summary and a machine-readable binary dump.

The existing `panic` macro in `kernel/include/kernel/display.h` prints source
information and calls `abort()`. Centralize the structured part in a
`crash_dump_capture()` or equivalent helper, then retain the current source
file/line text. Avoid replacing the macro with a path that itself depends on
the allocator or function instrumentation.

Use stable diagnostic markers around test-visible dumps, for example:

```text
JANOS:CRASH:BEGIN
JANOS:CRASH:REGISTERS
JANOS:CRASH:TRACE
JANOS:CRASH:END
```

These markers are for harnesses only; the complete serial log must remain
diagnostic and must not be the sole test contract.

## Stack Protector and UBSan

### Stack protector

For eligible debug C targets, add `-fstack-protector-strong` behind an explicit
Meson option. Provide freestanding implementations equivalent to:

```c
uintptr_t __stack_chk_guard;

__attribute__((noreturn, no_instrument_function))
void __stack_chk_fail(void)
{
    crash_report_stack_corruption();
    abort();
}
```

Initialize the guard during boot, preferably from available boot entropy. A
nonzero deterministic fallback is acceptable only for very early bootstrap
code and should be replaced before user code runs. The failure function must
not be function-instrumented and must not allocate.

Verify the cross compiler's generated symbols and link behavior. Low-level boot,
context-entry, and failure-path code may need `-fno-stack-protector` if it runs
before the guard exists or cannot call the failure handler safely.

### UBSan trap build

When supported by the cross compiler, try a separate test/debug target with:

```text
-fsanitize=undefined
-fsanitize-undefined-trap-on-error
```

The trap mode is attractive for freestanding JanOS because it does not require
the normal hosted UBSan runtime. Undefined behavior should become an invalid
opcode or compiler-selected trap, which the exception handler can capture with
the normal register and trace dump.

Make this optional. If the cross compiler rejects one of the flags, Meson
configuration should fail clearly for that option or disable the target with a
specific warning; it must not silently apply a partial sanitizer configuration.

## Optional Compiler Function Tracing

GCC's `-finstrument-functions` inserts calls to:

```c
void __cyg_profile_func_enter(void *this_fn, void *call_site);
void __cyg_profile_func_exit(void *this_fn, void *call_site);
```

Implement these hooks in a separate source file and mark them,
`trace_emit()`, the dump path, allocator bootstrap, and low-level context code
with `no_instrument_function` as appropriate.

The hooks should record:

```text
FUNCTION_ENTER: this_fn, call_site, per-CPU depth
FUNCTION_EXIT:  this_fn, call_site, per-CPU depth, optional duration
```

Maintain a bounded per-CPU call stack or enough depth/sequence information for
the host to pair entries and exits. An unmatched exit, depth overflow, or
function filter change should be reported rather than corrupting the trace.

Function tracing must be opt-in and filterable by module or address range. It
can fill a 4096-event ring very quickly. Use explicit filters for the kernel,
one server, or one address range during a debugging session.

The hook receives addresses, not typed arguments. It cannot safely infer that
an argument is a PID, pointer, string, or flags value. Add explicit typed
tracepoints at important boundaries instead:

```text
syscall dispatch
IPC handlers
process creation/start/exit
scheduler operations
lock operations
allocator and VM operations
device requests
```

Do not add argument formatting to every internal function.

## Trace Dump Transport

### Stream format

The host decoder needs a versioned stream header before event records. It should
contain at least:

```text
magic:           JTRC
format version
header size
event size (64 in version 1)
architecture and endianness
CPU count and ring capacity
boot identifier
trace feature flags
trace clock information, if calibrated
```

Dump each CPU ring with a small chunk header containing the CPU ID, first and
last sequence, event count, dropped count, payload byte count, and an optional
checksum. Use little-endian encoding explicitly. The decoder must reject
impossible sizes and use the chunk length to resynchronize after a truncated
serial transfer.

### Serial and QEMU

Do not write arbitrary binary records onto the normal text serial stream during
normal operation. The current QEMU setup uses `-serial stdio`, so binary bytes
would corrupt the terminal and make failures harder to read.

Preferred transport:

1. Use the QEMU `isa-debugcon` port `0xe9` for trace frames. Keep COM1
   (`-serial stdio` or a text log) for human output.
2. Add a run/debug mode that writes the trace channel to a host file.
3. On panic or an explicit debug command, emit the framed binary dump through
   that channel.
4. If no second channel is available, use an ASCII-hex or base64 framed
   fallback with a clear `JTRC-HEX-BEGIN` marker. Do not make the normal path
   depend on this slower fallback.

The dump can be CPU-by-CPU and unsorted. The host has the sequence and
timestamp data needed to merge it. A serial text report should always include
the binary dump's boot ID, format version, and dropped count.

## Host Decoder and Reports

The host-side parser is `tools/trace_decode.py`; `tools/jantrace.py` provides
reports, wait-for analysis, and Perfetto output without target dependencies:

```sh
python3 tools/jantrace.py report trace.bin \
  --elf kernel=build-debug/kernel/JanOS.kernel

python3 tools/jantrace.py deadlocks trace.bin

python3 tools/jantrace.py perfetto trace.bin \
  --out janos-trace.json \
  --elf kernel=build-debug/kernel/JanOS.kernel
```

Keep the decoder's format parser and report generation separable so a host unit
test can feed synthetic records without starting QEMU.

### Decoder responsibilities

The decoder should:

1. Validate the stream header, event size, chunk lengths, endianness, and
   checksums where present.
2. Reconstruct each CPU ring by sequence number and report gaps, overwrites,
   and torn records.
3. Merge events by timestamp while preserving per-CPU sequence order. Mark
   cross-CPU ordering as uncertain when timestamps tie or clocks are known to
   be skewed.
4. Resolve kernel and user addresses against the correct ELF file. Do not
   symbolize a user address with the kernel ELF merely because it has the same
   numeric width.
5. Correlate IPC events using endpoint generation, local request ID, trace ID,
   and span IDs. Report unmatched sends, receives, replies, timeouts, and
   cancellations.
6. Reconstruct process state and scheduler residency, including time blocked,
   time runnable, and last wake reason.
7. Rebuild lock ownership and the combined wait-for graph. Print definite and
   possible cycles with their source events and call sites.
8. Build allocation lifetime history by allocation ID and address, then relate
   page faults and redzone failures to the closest known allocation.
9. Report event loss prominently at the beginning of every report.

### Text report

The text report should prioritize conclusions over an unfiltered event dump:

```text
TRACE SUMMARY
  boot: 0x91422a91
  CPUs: 2
  events: 18,432
  dropped: cpu0=0 cpu1=12
  time range: ...

WAITDEP DEADLOCK
  pid=7 waits for request endpoint=9 request=882
  request=882 is serviced by pid=9
  pid=9 waits for process_lock
  process_lock is owned by pid=7

LONGEST LOCK HOLDS
  process_lock: 91.1 ms, pid=7, cpu=0, process_snapshot+0x34

IPC TRACE 100
  shell -> procserv -> filesystem -> block
```

Provide filters for PID, CPU, endpoint, local request ID, global trace ID,
event category, and time range. A `show everything caused by trace 100`
operation is more valuable than a raw serial grep.

### Symbolization

Store addresses, not function names, in target events. The host can use
`addr2line`, `nm`, or `objdump` against:

```text
build-debug/kernel/JanOS.kernel
build-debug/kernel/JanOS.test.kernel
the exact user/server ELF artifacts used for the boot disk
```

The decoder must accept explicit module-to-ELF mappings and, if necessary,
load bases. Debug symbols must match the boot artifact. If a symbol is missing,
show the raw module, address, and offset instead of inventing a name.

With frame pointers enabled, the crash path can capture a bounded EBP chain:

```text
EBP -> previous EBP, return address
     -> previous EBP, return address
     -> ...
```

Validate bounds and monotonicity before dereferencing each frame. Symbolize on
the host, where malformed or missing debug information cannot crash the kernel.

### Perfetto output

Convert events to Chrome Trace JSON, which Perfetto can import. Suggested
mappings are:

```text
processes and CPUs       process/thread tracks
run/block intervals      duration events
IPC send/receive         instant events plus flow start/finish arrows
lock hold intervals      duration events
allocation counters      counter tracks
page faults and panics   instant events
```

Use `trace_id`/`span_id` as flow IDs. An IPC send is not a synchronous function
duration, so flow events are more appropriate than pretending the sender ran
until the receiver replied. Include endpoint, request, sender, receiver, and
message type in the JSON `args` object.

The output should remain useful even when records are missing. Perfetto traces
with a visible dropped-event counter are preferable to silently fabricated
continuous spans.

## Build Integration

Add explicit Meson options rather than relying on an implicit `DEBUG` macro.
A possible first set is:

```meson
option('debug_trace', type: 'boolean', value: false,
       description: 'Enable binary kernel event tracing')
option('debug_lockdep', type: 'boolean', value: false,
       description: 'Enable lock dependency and wait-for analysis')
option('debug_allocator', type: 'boolean', value: false,
       description: 'Enable allocator redzones, poisoning, and quarantine')
option('debug_stack_guards', type: 'boolean', value: false,
       description: 'Enable selective stack and allocation guard pages')
option('debug_function_trace', type: 'boolean', value: false,
       description: 'Enable compiler function entry/exit tracing')
option('debug_schedule_fuzz', type: 'boolean', value: false,
       description: 'Enable seeded scheduling-point injection')
option('debug_ubsan', type: 'boolean', value: false,
       description: 'Enable UBSan trap instrumentation when supported')
```

The names may be consolidated, but each high-overhead feature needs an
independent switch. The normal debug build should be able to turn on binary
tracing and crash capture without turning on function tracing or a large
quarantine.

Suggested target integration:

- Add `kernel/include/kernel/trace.h` and `kernel/src/core/trace.c` to the
  kernel target. Keep the tracing ABI private; do not install it under
  `sdk/include/janos` until a user-visible trace API is deliberately approved.
- Add separate source files for lockdep, waitdep, crash dump, and debug
  allocator functionality rather than growing `ipc.c` or `scheduler.c` into a
  single debugging file.
- Add `-DJANOS_TRACE`, `-DJANOS_LOCKDEP`, and similar defines only when the
  matching option is enabled.
- Add `-finstrument-functions` only to explicitly selected target sources, and
  add `-fno-instrument-functions` to the hook and low-level files.
- Apply stack protector and UBSan flags only to C sources/targets that can run
  after their runtime support is initialized. Assembly files do not consume
  these flags.
- Ensure release builds either omit the feature entirely or retain only the
  minimum crash behavior explicitly chosen for release diagnostics.

## Host Compatibility Testing

Many server bugs are independent of privileged JanOS behavior. A future host
compatibility layer should map:

```text
JanOS build:       janos_ipc_send() -> syscall
Linux-host build:  janos_ipc_send() -> Unix socket or deterministic mock
```

Use it for message parsing, protocol handlers, allocation ownership, file and
filesystem parsers, and state-machine tests under Clang ASan/UBSan or
Valgrind. The compatibility layer will not reproduce JanOS page tables, real
interrupt routing, exact scheduler races, or kernel allocator behavior. It is
a P2 complement, not a replacement for the target trace and QEMU tests.

Keep protocol logic separable from the actual syscall transport so host tests
can inject send, receive, reply, timeout, malformed-message, and allocation
failures. Do not make the initial tracing milestone wait for this layer.

## Schedule Fuzzing and Replay

### Seeded schedule injection

Add a `DEBUG_SCHED_POINT(site)` helper at safe boundaries first:

```text
after a lock release
before/after IPC enqueue or reply
after a process wake
after a mapping operation
before a user return
```

Do not automatically yield from every `spin_unlock()` in the first version.
That will produce excessive noise and can yield from contexts where scheduling
is illegal.

Use a small deterministic PRNG and record:

```text
seed
current PRNG state
schedule-point site ID
decision (yield, delay, no-op)
```

Only inject a yield when interrupts and lock state make it safe. Never schedule
while a spinlock is held or while the current path is in an interrupt context
that cannot be switched. On failure, include the original seed and number of
decisions in the crash dump.

The same seed is not sufficient if external input differs, so record the
decision events as well.

### QEMU record/replay

QEMU's record/replay support can capture nondeterministic VM inputs such as
interrupts, clocks, and external input. Add a separate QEMU mode for replay
rather than mixing it into the normal multi-threaded run command without
checking the installed QEMU version.

Conceptually:

```text
failure -> save QEMU replay log and JanOS trace dump
        -> replay the same VM execution
        -> attach GDB before the suspected event
        -> inspect the corresponding trace span
```

The QEMU replay log is not a replacement for JanOS trace data: replay says what
the VM did deterministically, while the JanOS events explain process, IPC, and
lock meaning.

## Test Plan

Follow the existing three layers in `docs/testing.md`:

```text
host unit tests
    |
kernel self-tests in QEMU
    |
full QEMU integration tests
```

### Host tests

Add focused tests for logic that does not require privileged instructions:

- `trace_format`: header validation, little-endian encoding, event-size
  validation, unknown events, truncated chunks, and checksum failures.
- `trace_ring`: ordering, wraparound, dropped counts, disabled masks, nested
  writer suppression, and torn-record rejection.
- `lockdep`: duplicate edges, recursion, acyclic order, cycle detection,
  bounded class/edge capacity, and call-site retention.
- `waitdep`: lock-only cycle, IPC-only cycle, mixed lock/IPC cycle, endpoint
  generation reuse, cleanup, possible versus definite cycles, and graph limits.
- `debug_allocator`: alignment, redzone checks, invalid frees, cross-cache
  frees, double frees, poisoning, quarantine eviction, and metadata exhaustion.
- `trace_report`: causal tree reconstruction, unmatched request reporting,
  per-CPU merge ordering, and symbolization fallback.

Host tests should use fake clocks, fixed IDs, and fixed event arrays. They must
not include privileged kernel page-table or port operations.

### Kernel self-tests

Add deterministic kernel tests for:

- a synthetic trace sequence and ring wrap;
- per-CPU event ownership with one, two, and four CPUs;
- a real lock-order cycle in a test-only lock graph;
- a real mixed wait graph using test processes/endpoints;
- allocator redzone and quarantine behavior in the target allocator;
- stack protector and invalid-opcode/UBSan trap handling when enabled;
- crash dump collection with a deliberately faulting test process.

Use the existing machine-readable test markers such as:

```text
JANOS:TEST:TRACE:PASS
JANOS:TEST:LOCKDEP:PASS
JANOS:TEST:WAITDEP:PASS
JANOS:TEST:ALLOCATOR_DEBUG:PASS
JANOS:TEST:CRASH_DUMP:PASS
```

Keep ordinary trace text out of the pass/fail contract.

### QEMU integration tests

Run the existing pingpong and server scenarios with one, two, and four CPUs.
The pingpong test is particularly important because it exercises the same
pending-send, receive, reply, wake, timeout, and cleanup paths that the trace
must describe.

At minimum, assert that:

- every successfully queued request has a receive or a defined cancellation;
- every synchronous call has exactly one reply, timeout, cancellation, or
  endpoint-close completion;
- every blocked process has a later wake or process-exit cleanup event;
- reply delivery resumes the original PID, not a reused or unrelated process;
- a process killed while blocked leaves no endpoint, wait queue, timeout, or
  waitdep edge behind;
- two clients on different CPUs preserve their own request/span identities;
- trace overflow reports dropped records without changing test success/failure;
- serial behavior and existing `JANOS:TEST:*` markers remain stable.

Add a dedicated fault guest later for divide-by-zero, invalid opcode, stack
smash, guard-page hit, user page fault, and kernel test panic paths.

## Implementation Sequence

The following sequence keeps each change testable and avoids starting with the
most invasive memory instrumentation.

### P0-A: Trace core

1. Add event IDs, the 64-byte event definition, stream version, and ring tests.
2. Add static per-CPU rings and a non-allocating `trace_emit()`.
3. Add a category mask, recursion suppression, dropped counters, and a raw
   framed dump API.
4. Initialize it early enough to capture boot and CPU-online events.
5. Add a host parser that can decode a synthetic stream before QEMU transport
   exists.

Acceptance: a one-CPU and two-CPU test can emit, wrap, dump, and decode events;
the normal serial path is unchanged; no trace event path acquires a lock.

### P0-B: Scheduler and IPC timeline

1. Add scheduler state-transition and context-switch events at the current
   scheduler hook points.
2. Add IPC request metadata, trace/span allocation, parent propagation, and
   send/receive/reply/wait/timeout/cancel events.
3. Add process active syscall and active IPC context fields under the debug
   feature.
4. Exercise pingpong on 1, 2, and 4 CPUs and decode the resulting causal tree.

Acceptance: a blocked IPC call explains its endpoint, request, span, deadline,
and wake result; no request completion is reported before the continuation is
actually committed.

### P0-C: Lockdep and waitdep

1. Register the major existing locks and add acquisition/hold timing hooks.
2. Add bounded lock ordering edges and cycle reporting.
3. Add wait-resource nodes to process block/wake, IPC, endpoint cleanup, and
   lock paths.
4. Add synthetic host graph tests and a target mixed-cycle test.

Acceptance: a test-only `A -> B`, `B -> A` sequence reports the cycle; a real
mixed process/IPC/lock cycle prints the complete wait path; intentional
allocator recursion does not create a false self-cycle.

### P0-D: Crash, allocator, and stack protection

1. Add structured exception/panic capture and bounded stack traces.
2. Include recent per-CPU trace data and process/lock/wait state in the dump.
3. Add allocation event metadata, then selected redzones and poisoning.
4. Add quarantine and invalid-free reports.
5. Add stack protector support and test its failure path.
6. Add guard pages to user/kernel stacks and selected buffers after the normal
   stack mapping logic is understood.

Acceptance: a deliberate user fault produces a useful dump without crashing
the dump path; a redzone overwrite names the allocation and call site; a stack
smash reaches `__stack_chk_fail`; a guard-page hit is distinct from an
unmapped-address fault.

### P1: Function tracing, UBSan, and host views

1. Add optional compiler function entry/exit hooks with filters.
2. Add explicit typed boundary tracepoints for important arguments.
3. Validate UBSan trap flags and integrate traps with exception reporting.
4. Finish text filtering, symbolization, and Perfetto conversion.

Acceptance: function tracing can be enabled for one module without exhausting
the ring immediately; a typed IPC event includes handles/IDs without payload
strings; a Perfetto trace shows CPU/process tracks and IPC flow arrows.

### P1/P2: Fuzzing, replay, and host sanitizers

1. Add seeded safe scheduling points and failure seed reporting.
2. Add a separate QEMU record/replay mode.
3. Extract server protocol logic behind a Linux host compatibility layer.
4. Run host server tests under ASan/UBSan/Valgrind.
5. Investigate shadow memory/KASAN only after redzones, quarantine, guards, and
   UBSan have measurable coverage.

## Suggested File Map

The names are suggestions; keep the responsibilities separate:

```text
kernel/include/kernel/trace.h
kernel/src/core/trace.c
kernel/include/kernel/lockdep.h
kernel/src/core/lockdep.c
kernel/include/kernel/waitdep.h
kernel/src/core/waitdep.c
kernel/include/kernel/crash_dump.h
kernel/src/core/crash_dump.c
kernel/include/kernel/debug_alloc.h
kernel/src/mm/debug_alloc.c
tools/jantrace.py
tools/trace_events.py or tools/trace_events.json
tests/host/trace_format_test.c
tests/host/lockdep_test.c
tests/host/waitdep_test.c
tests/host/debug_allocator_test.c
```

Likely existing files to modify for hooks are:

```text
meson.build
meson.options
kernel/meson.build
kernel/include/kernel/spinlock.h
kernel/include/kernel/process/process.h
kernel/src/process/process.c
kernel/src/process/scheduler.c
kernel/src/ipc/ipc.c
kernel/src/core/interrupt.c
kernel/src/arch/i386/cpu/smp.c
kernel/src/mm/allocator.c
kernel/src/mm/slab_allocator.c
kernel/src/mm/mem_allocs.c
kernel/src/process/stack.c
tools/run-qemu.sh
tests/host/meson.build
tests/integration/meson.build
```

The `sdk/include/janos` ABI should not be changed for the initial private
kernel tracing work. Any future user-visible trace control must be a separate,
reviewed ABI addition.

## Risks and Mitigations

| Risk | Mitigation |
| --- | --- |
| Trace hooks recurse through allocation or locks | Static rings, no allocation, suppression depth, `no_instrument_function` |
| Trace output corrupts serial logs | Separate QEMU debug channel, framed fallback |
| TSC differs across CPUs | Preserve per-CPU sequence order and expose clock uncertainty |
| Lockdep creates false cycles through its own locks | Exclude debug internals and use fixed metadata tables |
| Allocator instrumentation recurses | Keep a raw backend and static metadata reserve |
| Crash dump faults while inspecting bad memory | Bounded, validated reads and best-effort sections |
| Endpoint slot reuse confuses reports | Include full generation-bearing handle and request span IDs |
| PIDs or 32-bit counters wrap | Define boot-local wrap behavior and report generation/boot ID |
| Function tracing overwhelms rings | Opt-in filters and separate category mask |
| Debug features alter scheduling | Keep trace-only mode separate from schedule fuzzing |
| Sanitizer flags unsupported by cross GCC | Probe at configuration and make the feature explicit |
| Debug memory overhead hides normal bugs | Make quarantine/guards selectable and report active mode |

## Completion Criteria

The integrated stack is ready for normal use when all of the following are
true:

- A QEMU pingpong run produces a decodable binary trace with CPU, PID, local
  request, trace ID, span ID, and wake reason for every IPC transaction.
- A two-server synchronous cycle is rendered as a causal tree and a wait-for
  cycle, not just as two blocked PIDs.
- Lock acquisition, contention, release, wait time, and hold time can be
  correlated with the same scheduler and IPC events.
- A process and CPU crash dump contains registers, CR3, stack frames, current
  IPC/syscall context, held locks, allocation history, and recent events.
- Ring overflow, malformed dump data, endpoint cleanup, timeout races, and
  process exit are all visible and tested.
- Redzone, double-free, poison, quarantine, stack protector, and selected guard
  page failures identify the relevant allocation or stack.
- The host decoder can symbolize the exact kernel and user ELF artifacts and
  can emit a useful text report plus Perfetto-compatible JSON.
- Existing host, contract, kernel self-test, pingpong, framebuffer, and shell
  tests continue to pass with tracing disabled and with the intended debug
  features enabled.

## References

The following references explain the established techniques that this JanOS
design adapts:

- [Linux lockdep design](https://docs.kernel.org/locking/lockdep-design.html)
- [Linux ftrace](https://docs.kernel.org/trace/ftrace.html)
- [GCC instrumentation options](https://gcc.gnu.org/onlinedocs/gcc/Instrumentation-Options.html)
- [Linux lock statistics](https://docs.kernel.org/locking/lockstat.html)
- [Linux KASAN](https://docs.kernel.org/dev-tools/kasan.html)
- [QEMU record/replay](https://www.qemu.org/docs/master/system/replay.html)
- [Perfetto external trace formats](https://perfetto.dev/docs/getting-started/other-formats)
