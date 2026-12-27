tests = []

minilib_dir = meson.current_source_dir() / '..' / '..' / 'minilib'
minilib_printf = files(minilib_dir / 'printf.c')[0]
link_script = files('kernel.ld')[0]
boot = files('boot.S')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-I', minilib_dir, minilib_printf, boot,
          '-Wl,-T', link_script,
          '-Wl,-melf_x86_64',
          '-Wl,--no-warn-rwx-segments',
          '-Wl,--build-id=none',
          '-lgcc']
qemu_def_args = ['-display', 'none',
                 '-device', 'isa-debugcon,chardev=stdio',
                 '-chardev', 'stdio,id=stdio',
                 '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x4',
                 '-kernel']

# Multi arch tests
multi_src = []
foreach t: tcg_tests['multiarch-softmmu']['tests']
  foreach src, setup: t
    new_cflags = cflags
    if fs.stem(src) == 'memory'
      new_cflags += '-DCHECK_UNALIGNED=1'
    endif
    if src not in multi_src
      setup += {'cflags': [new_cflags]}
      multi_src += src
    endif
    tests += {src: setup + {'qemu_args': qemu_def_args}}
  endforeach
endforeach

# Tests that run as a TD, whose firmware they are, on an emulated TDX module
if 'CONFIG_TDX' in config_all_devices
  tdx_cflags = ['-O1', '-nostdlib', '-ffreestanding', '-fno-pic', '-no-pie',
                '-mcmodel=large', '-mgeneral-regs-only', '-mno-red-zone',
                '-fcf-protection=none', '-fno-stack-protector',
                '-Wa,--noexecstack',
                '-I', minilib_dir, minilib_printf, files('tdx-boot.S')[0],
                files('tdx-lib.c')[0],
                '-Wl,-T', files('tdx.ld')[0],
                '-Wl,--oformat=binary',
                '-Wl,--no-warn-rwx-segments',
                '-Wl,--build-id=none']
  tdx_variants = {
    'tdx-cpuid.c': {'': []},
    'tdx-insn.c': {'': []},
    # The shared bit is bit 47, or bit 51 on a host with 52 bits.
    'tdx-memory.c': {
      '': [],
      '-52': [',phys-bits=52'],
      '-pending-ve': ['', ',sept-ve-disable=off', '-DPENDING_VE'],
      '-huge': ['', ',huge-pages=on', '-DHUGE_PAGES'],
    },
    'tdx-msr.c': {'': []},
    'tdx-reset.c': {'': []},
    'tdx-strict.c': {'': ['', ',implicit-conversion=off']},
    'tdx-tdcall.c': {'': [], '-52': [',phys-bits=52']},
    'tdx-vmcall.c': {'': []},
  }
  foreach src, variants: tdx_variants
    foreach suffix, v: variants
      setup = {
        'cflags': tdx_cflags + (v.length() > 2 ? [v[2]] : []),
        'qemu_args': ['-accel', 'tcg',
                      '-machine', 'q35,confidential-guest-support=tdx0',
                      '-object', 'tdx-guest,id=tdx0' + v.get(1, ''),
                      '-cpu', 'SapphireRapids' + v.get(0, ''),
                      '-smp', '2', '-m', '256M',
                      '-display', 'none', '-vga', 'none', '-nodefaults',
                      '-device', 'isa-debugcon,chardev=stdio',
                      '-chardev', 'stdio,id=stdio',
                      '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x4',
                      '-bios'],
      }
      if suffix != ''
        setup += {'exe_name': fs.stem(src) + suffix}
      endif
      if src == 'tdx-strict.c'
        setup += {'wrapper': [find_program('./expect-stop.py'),
                              'a write as shared memory at 0x2000000']}
      endif
      tests += {src: setup}
    endforeach
  endforeach
endif

tests += {
  'patch-target.c': {
    'cflags': cflags,
    'qemu_args': qemu_def_args,
    'plugin_test': {
      'plugin': 'patch',
      'args': ['target=ffc0', 'patch=9090', 'use_hwaddr=true'],
    },
    'wrapper': [prog_check_plugin_output,
                find_program('./validate-patch.py')]
  },
  'x2apic-mmio.c': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max'] + qemu_def_args
  }
}

if 'nephrite-system-x86_64' in emulators
  tcg_tests += {
    'x86_64-softmmu': {
      'cc': 'x86_64-linux-gnu-gcc',
      'cc_alt': ['x86_64-redhat-linux-gcc', 'x86_64-elf-gcc'],
      'cc_dockerfile': 'debian-amd64-cross',
      'folder': 'x86_64/system',
      'gdb_arch': 'x86_64',
      'qemu': emulators['nephrite-system-x86_64'],
      'tests': tests,
    }
  }
endif
