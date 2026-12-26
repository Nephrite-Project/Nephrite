#!/usr/bin/env python3
#
# Boots Linux as a Realm of Arm's Confidential Compute Architecture that TCG
# emulates
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import Asset, exec_command_and_wait_for_pattern
from qemu_test.tuxruntest import TuxRunBaselineTest


class RealmTest(TuxRunBaselineTest):

    ASSET_KERNEL = Asset(
        'https://storage.tuxboot.com/kernels/20261110/6.18.54/arm64/Image.gz',
        'e297f12682af7e88735a0aae38e6fbd137192b516ab5f0fc1a81c4bcc3992e80')
    ASSET_ROOTFS = Asset(
        'https://storage.tuxboot.com/buildroot/20260924/arm64/rootfs.ext4.zst',
        '4ab8cec9d1e17dbb1abdf2ae1939ad4f9d0dc2466230f6a119a7c1845cdef0b1')

    PROMPT = 'root@tuxtest:~#'

    def login(self):
        self.wait_for_console_pattern('Using RSI version 1.0')
        self.wait_for_console_pattern('tuxtest login:')
        exec_command_and_wait_for_pattern(self, 'root', self.PROMPT)

    def test_realm(self):
        self.set_machine('virt')
        self.require_accelerator('tcg')
        self.console = 'ttyAMA0'
        kernel, disk, _, _ = self.fetch_tuxrun_assets(self.ASSET_KERNEL,
                                                      self.ASSET_ROOTFS)

        self.vm.add_args('-cpu', 'max', '-smp', '2', '-m', '2G',
                         '-object', 'rme-guest,id=realm0',
                         '-machine', 'confidential-guest-support=realm0')
        self.prepare_run('tcg,thread=multi', kernel, disk,
                         'virtio-blk-pci,iommu_platform=on,disable-legacy=on')
        self.vm.launch()
        self.login()
        exec_command_and_wait_for_pattern(self, 'nproc', '2')
        # edk2 refuses to go on where the device tree has flash.
        exec_command_and_wait_for_pattern(
            self, 'ls -d /proc/device-tree/flash@*',
            'No such file or directory')

        # A reset makes a new Realm.
        exec_command_and_wait_for_pattern(self, 'reboot',
                                          'reboot: Restarting system')
        self.login()
        self.vm.shutdown()


if __name__ == '__main__':
    TuxRunBaselineTest.main()
