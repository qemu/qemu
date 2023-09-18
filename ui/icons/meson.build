icon_sizes = [16, 24, 32, 48, 64, 128, 256, 512]
args = [sh, meson.current_source_dir() / 'regenerate.sh']

foreach s: icon_sizes
  args += s.to_string()
  s = '@0@x@0@'.format(s.to_string())
  install_data('qemu_@0@.png'.format(s),
               rename: 'qemu.png',
               install_dir: qemu_icondir / 'hicolor' / s / 'apps')
endforeach
run_target('regenerate-icons', command: args)

install_data('qemu_32x32.bmp',
             rename: 'qemu.bmp',
             install_dir: qemu_icondir / 'hicolor' / '32x32' / 'apps')

install_data('qemu.svg',
             install_dir: qemu_icondir / 'hicolor' / 'scalable' / 'apps')
