#!/usr/bin/env python3
#
# Boots Linux as a secure guest of the Protected Execution Facility, whose
# Ultravisor TCG emulates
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

# The machine's RTAS: mr r4,r3; lis r3,0; ori r3,r3,0xf000; sc 1; blr
RTAS = bytes.fromhex('7c641b783c6000006063f000440000224e800020')


def padded(data, size):
    return data + bytes(-len(data) % size)


def device_tree(nodes):
    """
    A flattened device tree of NODES, whose names have their properties, which
    are bytes, and their subnodes, which are such dictionaries themselves.
    """
    strings = {}

    def node(name, content):
        out = struct.pack('>I', 1) + padded(name.encode() + b'\0', 4)
        for key, value in content.items():
            if isinstance(value, bytes):
                offset = strings.setdefault(
                    key, sum(len(string) + 1 for string in strings))
                out += struct.pack('>III', 3, len(value), offset)
                out += padded(value, 4)
        for key, value in content.items():
            if not isinstance(value, bytes):
                out += node(key, value)
        return out + struct.pack('>I', 2)

    tree = node('', nodes) + struct.pack('>I', 9)
    names = b''.join(string.encode() + b'\0' for string in strings)
    at = 40 + 16
    return struct.pack('>10I', 0xd00dfeed, at + len(tree) + len(names), at,
                       at + len(tree), 40, 17, 16, 0, len(names),
                       len(tree)) + bytes(16) + tree + names


def cpio(files):
    out = b''
    for number, (name, mode, data) in enumerate(files +
                                                [('TRAILER!!!', 0, b'')]):
        name = name.encode() + b'\0'
        fields = [number, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name),
                  0]
        header = '070701' + ''.join(f'{field:08X}' for field in fields)
        out += padded(header.encode() + name, 4) + padded(data, 4)
    return padded(out, 512)


def kernel_image(elf):
    """The one segment that the kernel ELF has to load."""
    offset, = struct.unpack_from('<Q', elf, 32)
    kind, _, start, _, _, size = struct.unpack_from('<IIQQQQ', elf, offset)
    assert kind == 1
    return elf[start:start + size]


def secure_initrd(kernel, command_line, wrapping_key):
    """
    An initrd that brings the ESM blob by which the machine that has
    WRAPPING_KEY checks the guest, as svm-tool makes it.
    """
    # pylint: disable=import-outside-toplevel
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import padding
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM

    initrd = cpio([('dev', 0o40755, b''), ('root', 0o40700, b'')])
    digests = device_tree({
        'compatible': b'ibm,esm\0',
        'digests': {
            'algorithm': b'SHA512\0',
            'rtas': hashlib.sha512(RTAS).digest(),
            'kernel': hashlib.sha512(kernel).digest(),
            'kernel-size': struct.pack('>I', len(kernel)),
            'initrd': hashlib.sha512(initrd).digest(),
            'bootargs': hashlib.sha512(command_line.encode()).digest(),
        },
    })

    key, iv = os.urandom(32), os.urandom(16)
    encrypted = AESGCM(key).encrypt(iv, digests, None)
    oaep = padding.OAEP(padding.MGF1(hashes.SHA256()), hashes.SHA256(), None)
    blob = device_tree({
        'compatible': b'ibm,esm\0',
        'lockboxes': {
            'lockbox-1': {
                'encrypted-symkey': wrapping_key.encrypt(key, oaep),
            },
        },
        'digest': {
            'digests-fdt': {
                'algorithm': b'AES256-GCM\0',
                'iv': iv,
                'mac': encrypted[-16:],
                'ciphertext': encrypted[:-16],
            },
        },
    })
    return cpio([('opt', 0o40755, b''), ('opt/ibm', 0o40755, b''),
                 ('opt/ibm/pef', 0o40755, b''),
                 ('opt/ibm/pef/esmb.fdt', 0o100644, blob)]) + initrd


class ProtectedExecutionTest(TuxRunBaselineTest):

    ASSET_KERNEL = Asset(
        'https://storage.tuxboot.com/buildroot/20241119/ppc64le/vmlinux',
        '21aea1fbc18bf6fa7d8ca4ea48d4940b2c8363c077acd564eb47d769b7495279')
    ASSET_ROOTFS = Asset(
        'https://storage.tuxboot.com/buildroot/20241119/ppc64le/rootfs.ext4.zst',
        '67d36a3f9597b738e8b7359bdf04500f4d9bb82fc35eaa65aa439d888b2392f4')

    # Linux makes its bounce buffers before it knows that it needs them.
    COMMAND_LINE = 'root=/dev/vda console=hvc0 svm=on swiotlb=force'
    PROMPT = 'root@tuxtest:~#'

    def wrapping_key(self):
        # pylint: disable=import-outside-toplevel
        from cryptography.hazmat.primitives import serialization

        path = self.scratch_file('wrapping-key.pem')
        subprocess.run([sys.executable,
                        self.data_file('..', '..', 'scripts',
                                       'ppc-emulated-wrapping-key.py'), path],
                       check=True)
        with open(path, 'rb') as file:
            return serialization.load_pem_public_key(file.read())

    def launch(self, command_line):
        self.set_machine('pseries')
        self.require_accelerator('tcg')
        kernel, disk, _, _ = self.fetch_tuxrun_assets(self.ASSET_KERNEL,
                                                      self.ASSET_ROOTFS)
        with open(kernel, 'rb') as file:
            image = kernel_image(file.read())
        path = self.scratch_file('initrd')
        with open(path, 'wb') as file:
            file.write(secure_initrd(image, self.COMMAND_LINE,
                                     self.wrapping_key()))

        # Linux does not bounce what the virtual SCSI adapter transfers, which
        # is there by default.
        self.vm.add_args('-nodefaults', '-cpu', 'power9', '-smp', '2',
                         '-m', '1G',
                         '-object', 'pef-guest,id=pef0',
                         '-machine', 'confidential-guest-support=pef0',
                         '-initrd', path, '-append', command_line)
        self.prepare_run('tcg', kernel, disk, 'virtio-blk-pci,'
                         'iommu_platform=on,disable-legacy=on', append=False)
        self.vm.launch()

    def login(self):
        self.wait_for_console_pattern('tuxtest login:')
        exec_command_and_wait_for_pattern(self, 'root', self.PROMPT)
        exec_command_and_wait_for_pattern(
            self, 'echo secure $(cat /sys/devices/system/cpu/svm)',
            'secure 1')

    @skipIfMissingImports('cryptography')
    def test_secure(self):
        self.launch(self.COMMAND_LINE)
        self.login()

        # A reset leaves secure mode, and the next boot asks for it again.
        exec_command_and_wait_for_pattern(self, 'reboot',
                                          'Requesting system reboot')
        self.login()
        self.vm.shutdown()

    @skipIfMissingImports('cryptography')
    def test_other_command_line(self):
        self.launch(self.COMMAND_LINE + ' single')
        self.wait_for_console_pattern('from switching to secure mode')
        self.vm.shutdown()


if __name__ == '__main__':
    TuxRunBaselineTest.main()
