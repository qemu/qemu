#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import sys


def hxtoh(source):
    in_rst = False
    seen_name = False

    for line in source:
        if line.startswith('HXCOMM'):
            continue
        if line.startswith('SRST'):
            if in_rst:
                raise SystemExit('Error: SRST inside another RST')
            seen_name = False
            in_rst = True
            continue
        if line.startswith('ERST'):
            if not in_rst:
                raise SystemExit('Error: ERST already outside RST')
            in_rst = False
            continue

        # HMP entries need an intervening documentation block.
        if line.lstrip().startswith('.name'):
            if seen_name:
                raise SystemExit(
                    'Error: Seen another .name, maybe missing docs?'
                )
            seen_name = True
        if not in_rst:
            print(line, end='')


def main():
    if len(sys.argv) < 3:
        print(f'Usage: {sys.argv[0]} -h FILE', file=sys.stderr)
        return 2

    if sys.argv[1] != '-h':
        return 1

    with open(sys.argv[2], 'r', encoding='utf-8') as source:
        hxtoh(source)
    return 0


if __name__ == '__main__':
    sys.exit(main())
