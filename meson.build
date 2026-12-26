project('JanOS', 'c', version: '0.2.0-dev', meson_version: '>=1.6.0',
  default_options: ['c_std=c17', 'buildtype=debug', 'warning_level=2',
                    'werror=true', 'b_pie=false', 'b_staticpic=false'])

if not meson.is_cross_build() or host_machine.cpu_family() != 'aarch64'
  error('Configure with --cross-file config/aarch64-elf.ini')
endif

linker_script = files('boards/virt/link.ld')
kernel = executable('janos.elf',
  'arch/aarch64/entry.S', 'arch/aarch64/vectors.S',
  'arch/aarch64/mmu.c', 'arch/aarch64/cpu.c', 'boards/virt/board.c',
  'kernel/main.c', 'kernel/tasks.c', 'kernel/memory.c',
  'kernel/boot_memory.c', 'kernel/pmm.c', 'user/demo.c',
  include_directories: include_directories('include', 'boards/virt'),
  # Early boot code runs with the MMU off; unaligned data accesses can fault.
  c_args: ['-march=armv8-a', '-mgeneral-regs-only', '-mstrict-align', '-ffreestanding',
           '-fno-stack-protector', '-fno-pic'],
  link_args: ['-nostdlib', '-Wl,-z,max-page-size=4096',
              '-Wl,-T,' + meson.current_source_dir() / 'boards/virt/link.ld'],
  link_depends: linker_script)

objcopy = find_program('llvm-objcopy', native: true)
image = custom_target('image', input: kernel, output: 'janos.bin',
  command: [objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'],
  build_by_default: true)

qemu = find_program('qemu-system-aarch64', native: true)
vm = ['-machine', 'virt,gic-version=2', '-cpu', 'cortex-a76',
      '-smp', '1', '-m', '256M', '-nographic',
      '-nic', 'none', '-kernel', image]
interactive = [find_program('sh', native: true), files('tools/console.sh'), qemu] + vm
run_target('run', command: interactive)
run_target('debug', command: interactive + ['-S', '-gdb', 'tcp:127.0.0.1:1234'])
python = find_program('python3', native: true)
foreach config : [['off', '256'], ['on', '256'], ['off', '128']]
  test('virt-' + config[0] + '-' + config[1] + 'M', python, suite: 'qemu',
    args: [files('tests/boot.py'), qemu.full_path()] + config + vm,
    timeout: 20)
endforeach

pmm_test = executable('pmm-test', 'tests/pmm.c', 'kernel/pmm.c',
  native: true, include_directories: include_directories('include'),
  c_args: ['-UNDEBUG'])
test('physical-memory', pmm_test, suite: 'host')
boot_memory_test = executable('boot-memory-test', 'tests/boot_memory.c',
  'kernel/boot_memory.c', native: true,
  include_directories: include_directories('include'), c_args: ['-UNDEBUG'])
test('boot-memory', boot_memory_test, suite: 'host')
