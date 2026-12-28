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
    'tdx-reset.c': {'': [], '-short-image': ['', '', '-DIMAGE_OFFSET=PAGE']},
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
      elif suffix == '-short-image'
        setup += {'wrapper': [find_program('./expect-output.py'),
                              '0 section .* ends after the image']}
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
  'apic-base.c': {
    'cflags': cflags + ['-mgeneral-regs-only'],
    'qemu_args': ['-cpu', 'max,phys-bits=46'] + qemu_def_args
  },
  'x2apic-mmio.c': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max'] + qemu_def_args
  }
}

# Guests under a paravisor
paravisor_tests = {
  '-tdx': ['tdx', 'SapphireRapids', '-DTDX'],
  '-sev-snp': ['sev-snp', 'EPYC-Milan', '-DSEV_SNP'],
  '-private': ['tdx', 'SapphireRapids', '-DPRIVATE_ACCESS'],
}
foreach suffix, v: paravisor_tests
  setup = {
    'cflags': cflags + v[2],
    'exe_name': 'paravisor' + suffix,
    'qemu_args': ['-accel', 'tcg', '-cpu', v[1],
                  '-machine', 'pc,confidential-guest-support=pv0',
                  '-object', 'paravisor-guest,id=pv0,isolation=' + v[0]] +
                 qemu_def_args
  }
  if suffix == '-private'
    setup += {'wrapper': [find_program('./expect-stop.py'),
                          'as shared memory']}
  endif
  tests += {'paravisor.c': setup}
endforeach

# Bare SEV, SEV-ES, and SEV-SNP guests, as firmware of their own.
sev_cflags = ['-nostdlib',
              '-ffreestanding',
              '-fno-pic', '-no-pie', '-static',
              '-fno-stack-protector',
              '-fcf-protection=none',
              '-mno-red-zone', '-mgeneral-regs-only',
              '-Wa,--noexecstack',
              '-I', minilib_dir, minilib_printf,
              files('sev-boot.S')[0], files('sev-lib.c')[0],
              '-Wl,-T', files('sev-boot.ld')[0],
              '-Wl,--oformat=binary',
              '-Wl,--no-warn-rwx-segments',
              '-Wl,--build-id=none']
sev_guests = {
  'sev': 'sev-guest,policy=0x1',
  'sev-es': 'sev-guest,policy=0x5',
  'sev-snp': 'sev-snp-guest',
}
sev_args = ['-smp', '2', '-display', 'none', '-vga', 'none',
            '-nodefaults', '-no-reboot', '-d', 'guest_errors',
            '-device', 'isa-debugcon,chardev=stdio',
            '-chardev', 'stdio,id=stdio',
            '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x4']
expect_output = find_program('./expect-output.py')

# The source, what its executable's name ends in with the flags that it takes,
# the processor, the guest object's options, the line to wait for, the kind of
# guest where it is not SEV-SNP, and the machine's options.
sev_tests = [
  ['sev-snp-rmp.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-rmp.c', '', [], 'EPYC-Genoa', '', '^PASS'],
  ['sev-snp-rmp.c', '', [], 'EPYC-Venice', '', '^PASS'],
  ['sev-snp-vmsa.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-vmsa.c', '', [], 'EPYC-Milan', ',debug-swap=on', '^PASS'],
  ['sev-snp-vmsa.c', '', [], 'EPYC-Venice', '', '^PASS'],
  ['sev-snp-init.c', '', [], 'EPYC-Milan', '', '^PASS'],
]

# What the processor lacks, the guest is not launched with.
sev_tests += [
  ['sev-snp-rmp.c', '', [], 'EPYC-Rome', '', 'has no SEV-SNP'],
  ['sev-snp-rmp.c', '', [], 'EPYC-Milan', ',secure-tsc=on',
   'needs a processor with Secure TSC'],
  ['sev-snp-rmp.c', '', [], 'EPYC-Genoa', ',secure-tsc=on', '^PASS'],
]

# Which MSRs are the guest's own, and what is an instruction where.
sev_tests += [
  ['sev-pvalidate.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-pvalidate.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev'],
  ['sev-pvalidate.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev-es'],
  ['sev-msr.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-msr.c', '', [], 'EPYC-Genoa', '', '^PASS'],
  ['sev-insn.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-insn.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev-es'],
  ['sev-string.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev'],
  ['sev-modes.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev'],
  ['sev-modes.c', '', [], 'EPYC-Milan', '', '^PASS', 'sev-es'],
]

# Virtual TOM, whose shared memory starts at 4 GiB there, within the guest's
# memory, or is the same memory above all of it.
sev_tests += [
  ['sev-snp-vtom.c', '', [], 'EPYC-Genoa', '', '^PASS'],
  ['sev-snp-vtom.c', '', [], 'EPYC-Genoa', ',virtual-tom=0x100000000',
   '^PASS'],
  ['sev-snp-vtom.c', '', [], 'EPYC-Milan', ',virtual-tom=0x100000000',
   '^PASS'],
  ['sev-snp-vtom.c', '', [], 'EPYC-Genoa', ',virtual-tom=0x8000000000',
   '^PASS'],
  ['sev-snp-vtom.c', '', [], 'EPYC-Genoa',
   ',virtual-tom=0x8000000000,implicit-conversion=off', '^PASS'],
]

