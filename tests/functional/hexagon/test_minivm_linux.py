#!/usr/bin/env python3
#
# Boot Linux on the QCS6490 CDSP machine with minivm as the firmware
#
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import os

from qemu_test import LinuxKernelTest, Asset
from qemu_test import exec_command_and_wait_for_pattern
from qemu_test import wait_for_console_pattern


class MiniVMLinuxTest(LinuxKernelTest):
    REPO = 'https://artifacts.codelinaro.org/artifactory' \
           '/codelinaro-toolchain-for-hexagon/23.1.2'
    ASSET_KERNEL = \
        Asset(f'{REPO}/qcs6490-cdsp/vmlinux',
              '1908e9c684df4eb44d700c4096e1b2f73af6652a874e377cd8c6af0f5760d66a')
    ASSET_INITRD = \
        Asset(f'{REPO}/qcs6490-cdsp/initrd',
              '2b958945b38db54145051f76b886f42dd5dee70db399f6222ccc54808d6bdd6b')

    def test_qcs6490_cdsp_minivm_linux(self):
        self.set_machine('qcs6490-cdsp')

        kernel_path = self.ASSET_KERNEL.fetch()
        initrd_path = self.ASSET_INITRD.fetch()
        self.vm.set_console()
        os.environ['ASAN_OPTIONS'] = ':'.join(filter(None, [
            os.environ.get('ASAN_OPTIONS'),
            'detect_stack_use_after_return=0']))

        # minivm takes the place of the H2 loadlinux firmware and hands the
        # machine's device tree on to the kernel it loads from -kernel.
        self.vm.add_args(
            '-bios', 'hexagon_minivm_qcs6490_cdsp',
            '-kernel', kernel_path,
            '-initrd', initrd_path,
            '-append', 'console=ttyAMA0 mem=240M lpj=89124080 rdinit=/init',
        )
        self.vm.launch()

        wait_for_console_pattern(self, 'Please press Enter to activate this '
                                 'console.', failure_message='Kernel panic')
        exec_command_and_wait_for_pattern(self, '', '# ')

        # All six hardware threads are Linux CPUs
        exec_command_and_wait_for_pattern(self, 'nproc', '6')
        exec_command_and_wait_for_pattern(self, 'uname -m', 'hexagon')

        exec_command_and_wait_for_pattern(self, 'poweroff',
                                          'Requesting system poweroff')
        self.vm.wait()
        self.assertEqual(self.vm.exitcode(), 0)


if __name__ == '__main__':
    LinuxKernelTest.main()
