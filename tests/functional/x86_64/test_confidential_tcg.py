#!/usr/bin/env python3
#
# Boots Linux as each kind of confidential guest that TCG emulates
#
# SPDX-License-Identifier: GPL-2.0-or-later

from qemu_test import QemuSystemTest, Asset, exec_command_and_wait_for_pattern
from qemu_test import wait_for_console_pattern


class ConfidentialGuest(QemuSystemTest):

    # The same as test_rebuild_vmfd.py's.
    ASSET_UKI = Asset('https://gitlab.com/anisinha/misc-artifacts/'
                      '-/raw/main/uki.x86-64.efi?ref_type=heads',
                      'e0f806bd1fa24111312e1fe849d2ee69808d4343930a5'
                      'dc8c1688da17c65f576')

    PROMPT = 'bash-5.1#'

    # Linux looks for an MP table where the EBDA's address in the BIOS data
    # area points, which nothing wrote: with garbage there, that is a VGA's
    # memory at times, and SEV-ES guests need some to be there.
    VGA = 'std'

    def firmware(self):
        """The OVMF that comes with the emulator, with a blank variable store
        before it, as one image for -bios: TDs and SEV-SNP guests cannot have
        it in flash."""
        code = self.build_file('pc-bios', 'edk2-x86_64-code.fd')
        with open(code, 'rb') as file:
            data = file.read()
        path = self.scratch_file('OVMF.fd')
        with open(path, 'wb') as file:
            file.write(b'\xff' * (4 * 1024 * 1024 - len(data)) + data)
        return path

    def boot(self, cpu, guest, active, vga='none', memory='2G'):
        self.require_accelerator('tcg')
        self.set_machine('q35')
        self.vm.set_console()
        self.vm.add_args('-accel', 'tcg,thread=multi', '-smp', '2',
                         '-m', memory, '-cpu', cpu, '-nographic', '-nodefaults',
                         '-object', f'{guest},id=cgs0',
                         '-machine', 'confidential-guest-support=cgs0',
                         '-vga', vga, '-bios', self.firmware(),
                         '-kernel', self.ASSET_UKI.fetch())
        self.vm.launch()
        wait_for_console_pattern(self, self.PROMPT)
        exec_command_and_wait_for_pattern(
            self, 'dmesg | grep "Memory Encryption"', active)
        exec_command_and_wait_for_pattern(self, 'nproc', '2')

        # A reset launches a new guest.
        exec_command_and_wait_for_pattern(self, '/usr/sbin/reboot -f',
                                          'reboot: machine restart')
        wait_for_console_pattern(self, self.PROMPT)
        self.vm.shutdown()

    def test_sev(self):
        self.boot('EPYC-Milan',
                  'sev-guest,cbitpos=51,reduced-phys-bits=1,policy=0x1',
                  'active: AMD SEV', self.VGA)

    def test_sev_es(self):
        self.boot('EPYC-Milan',
                  'sev-guest,cbitpos=51,reduced-phys-bits=1,policy=0x5',
                  'active: AMD SEV SEV-ES', self.VGA)

    def test_sev_snp(self):
        self.boot('EPYC-Milan',
                  'sev-snp-guest,cbitpos=51,reduced-phys-bits=1',
                  'active: AMD SEV SEV-ES SEV-SNP')

    def test_sev_snp_venice(self):
        """The newest processor there is, with RMPQUERY and FRED. This kernel's
        #VC handler at times fails to walk 5-level page tables."""
        self.boot('EPYC-Venice,-la57',
                  'sev-snp-guest,cbitpos=51,reduced-phys-bits=1',
                  'active: AMD SEV SEV-ES SEV-SNP')

    def test_sev_snp_high_memory(self):
        """Linux validates memory above 4 GiB before it has mapped it: the
        page faults of PVALIDATE have it do so."""
        self.boot('EPYC-Milan',
                  'sev-snp-guest,cbitpos=51,reduced-phys-bits=1',
                  'active: AMD SEV SEV-ES SEV-SNP', memory='6G')

    def test_tdx(self):
        self.boot('SapphireRapids', 'tdx-guest', 'active: Intel TDX')

    def test_tdx_52_bits(self):
        """On a processor with physical addresses of 52 bits, the shared bit
        is bit 51."""
        self.boot('SapphireRapids,phys-bits=52', 'tdx-guest',
                  'active: Intel TDX')

    def test_tdx_strict_host(self):
        """The host converts no page by itself, and maps private memory by
        2 MiB: Linux asks for every conversion that it needs."""
        self.boot('SapphireRapids',
                  'tdx-guest,implicit-conversion=off,huge-pages=on',
                  'active: Intel TDX')


if __name__ == '__main__':
    QemuSystemTest.main()