# Restricted Injection.
sev_tests += [
  ['sev-snp-restricted.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-restricted.c', '', [], 'EPYC-Milan', ',restricted-injection=on',
   '^PASS'],
  ['sev-snp-restricted.c', '', [], 'EPYC-Milan,-restricted-injection',
   ',restricted-injection=on', 'needs a processor with Restricted Injection'],
  ['sev-snp-restricted.c', '', [], 'EPYC-Venice',
   ',restricted-injection=on,secure-avic=on', 'exclude one another'],
]

# A vCPU at two VMPLs.
sev_tests += [
  ['sev-snp-vmpl.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-vmpl.c', '', [], 'EPYC-Milan', ',multi-vmpl=on', '^PASS'],
  ['sev-snp-vmpl.c', '', [], 'EPYC-Genoa',
   ',multi-vmpl=on,implicit-conversion=off', '^PASS'],
  ['sev-snp-vmpl.c', '', [], 'EPYC-Venice',
   ',multi-vmpl=on,secure-avic=on', '^PASS'],
  ['sev-snp-vmpl.c', '', [], 'EPYC-Milan',
   ',multi-vmpl=on,vmsa-reg-prot=on', '^PASS'],
  ['sev-snp-vmpl.c', '', [], 'EPYC-Milan,-vmsa-reg-prot',
   ',vmsa-reg-prot=on', 'needs a processor with VMSA register protection'],
  ['sev-snp-vmpl.c', '-svme', ['-DVMPL_BREAK=1'], 'EPYC-Milan',
   ',multi-vmpl=on', 'VMRUN refuses the VMSA .*: EFER.SVME is clear'],
  ['sev-snp-vmpl.c', '-permission', ['-DVMPL_BREAK=2'], 'EPYC-Milan',
   ',multi-vmpl=on', 'the VMPL.s permissions do not allow .* never ends'],
]

# An SVSM and its guest.
sev_tests += [
  ['sev-snp-svsm.c', '', [], 'EPYC-Milan',
   ',multi-vmpl=on,restricted-injection=on', '^PASS'],
]

# The APIC of each of them, and which one a device's interrupt goes to.
sev_apic = ',multi-vmpl=on,restricted-injection=on'
sev_tests += [
  ['sev-snp-apic.c', '', [], 'EPYC-Milan', sev_apic, '^PASS'],
  ['sev-snp-apic.c', '', [], 'EPYC-Milan', ',multi-vmpl=on', '^PASS'],
  ['sev-snp-apic.c', '-devices0', ['-DDEVICE_VMPL=0'], 'EPYC-Milan', sev_apic,
   '^PASS', 'sev-snp', ',device-plane=0'],
  ['sev-snp-apic.c', '-devices1', ['-DDEVICE_VMPL=1'], 'EPYC-Milan', sev_apic,
   '^PASS', 'sev-snp', ',device-plane=1'],
  ['sev-snp-apic.c', '', [], 'EPYC-Milan', '', 'needs a sev-snp-guest with',
   'sev-snp', ',device-plane=1'],
]

