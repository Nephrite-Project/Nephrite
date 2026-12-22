tests = []

tests += tcg_tests['multiarch-linux-user']['tests']

tests += {
  'test-addv.c': {},
  'test-macl.c': {},
  'test-macw.c': {},
  'test-subv.c': {},
}

if 'nephrite-sh4' in emulators
  tcg_tests += {
    'sh4-linux-user': {
      'cc': 'sh4-linux-gnu-gcc',
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'sh4',
      'gdb_arch': 'sh4',
      'qemu': emulators['nephrite-sh4'],
      'tests': tests,
    }
  }
endif
