#!/usr/bin/env python3
#
# igvm-guest.py [--measure] COMMAND... -bios IMAGE runs the command with an IGVM
# file in the place of the firmware: the bare SEV-SNP guest's 64 KiB image, the
# pages that its metadata asks for, and a VMSA in the guest's memory for the
# first vCPU, which starts at the reset vector. A reset launches it again, even
# where the command has -no-reboot.
#
# With --measure, the guest object has an ID block with the measurement that the
# launch is to have, by the order of the file, and a policy that no guest has,
# which the firmware looks at next (SEV Secure Nested Paging Firmware ABI, 56860
# rev. 1.60, 8.19): where the measurement is right, the launch fails for the
# policy.
#
# The format is that of https://github.com/microsoft/igvm, igvm_defs/src/lib.rs.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import base64
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import zlib

PAGE = 4096
IMAGE_SIZE = 64 * 1024
# sev-lib.h has these, too.
VMSA_GPA = 0x10000
RAM = range(0x20000, 0x60000, PAGE)
SECRETS_GPA = 0x60000
CPUID_GPA = 0x61000

IGVM_MAGIC = 0x4D564749
FIXED_HEADER = struct.Struct('<6I')
SUPPORTED_PLATFORM = 0x1
PLATFORM_SEV_SNP = 2
PAGE_DATA = 0x302
PAGE_NORMAL = 0
PAGE_SECRETS = 1
PAGE_CPUID = 2
VP_CONTEXT = 0x304
MASK = 1

# PAGE_TYPE of SNP_LAUNCH_UPDATE (56860 rev. 1.60, Table 74).
PAGE_TYPES = {(PAGE_DATA, PAGE_NORMAL): 1, (PAGE_DATA, PAGE_SECRETS): 5,
              (PAGE_DATA, PAGE_CPUID): 6, (VP_CONTEXT, 0): 2}


def reset_vmsa():
    """The registers after a reset, by AMD64 APM Volume 2, Table B-4."""
    vmsa = bytearray(PAGE)

    def segment(offset, selector, attrib, base=0):
        struct.pack_into('<HHIQ', vmsa, offset, selector, attrib, 0xffff, base)

    def quad(offset, val):
        struct.pack_into('<Q', vmsa, offset, val)

    for offset in (0x000, 0x020, 0x030, 0x040, 0x050):
        segment(offset, 0, 0x93)
    segment(0x010, 0xf000, 0x9b, 0xffff0000)
    segment(0x060, 0, 0)        # GDTR
    segment(0x070, 0, 0x82)     # LDTR
    segment(0x080, 0, 0)        # IDTR
    segment(0x090, 0, 0x8b)     # TR
    quad(0x0d0, 0x1000)         # EFER.SVME
    quad(0x148, 0x40)           # CR4.MCE
    quad(0x158, 0x10)           # CR0.ET
    quad(0x160, 0x400)          # DR7
    quad(0x168, 0xffff0ff0)     # DR6
    quad(0x170, 2)              # RFLAGS
    quad(0x178, 0xfff0)         # RIP
    quad(0x268, 0x0007040600070406)     # G_PAT
    quad(0x3b0, 1 | 1 << 5)     # SEV_FEATURES: SNPActive and DebugSwap
    quad(0x3e8, 1)              # XCR0
    struct.pack_into('<I', vmsa, 0x408, 0x1f80)     # MXCSR
    struct.pack_into('<H', vmsa, 0x410, 0x37f)      # the x87 control word
    return bytes(vmsa)


def make_directives(image):
    """What the launch adds to the guest: the VMSA is amid other pages."""
    assert len(image) == IMAGE_SIZE
    pages = [(PAGE_DATA, (4 << 30) - IMAGE_SIZE + offset, PAGE_NORMAL,
              image[offset:offset + PAGE])
             for offset in range(0, IMAGE_SIZE, PAGE)]
    return ([(PAGE_DATA, gpa, PAGE_NORMAL, None) for gpa in RAM] +
            [(PAGE_DATA, SECRETS_GPA, PAGE_SECRETS, None),
             (PAGE_DATA, CPUID_GPA, PAGE_CPUID, None)] +
            pages[:8] + [(VP_CONTEXT, VMSA_GPA, 0, reset_vmsa())] + pages[8:])


def measure(directives):
    """The launch digest, by PAGE_INFO (56860 rev. 1.60, 8.18.2, Table 76)."""
    digest = bytes(48)
    for kind, gpa, page_type, page in directives:
        contents = bytes(48)
        if page_type == PAGE_NORMAL:
            contents = hashlib.sha384(page or bytes(PAGE)).digest()
        info = digest + contents + struct.pack(
            '<HBBIQ', 112, PAGE_TYPES[kind, page_type], 0, 0, gpa)
        digest = hashlib.sha384(info).digest()
    return digest


def igvm_file(directives):
    platform = struct.pack('<IBBHQ', MASK, 0, PLATFORM_SEV_SNP, 1, 0)
    # Each has a header of 8 bytes, and takes 24 bytes.
    size = 8 + len(platform) + 32 * len(directives)
    headers = struct.pack('<II', SUPPORTED_PLATFORM, len(platform)) + platform
    data = b''
    for kind, gpa, page_type, page in directives:
        where = 0
        if page is not None:
            where = FIXED_HEADER.size + size + len(data)
            data += page
        if kind == PAGE_DATA:
            headers += struct.pack('<IIQIIIHH', kind, 24, gpa, MASK, where, 0,
                                   page_type, 0)
        else:
            headers += struct.pack('<IIQIIHHI', kind, 20, gpa, MASK, where, 0,
                                   0, 0)
    assert len(headers) == size

    def fixed(checksum):
        return FIXED_HEADER.pack(IGVM_MAGIC, 1, FIXED_HEADER.size, size,
                                 FIXED_HEADER.size + size + len(data), checksum)

    return fixed(zlib.crc32(fixed(0) + headers)) + headers + data


def id_block(digest):
    """The options for an ID block, version 1 with policy 0, and its keys."""
    block = digest + bytes(32) + struct.pack('<IIQ', 1, 0, 0)
    auth = struct.pack('<II', 1, 0) + bytes(PAGE - 8)
    return (f',id-block={base64.b64encode(block).decode()}'
            f',id-auth={base64.b64encode(auth).decode()}')


def main():
    *command, option, path = sys.argv[1:]
    assert option == '-bios'
    with open(path, 'rb') as f:
        directives = make_directives(f.read())
    if command[0] == '--measure':
        command = [arg + id_block(measure(directives))
                   if arg.startswith('sev-snp-guest,') else arg
                   for arg in command[1:]]
    contents = igvm_file(directives)
    with tempfile.TemporaryDirectory() as directory:
        name = os.path.join(directory, 'guest.igvm')
        with open(name, 'wb') as f:
            f.write(contents)
        command += ['-object', f'igvm-cfg,id=igvm0,file={name}',
                    '-machine', 'igvm-cfg=igvm0', '-action', 'reboot=reset']
        return subprocess.run(command, check=False).returncode


if __name__ == '__main__':
    sys.exit(main())
