# `resmon` Freeze Investigation

## Status

- Root cause confirmed: IPC timeout deadlines used `GLOBAL_TICK`, but the APIC
  scheduler timer never advanced it.
- Fix implemented in the scheduler timebase and bounded diagnostic markers added.
- Follow-up slab-list corruption fix implemented and covered by a kernel self-test.
- Controlled QEMU verification passes; repository non-trace tests pass.
- The debug-stack build remains blocked by the pre-existing 64k trace-ring
  memory footprint during multi-CPU startup.

## Reproduction

The controlled two-CPU QEMU run completed 14 `resmon` commands, then stalled on
the next command. The serial log ended after `resmon started pid=19` without a
new shell prompt. There were no panic, page-fault, or exception markers.

At the stall, GDB reported:

- `GLOBAL_TICK == 0`.
- `scheduler_stats.total_ticks == 54753`.
- `pid=19` was `PROCESS_ZOMBIE` with `exit_complete == true` and parent `pid=4`.
- The shell was `PROCESS_BLOCKED` on its input endpoint.
- Both runqueues were empty and both CPUs had `current_process == nullptr`.
- The process, scheduler, allocator, IPC, and address-space locks were unlocked.

This is not a resource-snapshot deadlock. The snapshot process exits; the shell
cannot observe that exit because it waits in its timed IPC receive indefinitely.

## Root Cause

`apps/shell/main.c` calls `janos_ipc_receive(..., timeout=1)` while a foreground
process exists. `kernel/src/ipc/ipc.c` converts that timeout into a deadline
based on `GLOBAL_TICK`, and `ipc_tick()` uses the same clock to wake expired
receivers.

`GLOBAL_TICK` was incremented only by the PIT handler in
`kernel/src/init/boot.c`. On the APIC/QEMU path, scheduling proceeded through
`scheduler_lapic_timer()` and `scheduler_tick()`, while the PIT counter stayed
at zero. Therefore a deadline of `GLOBAL_TICK + 1` was never expired.

## Fix

`scheduler_tick()` now advances the shared timer clock atomically. The PIT
handler no longer owns the increment, preventing two timer sources from
double-counting the same scheduler timebase. Atomic reads are exposed through
`timer_current_tick()` and used by IPC deadlines and scheduler trace records.

The trace-ring initializer also uses `memset` instead of a compound assignment.
This avoids placing a 4 MiB `struct trace_ring` temporary on the 2 MiB boot
stack when the existing `TRACE_RING_CAPACITY=64000u` configuration is enabled.

Bounded markers are present for the first few scheduler/PIT ticks and first 32
resource snapshots:

- `[timer] scheduler tick ...`
- `[timer] pit irq ...`
- `[resmon] snapshot begin ...`
- `[resmon] snapshot end ...`

## Verification

1. `meson compile -C build` and `meson compile -C build iso` passed.
2. A controlled two-CPU QEMU sequence completed 30/30 `resmon` commands,
   producing 31 prompts, 30 snapshots, 30 starts, and no panic/exception
   markers. Timer and snapshot markers showed advancing ticks and completed
   `5/5` process snapshots.
3. `meson test -C build --print-errorlogs` passed all 25 tests.
4. `meson compile -C build-debug` passed. `meson test -C build-debug` passed
   19/25 tests; the six multi-CPU/guest failures stop after `I am cpu 0 :)`
   because the existing 64k trace-ring layout prevents AP startup. This is
   independent of the timer fix and needs separate trace/memory work.
5. The existing shell stress harness processed 100 additional `resmon` starts
   without a panic, but its full 100-command run exceeded the external command
   timeout during its slow post-stress acceptance sequence.

The older `janos-trace.bin` remains a lossy capture from a previous build and
is not evidence against this fix.

## Follow-up Debug Findings

A later debug-stack run was stopped after 90 completed `resmon` starts. The
next run did not merely wait for an IPC timeout: CPU 0 entered `abort()` from
the exception dispatcher while freeing a virtual-memory entry. The backtrace
was:

```text
abort()
  exception_dispatch()
  slab_free_obj()       kernel/src/mm/slab_allocator.c:693
  vmm_entry_free()      kernel/src/arch/i386/mm/vir_mem.c:724
  vmm_alloc()           kernel/src/arch/i386/mm/vir_mem.c:820
  temporary_mapping()   kernel/src/arch/i386/mm/vir_mem.c:245
```

At the stop, `GLOBAL_TICK` was `0x541b`, so the timer was advancing. This is
therefore a separate allocator/list-corruption issue, not a reappearance of
the original IPC deadline deadlock.

The `vmm_entry` slab cache at `0xc0002000` was inconsistent:

- `free_objs == 0x79` (121), while one slab holds only `0x71` (113) objects.
- The partial-list head pointed to list node `0xc0633fc0`.
- The corresponding slab metadata at `0xc0633fa8` was mostly zeroed, but its
  stale list pointer remained connected to the cache.
- A valid partial slab at `0xc000205c` still pointed back to that stale node.

The slab debug-quarantine ring was full (`64/64`) and contained entries for
the `vmm_entry` cache. This makes an empty-slab quarantine/release path that
fails to unlink the slab before poisoning or freeing it the leading
hypothesis, but the first corrupting write has not been proven.

The allocator fix now tracks each slab's owning cache list explicitly instead
of using `list_is_first()` as a membership test. Full slabs are moved to the
partial list regardless of their position, and released slabs are unlinked,
reset, and marked inactive before their backing metadata is poisoned or freed.
Quarantine eviction ignores inactive slabs, and invalid object offsets and
counter underflow are rejected.

The retained trace was lossy: CPU 0 dropped `3,995,112` events and CPU 1
dropped `201,585` events. Consequently, the trace does not identify the
original writer that damaged the list.

The new `SLAB` kernel self-test allocates across multiple full slabs, frees an
object from a non-head full slab, reallocates, and drains the cache. It passes
in both normal and `JANOS_DEBUG_STACK` builds. The full normal and debug test
suites pass (`25/25` each). A debug shell run completed 10 additional
`resmon` starts with no panic or exception markers; a longer run reached 60
starts before the external command timeout, also without allocator failures.
