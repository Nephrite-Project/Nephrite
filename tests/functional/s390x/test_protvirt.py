#!/usr/bin/env python3
#
# Boots Linux as a guest of Protected Virtualization, whose Ultravisor TCG
# emulates
#
# SPDX-License-Identifier: GPL-2.0-or-later

import hashlib
import os
import struct
import subprocess
import sys

from qemu_test import Asset, exec_command_and_wait_for_pattern
from qemu_test import skipIfMissingImports
from qemu_test.tuxruntest import TuxRunBaselineTest

PAGE = 4096
KERNEL_START = 0x10000
COMMAND_LINE = 0x10480

# Goes to z/Architecture's 64-bit mode, hands the parameter block over with
# DIAGNOSE 308h, subcode 8, and has the image unpacked by subcode 10. Where
# that fails, a disabled wait ends the guest.
LOADER = bytes.fromhex(
    'a7180001'          #    lhi    %r1,1
    'ae100012'          #    sigp   %r1,%r0,0x12
    '010e'              #    sam64
    'c020000007fb'      #    larl   %r2,.+4086     the next page
    'a7390008'          #    lghi   %r3,8
    '83230308'          #    diag   %r2,%r3,0x308
    'a739000a'          #    lghi   %r3,10
    '83230308'          #    diag   %r2,%r3,0x308
    'c01000000008'      #    larl   %r1,1f
    'b2b21000'          #    lpswe  0(%r1)
    '070707070707'      #    .balign 8
    '0002000180000000'  # 1: .quad  0x0002000180000000, 0
    '0000000000000000')


def pages(data):
    return data + bytes(-len(data) % PAGE)


def coordinates(key):
    numbers = key.public_numbers()
    return numbers.x.to_bytes(80, 'big') + numbers.y.to_bytes(80, 'big')


def secure_image(kernel, command_line, host_key):
    """
    An ELF file with KERNEL encrypted for HOST_KEY in its place in memory, and
    after it what starts it, as genprotimg makes them of a kernel.
    """
    # pylint: disable=import-outside-toplevel
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM

    image = bytearray(pages(kernel[KERNEL_START:]))
    at = COMMAND_LINE - KERNEL_START
    image[at:at + len(command_line) + 1] = command_line.encode() + b'\0'

    image_key = os.urandom(64)
    tweak = int.from_bytes(os.urandom(8), 'big')
    encrypted = b''
    addresses, tweaks = hashlib.sha512(), hashlib.sha512()
    for offset in range(0, len(image), PAGE):
        number = struct.pack('>QQ', tweak, offset)
        xts = Cipher(algorithms.AES(image_key), modes.XTS(number)).encryptor()
        encrypted += xts.update(bytes(image[offset:offset + PAGE]))
        addresses.update(struct.pack('>Q', KERNEL_START + offset))
        tweaks.update(number)

    # The header, whose key is wrapped with one that the host key agrees on
    customer = ec.generate_private_key(ec.SECP521R1())
    exchange = hashlib.sha256(customer.exchange(ec.ECDH(), host_key) +
                              bytes([0, 0, 0, 1])).digest()
    header_key, iv = os.urandom(32), os.urandom(12)
    secret = bytes(32) + image_key + struct.pack('>QQQII', 0x180000000,
                                                 KERNEL_START, 0, 0, 0)
    size = 0x1a0 + 80 + len(secret) + 16
    header = (struct.pack('>8sII12sIQQQQ', b'IBMSecEx', 0x100, size, iv, 0, 1,
                          len(secret), len(image) // PAGE, 0xe0) +
              coordinates(customer.public_key()) +
              hashlib.sha512(encrypted).digest() + addresses.digest() +
              tweaks.digest() +
              hashlib.sha256(coordinates(host_key)).digest() +
              AESGCM(exchange).encrypt(bytes(12), header_key, None))
    header += AESGCM(header_key).encrypt(iv, secret, header)

    loader = KERNEL_START + len(image)
    block = bytearray(PAGE)
    struct.pack_into('>IBxxBIB', block, 0, PAGE, 0, 1, 0xa0 - 8, 5)
    struct.pack_into('>IQQQQQ', block, 0x74, 1, loader + 2 * PAGE,
                     len(header), tweak, KERNEL_START, len(image))
    data = encrypted + pages(LOADER) + bytes(block) + pages(header)

    elf = struct.pack('>4sBBBB8xHHIQQQIHHHHHH', b'\x7fELF', 2, 2, 1, 0, 2, 22,
                      1, loader, 64, 0, 0, 64, 56, 1, 0, 0, 0)
    elf += struct.pack('>IIQQQQQQ', 1, 7, PAGE, KERNEL_START, KERNEL_START,
                       len(data), len(data), PAGE)
    return pages(elf) + data


class ProtectedVirtualizationTest(TuxRunBaselineTest):

    ASSET_KERNEL = Asset(
        'https://storage.tuxboot.com/kernels/20261110/6.18.54/s390/bzImage',
        'b5022f97e243b8ecd51fc7ce4290a15806ecc51a41edbe777fc0fcdda567269e')
    ASSET_ROOTFS = Asset(
        'https://storage.tuxboot.com/buildroot/20260924/s390/rootfs.ext4.zst',
        '5ba18c4d18831c50a0c743990f7bdee1d3b520629d423c55b668d8fbbac9c6f5')

    PROMPT = 'root@tuxtest:~#'

    def host_key(self):
        # pylint: disable=import-outside-toplevel
        from cryptography import x509

        path = self.scratch_file('host-key-document.crt')
        subprocess.run([sys.executable,
                        self.data_file('..', '..', 'scripts',
                                       's390x-emulated-hkd.py'), path],
                       check=True)
        with open(path, 'rb') as file:
            return x509.load_pem_x509_certificate(file.read()).public_key()

    def login(self):
        self.wait_for_console_pattern('tuxtest login:')
        exec_command_and_wait_for_pattern(self, 'root', self.PROMPT)
        exec_command_and_wait_for_pattern(
            self, 'echo protected $(cat /sys/firmware/uv/prot_virt_guest)',
            'protected 1')

    @skipIfMissingImports('cryptography')
    def test_protected(self):
        self.set_machine('s390-ccw-virtio')
        self.require_accelerator('tcg')
        kernel, disk, _, _ = self.fetch_tuxrun_assets(self.ASSET_KERNEL,
                                                      self.ASSET_ROOTFS)
        with open(kernel, 'rb') as file:
            image = secure_image(file.read(), 'root=/dev/vda console=ttysclp0',
                                 self.host_key())
        path = self.scratch_file('image')
        with open(path, 'wb') as file:
            file.write(image)

        self.vm.add_args('-cpu', 'max', '-smp', '2', '-m', '1G',
                         '-object', 's390-pv-guest,id=pv0',
                         '-machine', 'confidential-guest-support=pv0')
        self.prepare_run('tcg', path, disk, 'virtio-blk-ccw', append=False)
        self.vm.launch()
        self.login()

        # A reset unpacks the image again.
        exec_command_and_wait_for_pattern(self, 'reboot',
                                          'Requesting system reboot')
        self.login()
        self.vm.shutdown()


if __name__ == '__main__':
    TuxRunBaselineTest.main()
