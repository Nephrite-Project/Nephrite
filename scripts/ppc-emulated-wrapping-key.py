#!/usr/bin/env python3
#
# Writes the public wrapping key of the POWER machine that Nephrite emulates
# under TCG, which svm-tool authorizes ESM blobs for ("svm-tool esm
# authorize"). Nothing that is encrypted for it is secret: the private key is
# in hw/ppc/spapr_pef.c, the same everywhere.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import argparse

PUBLIC_KEY = '''\
-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA6e048FjFWB7a6ONp+wWZ
vKyYp/k3rAEHwTAW1540yks7eI++xnIHc/fz/14OYn4b3d+kasiCwfAsGcXyrOPK
yhxBVnvgWHAFT9OgvKLF7y7HGAoltM6PXWP1r5JJcp6r5gZN7PMqjXq8kiFMn6Es
1B093aueAooLXj4CcymxoihwNG4/xz8JwR+NMAopvs7bTmt9/vA2IxEZ1KtyAh0U
KW+i0hBOYcmfg+f6K7S2PxY18EN2RQ4Ta9Qedh+5u+R3pnq1W/ikyReFlCOcCg9q
TphXh0demP8xn0k8s/Mq0CvS8sR7iOMZIGKUimjXmm4cEUvlUP5Stcy725EN60c0
9wIDAQAB
-----END PUBLIC KEY-----
'''


def main():
    parser = argparse.ArgumentParser(
        description='Writes the public wrapping key of emulated POWER '
                    'machines.')
    parser.add_argument('output', nargs='?', default='wrapping-key.pem',
                        help='the file to write (default: %(default)s)')
    args = parser.parse_args()

    with open(args.output, 'w', encoding='ascii') as file:
        file.write(PUBLIC_KEY)


if __name__ == '__main__':
    main()
