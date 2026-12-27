#!/usr/bin/env python3
#
# expect-stop.py: check that the emulator stops the VM, with a message
#
# Runs the command until it writes a line with TEXT to its standard error.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import subprocess
import sys
from argparse import ArgumentParser, REMAINDER
from threading import Timer


def main() -> int:
    """Run the command; 0 where the message came."""
    parser = ArgumentParser(description="Expect a VM to stop")
    parser.add_argument('text', help="A part of the message")
    parser.add_argument('command', nargs=REMAINDER)
    args = parser.parse_args()

    with subprocess.Popen(args.command, stderr=subprocess.PIPE,
                          text=True) as process:
        timer = Timer(30, process.kill)
        timer.start()
        found = False
        for line in process.stderr:
            sys.stderr.write(line)
            if args.text in line:
                found = True
                break
        timer.cancel()
        process.kill()
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
