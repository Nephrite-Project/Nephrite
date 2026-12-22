#!/usr/bin/env python3
#
# A TDX Quote Generation Service for the TDs that TCG runs
#
# A TD asks its host for a quote, a TDREPORT signed so that others can check
# it, which Intel's service has an SGX enclave make. This one stands in for
# it where the TDREPORT is of Nephrite's emulated TDX module: it answers on a
# UNIX socket, which the tdx-guest object's quote-generation-socket names.
#
# The quotes have version 4 of the format that Intel's TDX DCAP Quoting
# Library API, rev. 0.9, A.3, defines, and their certificates the form of
# Intel's SGX PCK Certificate and CRL Specification 1.4. The keys come from a
# constant, for anyone to know: a quote shows that a TD's software can get
# and check one, and proves nothing about the TD. The certificates say so,
# and chain to a root that no verifier trusts unless it is told to
# (--print-root).
#
# SPDX-License-Identifier: GPL-2.0-or-later

import argparse
import datetime
import hashlib
import hmac
import os
import socketserver
import struct
import sys

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, utils

# As target/i386/tcg/system/tdx_module.c has the TDREPORT's MAC.
REPORT_KEY = b"Nephrite's emulated TDX platform\0"
SECRET = b"Nephrite's emulated SGX platform"

QGS_VERSION = (1, 1)
GET_QUOTE_REQ = 0
GET_QUOTE_RESP = 1
QGS_ERROR_UNEXPECTED = 0x12001
QGS_ERROR_REPORT = 0x12003

REPORT_SIZE = 1024
P256_ORDER = \
    0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
SGX_OID = '1.2.840.113741.1.13.1'


def derive(label):
    return hmac.digest(SECRET, label.encode(), 'sha256')


def private_key(label):
    number = int.from_bytes(derive(label), 'big') % (P256_ORDER - 1) + 1
    return ec.derive_private_key(number, ec.SECP256R1())


def raw_public(key):
    n = key.public_key().public_numbers()
    return n.x.to_bytes(32, 'big') + n.y.to_bytes(32, 'big')


def raw_sign(key, data):
    r, s = utils.decode_dss_signature(key.sign(data,
                                               ec.ECDSA(hashes.SHA256())))
    return r.to_bytes(32, 'big') + s.to_bytes(32, 'big')


def der(tag, *contents):
    data = b''.join(contents)
    if len(data) < 128:
        return bytes([tag, len(data)]) + data
    size = len(data).to_bytes((len(data).bit_length() + 7) // 8, 'big')
    return bytes([tag, 0x80 | len(size)]) + size + data


def der_oid(suffix=''):
    arcs = [int(a) for a in (SGX_OID + suffix).split('.')]
    out = bytes([arcs[0] * 40 + arcs[1]])
    for arc in arcs[2:]:
        part = bytes([arc & 0x7f])
        while arc := arc >> 7:
            part = bytes([0x80 | (arc & 0x7f)]) + part
        out += part
    return der(6, out)


def der_entry(suffix, value):
    return der(0x30, der_oid(suffix), value)


def sgx_extension():
    """The PCK certificate's own extension: what platform it is for."""
    zero = der(2, b'\0')
    tcb = [der_entry(f'.2.{i}', zero) for i in range(1, 18)]
    tcb.append(der_entry('.2.18', der(4, bytes(16))))
    return der(0x30,
               der_entry('.1', der(4, derive('PPID')[:16])),
               der_entry('.2', der(0x30, *tcb)),
               der_entry('.3', der(4, bytes(2))),
               der_entry('.4', der(4, bytes(6))),
               der_entry('.5', der(10, b'\0')))


def certificate(label, key, issuer_label, issuer_key, path_length=None):
    def name(cn):
        return x509.Name([
            x509.NameAttribute(x509.NameOID.COMMON_NAME,
                               'Nephrite Emulated SGX ' + cn),
            x509.NameAttribute(x509.NameOID.ORGANIZATION_NAME,
                               'Nephrite, for testing only'),
        ])

    ca = path_length is not None
    builder = (
        x509.CertificateBuilder()
        .subject_name(name(label))
        .issuer_name(name(issuer_label))
        .public_key(key.public_key())
        .serial_number(int.from_bytes(derive('serial ' + label)[:19], 'big'))
        .not_valid_before(datetime.datetime(2026, 1, 1))
        .not_valid_after(datetime.datetime(2049, 12, 31, 23, 59, 59))
        .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(
            issuer_key.public_key()), critical=False)
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(
            key.public_key()), critical=False)
        .add_extension(x509.KeyUsage(
            digital_signature=not ca, content_commitment=not ca,
            key_encipherment=False, data_encipherment=False,
            key_agreement=False, key_cert_sign=ca, crl_sign=ca,
            encipher_only=False, decipher_only=False), critical=True)
        .add_extension(x509.BasicConstraints(ca, path_length),
                       critical=True))
    if not ca:
        builder = builder.add_extension(x509.UnrecognizedExtension(
            x509.ObjectIdentifier(SGX_OID), sgx_extension()), critical=False)
    return (builder.sign(issuer_key, hashes.SHA256())
            .public_bytes(serialization.Encoding.PEM))


