tests = []

tests += tcg_tests['multiarch-linux-user']['tests']

tests += {
  'denormal.c': {},
  'trap.c': {},
}

if 'nephrite-m68k' in emulators
  tcg_tests += {
    'm68k-linux-user': {
      'cc': 'm68k-linux-gnu-gcc',
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'm68k',
      'gdb_arch': 'm68k',
      'qemu': emulators['nephrite-m68k'],
      'tests': tests,
    }
  }
endif
