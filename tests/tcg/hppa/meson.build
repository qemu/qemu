tests = []

tests += tcg_tests['multiarch-linux-user']['tests']

tests += {
  'prefetch.c': {'qemu_args': ['-cpu', 'pa-8700']},
  'stby.c': {'cflags': ['-pthread']},
}

if 'qemu-hppa' in emulators
  tcg_tests += {
    'hppa-linux-user': {
      'cc': 'hppa-linux-gnu-gcc',
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'hppa',
      'gdb_arch': 'hppa',
      'qemu': emulators['qemu-hppa'],
      'tests': tests,
    }
  }
endif
