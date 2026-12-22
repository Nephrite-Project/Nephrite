#!/usr/bin/env python3
#
# expect-output.py REGEX COMMAND... runs an emulator and succeeds once a line
# of its output matches, which can be its own message that it stops the guest.
# It fails where the emulator ends without one, or runs for too long.
#
# SPDX-License-Identifier: GPL-2.0-or-later

import re
import subprocess
import sys
import threading

TIMEOUT = 30


def main():
    pattern = re.compile(sys.argv[1])
    with subprocess.Popen(sys.argv[2:], stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors='replace') as proc:
        timer = threading.Timer(TIMEOUT, proc.kill)
        timer.start()
        found = False
        for line in proc.stdout:
            print(line, end='')
            if pattern.search(line):
                found = True
                break
        timer.cancel()
        proc.kill()
    if not found:
        print(f'FAIL: nothing matched {pattern.pattern}')
    return 0 if found else 1


if __name__ == '__main__':
    sys.exit(main())