# VMPL supervisor shadow stacks.
sev_sss = ',multi-vmpl=on,vmpl-sss=on'
sev_tests += [
  ['sev-snp-sss.c', '', [], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-sss.c', '', [], 'EPYC-Genoa', '', '^PASS'],
  ['sev-snp-sss.c', '', [], 'EPYC-Venice', sev_sss, '^PASS'],
  ['sev-snp-sss.c', '', [], 'EPYC-Milan', sev_sss, 'as from EPYC-Genoa on'],
  ['sev-snp-sss.c', '-permission', ['-DSSS_BREAK'], 'EPYC-Venice', sev_sss,
   'the VMPL.s permissions do not allow .* never ends'],
]

# Alternate Injection, whose events the software at VMPL0 makes.
sev_alternate = ',multi-vmpl=on,restricted-injection=on,alternate-injection=on'
sev_tests += [
  ['sev-snp-alternate.c', '', [], 'EPYC-Genoa', sev_alternate, '^PASS'],
  ['sev-snp-alternate.c', '', [], 'EPYC-Milan', sev_alternate, '^PASS'],
  ['sev-snp-alternate.c', '', [], 'EPYC-Milan',
   ',multi-vmpl=on,restricted-injection=on',
   '^Alternate Injection is not allowed'],
  ['sev-snp-alternate.c', '', [], 'EPYC-Milan', ',alternate-injection=on',
   'need multi-vmpl=on'],
  ['sev-snp-alternate.c', '-type', ['-DALT_BREAK=1'], 'EPYC-Milan',
   sev_alternate, 'EVENTINJ has a type that cannot be injected'],
  ['sev-snp-alternate.c', '-both', ['-DALT_BREAK=2'], 'EPYC-Milan',
   sev_alternate, 'has Alternate Injection and another way'],
]

# Secure AVIC, which takes a processor that has it.
sev_tests += [
  ['sev-snp-savic.c', '', [], 'EPYC-Venice', ',secure-avic=on', '^PASS'],
  ['sev-snp-savic-level.c', '', [], 'EPYC-Venice', ',secure-avic=on',
   '^PASS'],
  ['sev-snp-savic.c', '', [], 'EPYC-Turin', ',secure-avic=on',
   'needs a processor with Secure AVIC'],
  ['sev-snp-savic.c', '', [], 'EPYC-Turin,+secure-avic', ',secure-avic=on',
   '^PASS'],
]

# VMSAs that VMRUN refuses: how each is spoilt, and what for.
foreach name, how: {
  'svme': ['vmsa[VMSA_EFER]&=~EFER_SVME', 'EFER.SVME'],
  'efer': ['vmsa[VMSA_EFER]|=2', 'reserved bit of EFER'],
  'cr0-high': ['vmsa[VMSA_CR0]|=1ULL<<40', 'CR0.63:32'],
  'cr0-nw': ['vmsa[VMSA_CR0]|=1<<29', 'CR0.NW'],
  'cr4': ['vmsa[VMSA_CR4]|=1ULL<<31', 'reserved bit of CR4'],
  'cr4-pae': ['vmsa[VMSA_CR4]&=~0x20ULL', 'without CR4.PAE'],
  'dr6': ['vmsa[VMSA_DR6]|=1ULL<<32', 'DR6'],
  'dr7': ['vmsa[VMSA_DR7]|=1ULL<<32', 'DR7'],
  'cs': ['sev_vmsa_segment(vmsa,VMSA_CS,24,0xe9b)', 'CS.L and CS.D'],
  'u-cet': ['vmsa[VMSA_U_CET]=0x40', 'U_CET'],
  'xcr0': ['vmsa[VMSA_XCR0]=0', 'XCR0'],
}
  sev_tests += [['sev-snp-vmsa.c', '-' + name, ['-DVMSA_BREAK=' + how[0]],
                 'EPYC-Milan', '',
                 'VMRUN refuses the VMSA .*: .*' + how[1]]]
endforeach

# A host that converts no page by itself, for a guest that does all right and
# for those that do not.
sev_strict = ['^PASS',
              'PVALIDATE as private memory at 0x63000',
              'a write as shared memory',
              'a read as private memory at 0x63000',
              'GHCB to register .* is private',
              'was not registered',
              '^PASS',
              'MSR protocol request 0x1080 .* reserved bits',
              '^PASS',
              'a read as shared memory at 0xfffff000']
foreach n: range(sev_strict.length())
  sev_tests += [['sev-snp-strict.c', '-' + n.to_string(),
                 ['-DSTRICT_CASE=' + n.to_string()],
                 'EPYC-Milan', ',implicit-conversion=off', sev_strict[n]]]
endforeach

# Page state changes, by a hypervisor that does them at once, and by one that
# does not.
sev_tests += [
  ['sev-snp-psc.c', '', ['-DPSC_DEBUG=0'], 'EPYC-Milan', '', '^PASS'],
  ['sev-snp-psc.c', '-debug', ['-DPSC_DEBUG=1'], 'EPYC-Milan',
   ',implicit-conversion=off,page-state-debug=on', '^PASS'],
  ['sev-snp-psc.c', '', [], 'EPYC-Milan', ',page-state-debug=on',
   'page-state-debug=on needs implicit-conversion=off'],
]

# A guest from an IGVM file, with a VMSA in its memory.
sev_wrappers = {}
if igvm.found()
  sev_tests += [
    ['sev-snp-igvm.c', '', [], 'EPYC-Milan', ',multi-vmpl=on', '^PASS'],
    ['sev-snp-igvm.c', '-measure', [], 'EPYC-Milan', '',
     'SNP_LAUNCH_FINISH .*Policy is not allowed'],
  ]
  igvm_guest = find_program('./igvm-guest.py')
  sev_wrappers += {'sev-snp-igvm': [igvm_guest],
                   'sev-snp-igvm-measure': [igvm_guest, '--measure']}
endif

sev_built = []
foreach t: sev_tests
  exe = fs.stem(t[0]) + t[1]
  kind = t.get(6, 'sev-snp')
  machine = t.get(7, '')
  setup = {
    'test_name': '-'.join(exe, t[3] + t[4] + machine, kind).replace(',', '-')
                                                           .replace('=', '-'),
    'qemu_args': sev_args + ['-machine',
                             'q35,confidential-guest-support=sev0' + machine,
                             '-m', t[4].contains('virtual-tom') ? '4G' : '64',
                             '-cpu', t[3], '-object', sev_guests[kind] +
                             ',id=sev0,cbitpos=51,reduced-phys-bits=1' + t[4],
                             '-bios'],
    'wrapper': sev_wrappers.get(exe, []) + [expect_output, t[5]]
  }
  if t[1] != ''
    setup += {'exe_name': exe}
  endif
  if exe not in sev_built
    setup += {'cflags': sev_cflags + t[2]}
    sev_built += exe
  endif
  tests += {t[0]: setup}
endforeach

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
