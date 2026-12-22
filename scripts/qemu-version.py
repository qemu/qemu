#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

from pathlib import Path
import subprocess
import sys


def git_describe(source_dir):
    if not (Path(source_dir) / '.git').exists():
        return ''

    try:
        result = subprocess.run(
            ['git', 'describe', '--match', 'v*', '--dirty'],
            cwd=source_dir, stdout=subprocess.PIPE, text=True, check=False,
        )
    except OSError:
        return ''

    return result.stdout.rstrip('\n')


def main():
    source_dir, pkgversion, version = sys.argv[1:]
    pkgversion = pkgversion or git_describe(source_dir)
    fullversion = version
    if pkgversion:
        fullversion += f' ({pkgversion})'

    print(f'#define QEMU_PKGVERSION "{pkgversion}"')
    print(f'#define QEMU_FULL_VERSION "{fullversion}"')


if __name__ == '__main__':
    main()
