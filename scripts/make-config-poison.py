#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later

import sys


# These config switches are handled separately.
EXCLUDED = {
    'CONFIG_TCG',
    'CONFIG_USER_ONLY',
    'CONFIG_SOFTMMU',
    'TARGET_NOT_USING_LEGACY_LDST_PHYS_API',
    'TARGET_NOT_USING_LEGACY_NATIVE_ENDIAN_API',
}


def main():
    define = '#define '
    identifiers = set()
    for filename in sys.argv[1:]:
        with open(filename, 'r', encoding='utf-8') as header:
            for line in header:
                if line.startswith(define):
                    definition = line.split()[1]
                    if definition not in EXCLUDED:
                        identifiers.add(definition)

    for identifier in sorted(identifiers):
        print(f'#pragma GCC poison {identifier}')


if __name__ == '__main__':
    main()
