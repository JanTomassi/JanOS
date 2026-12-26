# JanOS: AArch64 design and milestones

The long-term target is a Pi 5 running personal services. The first acceptance
test is repeatable boot, user isolation, preemption and IPC over serial. QEMU
`virt` provides a controlled test board. Its Cortex-A76 model exercises the
instruction set used on the Pi; it does not emulate BCM2712, RP1 or Pi firmware.

## What runs today

- `boards/virt/` defines the linker layout, PL011 console and GICv2 setup.
  The raw binary starts at `0x40080000`. The serial driver relies on QEMU's
  initial UART state. Device addresses remain fixed, but boot reads the RAM
  extent and reservations from the firmware DTB.
- `arch/aarch64/` enters EL1 directly or drops from EL2. It installs exception
  vectors, allocates page tables from the PMM, enables the MMU, switches TTBR0,
  and drives the virtual timer at approximately 100 Hz while demos run.
  Only general-purpose registers are supported. IRQs stay masked in the kernel.
- `kernel/` owns a two-task scheduler and synchronous one-word rendezvous.
  `SEND` waits for a matching `RECEIVE` and vice versa. A timer tick saves the
  current task and selects its peer if ready. Syscall decoding is in the CPU
  backend; `include/abi.h` declares the temporary demo calls.
- `user/demo.c` runs in EL0. Both tasks share read-only executable code. Each
  address space maps a different 4 KiB stack at the same virtual address.
  Both tasks check stack cookies and every message value. Two EL0 probes check
  for a permission fault when reading kernel data and a translation fault
  when reading below the user stack.
- `kernel/pmm.c` normalizes 64-bit RAM and reservation ranges, reserves whole
  pages touched by firmware data, and allocates and frees 4 KiB frames using a
  bitmap. It can track sparse banks and up to 16 GiB of usable RAM with static
  metadata. It has no internal locking; callers serialize it.

The QEMU board supplies one contiguous RAM bank. Boot reserves the startup
area, the kernel including BSS and its boot stack, the DTB itself, the FDT
reservation map, fixed `reserved-memory` ranges, and the initrd if present.
The early reader handles 32-bit and 64-bit cells and rejects reservation
layouts it can't honor, including dynamic or `no-map` reservations. Device
discovery and a Pi 5 memory map are separate work.

The VMM identity maps RAM and QEMU's low 1 GiB device window, with separate
permissions for kernel text, linked user code, read-only data, and writable
memory. It uses 39-bit virtual addresses, with one private 1 GiB region per
address space. It allocates page tables and stack frames on demand and
provides create, destroy, map, unmap, protect and lookup operations. Callers
own the data frames they map; the VMM reclaims its page-table frames. A
switch flushes local translations.

The demo still has two fixed task slots. PMM RAM has a writable kernel
alias and cannot be mapped executable; independent ELF programs will need
an executable-frame lifecycle that enforces W^X across aliases. Unexpected
faults, bad calls and deadlocks panic the kernel. Only built-in test code
should run here.

## Acceptance criteria for subsequent work

Keep the native memory tests and EL1 and EL2 Meson boot tests passing at each
step. The previous i386 tree provides reference behavior for process lifecycle,
service protocols, and user-visible commands.

1. **Boot information and memory.** Extend the bootstrap memory APIs for the
   ELF loader and the Pi 5 board. Add cross-page user copies that check access
   across the full span, and run memory tests against the Pi firmware memory
   map before loading independent user programs.
2. **Processes and IPC.** Load separate static ELF64 programs from a RAM image.
   Introduce endpoint rights, blocking and cancellation, spawn, exit and wait.
   A faulting client must leave other processes running. Repeat the old
   pingpong and process-reaping tests with independently linked executables.
3. **Headless userspace.** Move the monitor into a serial shell. Launch a
   process service, calculator and resource monitor. Verify interactive input,
   one-shot execution, cleanup and diagnostics after repeated launches.
4. **Storage and networking.** Use VirtIO block and network devices for QEMU.
   Verify app loading, persistence after reboot and a read-only status service
   reachable from the host. Keep transport drivers separate from filesystem
   and protocol code. Default tests should use disposable disk images and
   bind any forwarded service only to loopback.
5. **SMP and diagnostics.** Add per-CPU stacks, scheduler state, secondary CPU
   startup, interrupt routing, TLB shootdowns, trace and lock diagnostics.
   Stress scheduling and IPC under 1, 2 and 4 CPUs in both build modes.
6. **Display and input.** Restore framebuffer service, font rendering, input
   events and foreground shell handoff. Keep serial diagnostics available
   independently of display and input.

## Pi 5 hardware gate

Hardware work requires a separate decision to proceed. Start with a distinct
board target, a reviewed boot layout and the Pi debug UART. Confirm firmware
entry state, device tree, memory reservations and interrupt routing before
running the same isolation and IPC tests. Use a RAM image first. Storage writes,
RP1 PCIe/Ethernet, secondary cores and display each need their own hardware
checks. A successful QEMU test alone cannot validate those paths.
