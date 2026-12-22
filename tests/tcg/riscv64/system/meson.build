tests = []

# Multi arch tests are not supported
# tests += tcg_tests['multiarch-softmmu']['tests']

link_script = files('../semihost.ld')[0]
cflags = ['-nostdlib',
          '-ffreestanding',
          '-Wa,--noexecstack',
          '-Wl,-T', link_script]
qemu_args = ['-M', 'virt',
             '-display', 'none',
             '-serial', 'stdio',
             '-semihosting',
             '-bios']

setup = {'cflags': cflags, 'qemu_args': qemu_args}

tests += {
  'doubletrap.S': setup + {'plugin_test': {'plugin': 'discons'}},
  'interruptedmemory.S': setup + {'plugin_test': {'plugin': 'discons'}},
  'issue1060.S': setup,
  'test-mepc-masking.S': setup,
  'test-zawrs-stval.S': setup + {'qemu_args': ['-cpu', 'max', qemu_args]},
  'test-crc32.S': setup + {'qemu_args': ['-cpu', 'rv64,xlrbr=true', qemu_args]},
  'test-minstret-ecall.S': setup + {'qemu_args': ['-icount', 'shift=1', qemu_args]},
  'test-minstret-wfi.S': setup + {'qemu_args': ['-icount', 'shift=1', qemu_args]},
  'test-misa-w.S': setup + {'qemu_args': ['-cpu', 'rv64,x-misa-w=true,c=true,v=true', qemu_args]},
  'test-zvabd.S': setup + {'qemu_args': ['-cpu', 'rv64,v=true,vlen=256,x-zvabd=true', qemu_args]},
  'test-vsepc-masking.S': setup + {
    'test_name': 'test-vsepc-masking-c',
    'qemu_args': ['-cpu', 'rv64,h=true,c=true', qemu_args],
  },
}

tests += {
  'test-vsepc-masking.S': {
    'test_name': 'test-vsepc-masking-no-c',
    'qemu_args': ['-cpu', 'rv64,h=true,c=false,zca=false', qemu_args],
  },
}

tests += {
  'test-rv128-mstatus.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'x-rv128', qemu_args],
  }
}

tests += {
  'test-rv128-sstatus.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'x-rv128', qemu_args],
  }
}

tests += {
  'test-vle32ff.S': {
    'cflags': cflags + ['-march=rv64gcv'],
    'qemu_args': ['-cpu', 'rv64,v=true', qemu_args],
  }
}

tests += {
  'test-zicclsm.S': {
    'cflags': cflags + ['-march=rv64gcv_zfh'],
    'qemu_args': ['-cpu', 'rv64,v=true,zfh=true,zicclsm=true', qemu_args],
  }
}
tests += {
  'test-zicclsm.S': {
    'exe_name': 'test-zicclsm-off',
    'cflags': cflags + ['-march=rv64gcv_zfh', '-DZICCLSM_DISABLED'],
    'qemu_args': ['-cpu', 'rv64,v=true,zfh=true,zicclsm=false', qemu_args],
  }
}

tests += {
  'test-sdext-sigill.S': {
    'cflags': cflags + ['-march=rv64gcv'],
    'qemu_args': ['-cpu', 'rv64,sdtrig=true,sdext=true', qemu_args],
  }
}

tests += {
  'test-xsfvqmacc.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'rv64,v=true,vlen=256,xsfvqmaccdod=true,xsfvqmaccqoq=true', qemu_args],
  }
}

tests += {
  'test-zicfilp-smrnmi.S': setup + {
    # Keep .org 0x100 at the configured RNMI exception vector.
    'cflags': cflags + ['-Wl,--build-id=none'],
    'qemu_args': [
      '-cpu', 'rv64,zicsr=true,zicfilp=true,smrnmi=true',
      '-global', 'rv64-riscv-cpu.rnmi-exception-vector=0x80000100',
      qemu_args,
    ],
  },
}

tests += {
  'test-hideleg.S': {
    'cflags': cflags,
    'qemu_args': ['-machine', 'virt,aia=aplic-imsic,aia-guests=7',
                  '-cpu', 'max', qemu_args],
  }
}

tests += {
  'test-pmpcfg-rw-reserved.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  }
}

tests += {
  'test-uxl-sxl.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-amocas-x0.S': {
    'cflags': cflags + ['-march=rv64gc'],
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hvip-read.S': {
    'cflags': cflags + ['-march=rv64gcv'],
    'qemu_args': ['-cpu', 'max,smpmpmt=false,pmu-mask=0xfffffff8,smdbltrp=true,ssdbltrp=true', qemu_args],
  },

  'test-hedeleg-write.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hgatp-rw.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hvip-vstip.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-zicbo-umode.S': {
   'cflags': cflags + ['-march=rv64gcv_zicbom_zicboz'],
    'qemu_args': ['-cpu', 'rv64,s=off,h=off,zicbom=on,zicboz=on', qemu_args],
  },

  'test-menvcfg-cbie.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-mstatus-mnstatus-mpp.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max,smpmpmt=false,smdbltrp=true,ssdbltrp=true,smrnmi=true', qemu_args],
  },

  'test-misa-G.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-mseccfg-pmm-clear.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-mseccfg-pmm-reserved.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-htinst-w.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hstatus-wpri.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-pmpaddr-reserved.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-htval-zero-access-fault.S': {
    'cflags': cflags + ['-march=rv64gcvh'],
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hstatus-gva-ebreak.S': {
    'cflags': cflags + ['-march=rv64gcvh'],
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-mstatus-gva-hlv.S': {
    'cflags': cflags + ['-march=rv64gcvh'],
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-mstatus-gva-illegal.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hs-csrs-vs-trap.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-hlv-henvcfg-adue.S': {
    'cflags': cflags + ['-march=rv64gcvh'],
    'qemu_args': ['-cpu', 'max', qemu_args],
  },

  'test-fli.S': {
    'cflags': cflags + ['-march=rv64gc_zicsr_zfhmin'],
    'qemu_args': ['-cpu', 'rv64,v=true,zfa=true,zvfh=true,zfh=false', qemu_args],
  },

  'test-sc-w-traps.S': {
    'cflags': cflags,
    'qemu_args': ['-cpu', 'max', qemu_args],
  },
}

if 'qemu-system-riscv64' in emulators
  tcg_tests += {
    'riscv64-softmmu': {
      'cc': 'riscv64-linux-gnu-gcc',
      'cc_alt': ['riscv64-redhat-linux-gnu-gcc', 'riscv64-elf-gcc'],
      'cc_dockerfile': 'debian-all-test-cross',
      'folder': 'riscv64',
      'gdb_arch': 'riscv64',
      'qemu': emulators['qemu-system-riscv64'],
      'tests': tests,
    }
  }
endif
