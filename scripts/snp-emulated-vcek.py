#!/usr/bin/env python3
#
# The key that signs the SEV-SNP attestation reports of TCG's guests
#
# AMD's Key Distribution Service has the certificate of each processor's
# Versioned Chip Endorsement Key (VCEK), which signs the reports that its
# firmware makes. The one of Nephrite's emulated firmware comes from a
# constant, for anyone to know: its reports prove nothing about a guest, and
# serve to test what asks for them and checks them.
#
# Prints the public key for a report's REPORTED_TCB as PEM, after it checked
# the report's signature with it.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import argparse
import hmac
import sys

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

# As target/i386/tcg/system/snp_fw.c has them.
SECRET = b"Nephrite's emulated AMD chip\0"
P384_ORDER = int('ffffffffffffffffffffffffffffffffffffffffffffffff'
                 'c7634d81f4372ddf581a0db248b0a77aecec196accc52973', 16)

# ATTESTATION_REPORT (SEV-SNP ABI 56860 rev. 1.58, Table 23).
REPORT_SIZE = 0x4a0
REPORTED_TCB = 0x180
SIGNATURE = 0x2a0


def vcek(tcb):
    seed = hmac.digest(SECRET, b'VCEK\0' + tcb, 'sha384')
    number = int.from_bytes(seed, 'big') % P384_ORDER or 1
    return ec.derive_private_key(number, ec.SECP384R1()).public_key()


def main():
    parser = argparse.ArgumentParser(
        description="Prints the public VCEK of Nephrite's emulated SEV-SNP "
                    "firmware for an attestation report.")
    parser.add_argument('report', help='the file with the report')
    args = parser.parse_args()
    with open(args.report, 'rb') as file:
        report = file.read(REPORT_SIZE)
    if len(report) != REPORT_SIZE:
        sys.exit(f'{args.report} is too short for an attestation report')

    key = vcek(report[REPORTED_TCB:REPORTED_TCB + 8])
    r, s = (int.from_bytes(report[SIGNATURE + i:SIGNATURE + i + 72],
                           'little') for i in (0, 72))
    try:
        key.verify(utils.encode_dss_signature(r, s), report[:SIGNATURE],
                   ec.ECDSA(hashes.SHA384()))
    except InvalidSignature:
        sys.exit("Nephrite's emulated firmware did not sign this report")
    sys.stdout.write(key.public_bytes(
        serialization.Encoding.PEM,
        serialization.PublicFormat.SubjectPublicKeyInfo).decode())


if __name__ == '__main__':
    main()
