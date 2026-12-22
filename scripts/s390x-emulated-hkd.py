#!/usr/bin/env python3
#
# Writes the host key document of the IBM Z machine that Nephrite emulates
# under TCG, which genprotimg, pvimg, pvattest, and pvsecret encrypt images and
# requests for. Nothing that is encrypted for it is secret: the host key comes
# from a constant that is the same everywhere.
#
# The tools need --no-verify, as no certificate authority signed the document.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import argparse
import datetime
import hashlib
import hmac

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

PLATFORM = b"Nephrite's emulated IBM Z"


def host_key():
    """The same as uv_host_key_init() in target/s390x/tcg/uv.c."""
    digest = hmac.new(PLATFORM, b'Host Key', hashlib.sha512).digest()
    return ec.derive_private_key(int.from_bytes(digest, 'big'),
                                 ec.SECP521R1())


def host_key_document(key):
    name = x509.Name([
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, 'Nephrite'),
        x509.NameAttribute(NameOID.COMMON_NAME,
                           'Emulated IBM Z, not for real secrets'),
    ])
    now = datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc)
    return (x509.CertificateBuilder()
            .subject_name(name)
            .issuer_name(name)
            .public_key(key.public_key())
            .serial_number(1)
            .not_valid_before(now)
            .not_valid_after(now.replace(year=2126))
            .sign(key, hashes.SHA512()))


def main():
    parser = argparse.ArgumentParser(
        description='Writes the host key document of emulated IBM Z machines.')
    parser.add_argument('output', nargs='?', default='host-key-document.crt',
                        help='the certificate to write (default: %(default)s)')
    args = parser.parse_args()

    document = host_key_document(host_key())
    with open(args.output, 'wb') as file:
        file.write(document.public_bytes(serialization.Encoding.PEM))


if __name__ == '__main__':
    main()
