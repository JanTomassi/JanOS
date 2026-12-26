"""Boot the raw image, exercise the serial monitor, and always reap QEMU."""
import os
import select
import subprocess
import sys
import time

qemu, virtualization, ram_mib, *args = sys.argv[1:]
args[args.index("-machine") + 1] += ",virtualization=" + virtualization
args[args.index("-m") + 1] = ram_mib + "M"
deadline = time.monotonic() + 12


def prompt(vm, *markers):
    output = bytearray()
    while not output.endswith(b"jan> "):
        timeout = deadline - time.monotonic()
        if timeout <= 0 or not select.select([vm.stdout], [], [], timeout)[0]:
            raise TimeoutError("serial prompt")
        data = os.read(vm.stdout.fileno(), 4096)
        if not data:
            raise RuntimeError("QEMU exited early")
        sys.stdout.buffer.write(data)
        sys.stdout.flush()
        output.extend(data)
        if b"PANIC" in output:
            raise RuntimeError("kernel panic")
    for marker in markers:
        if marker not in output:
            raise RuntimeError(f"missing {marker!r}")


probes = (b"PASS EL0 kernel read denied", b"PASS EL0 stack guard unmapped")
vmm = b"PASS VMM mappings and reclamation"
ipc = (b"PASS timer preempted both tasks", b"PASS pingpong: 128 transfers")
entry = b"entry EL2 -> EL1" if virtualization == "on" else b"entry EL1"
memory = f"PMM ready; RAM bytes=0x{int(ram_mib) << 20:016x} free pages=".encode()
with subprocess.Popen([qemu, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
    try:
        prompt(vm, entry, memory, vmm, *probes, *ipc)
        for cmd, expected in [(b"pingpong", ipc), (b"probe", probes),
                              (b"help", (b"list commands",)), (b"pingpong", ipc)]:
            vm.stdin.write(cmd + b"\r")
            vm.stdin.flush()
            prompt(vm, *expected)
    finally:
        vm.kill()