class Platform:
    def __init__(self):
        root_key = private_key('Root CA')
        ca_key = private_key('PCK Processor CA')
        self.pck = private_key('PCK')
        self.attestation = private_key('attestation key')
        self.root = certificate('Root CA', root_key, 'Root CA', root_key, 1)
        self.chain = (
            certificate('PCK Certificate', self.pck, 'PCK Processor CA',
                        ca_key) +
            certificate('PCK Processor CA', ca_key, 'Root CA', root_key, 0) +
            self.root)

    def quote(self, report):
        """The quote for a TDREPORT, or None where the module made none."""
        mac = hmac.digest(REPORT_KEY, report[:0xe0], 'sha256')
        if len(report) != REPORT_SIZE or \
           not hmac.compare_digest(mac, report[0xe0:0x100]):
            return None

        # REPORTMACSTRUCT, TEE_TCB_INFO, and TDINFO_STRUCT.
        tcb, td = report[0x100:0x200], report[0x200:]
        header = struct.pack('<HHIHH', 4, 2, 0x81, 0, 0)
        header += bytes.fromhex('939a7233f79c4ca9940a0db3957f0607')
        header += derive('platform')[:16] + bytes(4)
        body = tcb[8:24]                    # TEE_TCB_SVN
        body += tcb[0x18:0x78]              # MRSEAM and MRSIGNERSEAM
        body += tcb[0x78:0x80]              # SEAMATTRIBUTES
        body += td[:0x190]                  # ATTRIBUTES to RTMR3
        body += report[0x80:0xc0]           # REPORTDATA
        assert len(header) == 48 and len(body) == 584

        key = raw_public(self.attestation)
        auth = bytes(32)
        qe_report = bytes(48)               # CPUSVN to reserved
        qe_report += struct.pack('<QQ', 0x5, 0x3)
        qe_report += derive('MRENCLAVE') + bytes(32)
        qe_report += derive('MRSIGNER') + bytes(96)
        qe_report += struct.pack('<HH', 2, 0) + bytes(60)
        qe_report += hashlib.sha256(key + auth).digest() + bytes(32)
        assert len(qe_report) == 384

        certification = qe_report + raw_sign(self.pck, qe_report)
        certification += struct.pack('<H', len(auth)) + auth
        certification += struct.pack('<HI', 5, len(self.chain)) + self.chain
        signature = raw_sign(self.attestation, header + body) + key
        signature += struct.pack('<HI', 6, len(certification)) + certification
        return (header + body + struct.pack('<I', len(signature)) +
                signature)


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        size = self.rfile.read(4)
        if len(size) != 4:
            return
        message = self.rfile.read(int.from_bytes(size, 'big'))
        error, quote = QGS_ERROR_UNEXPECTED, b''
        if len(message) >= 24:
            major, _, kind, _, _, report_size, _ = \
                struct.unpack_from('<HHIIIII', message)
            if major == QGS_VERSION[0] and kind == GET_QUOTE_REQ:
                quote = self.server.platform.quote(
                    message[24:24 + report_size])
                error = 0 if quote else QGS_ERROR_REPORT
        quote = quote or b''
        reply = struct.pack('<HHIIIII', *QGS_VERSION, GET_QUOTE_RESP,
                            24 + len(quote), error, 0, len(quote)) + quote
        self.wfile.write(len(reply).to_bytes(4, 'big') + reply)
        print('a quote of', len(quote), 'bytes' if quote else
              f'bytes: error {error:#x}', flush=True)


def main():
    parser = argparse.ArgumentParser(
        description='Makes quotes for the TDs that Nephrite emulates.')
    parser.add_argument('--print-root', action='store_true',
                        help='print the root certificate, and end')
    parser.add_argument('socket', nargs='?',
                        help='the UNIX socket to answer on')
    args = parser.parse_args()
    platform = Platform()
    if args.print_root:
        sys.stdout.write(platform.root.decode())
        return
    if not args.socket:
        parser.error('no socket given')
    if os.path.exists(args.socket):
        os.unlink(args.socket)
    with socketserver.UnixStreamServer(args.socket, Handler) as server:
        server.platform = platform
        server.serve_forever()


if __name__ == '__main__':
    main()
