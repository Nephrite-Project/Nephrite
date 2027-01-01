#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Check that a branch is a release of QEMU with Nephrite's changes on top.

The release is the one that VERSION names, and its tag is to be given by --base
where the repository does not have it as v<VERSION>. Above it, every commit is
Nephrite's, has one parent, and credits no AI tool. Such tools are as welcome as
any other, but their trailers are not used here.
"""

import argparse
import re
import subprocess
import sys

# scripts/checkpatch.pl has the same.
AI_CREDIT = re.compile(r'''
    🤖
    | ^\s*(?:Assisted-by|Generated-by|AI-[\w-]+|Claude-[\w-]+):
    | ^\s*Generated\ (?:with|by)\ .*(?:\bAI\b|claude|chatgpt|codex|copilot
                                    |cursor|gemini)
    | ^\s*Co-authored-by:.*(?:
        \b(?:chatgpt|codex|copilot|cursor|gemini|llama)\b
        | \bclaude\b.*(?:opus|sonnet|fable|haiku|anthropic\.com)
        | \bnoreply@ | \[bot\])
''', re.VERBOSE | re.IGNORECASE | re.MULTILINE)


def git(*args):
    return subprocess.run(['git', *args], stdout=subprocess.PIPE,
                          check=True).stdout.decode('utf-8', 'replace')


def is_ancestor(base, commit):
    return subprocess.run(['git', 'merge-base', '--is-ancestor', base, commit],
                          check=False).returncode == 0


def faults(base, commit):
    """Yields what is wrong with the branch that ends at a commit."""
    version = git('show', f'{commit}:VERSION').strip()
    if base is None:
        base = f'refs/tags/v{version}'
    if git('show', f'{base}:VERSION').strip() != version:
        yield f'VERSION says {version}, which is not the version of {base}'
    if not is_ancestor(base, commit):
        yield f'{commit} is not on top of {base}'
        return

    log = git('log', '-z', '--format=%h%x01%p%x01%s%x01%B',
              f'{base}..{commit}')
    for entry in log.split('\0'):
        if not entry:
            continue
        name, parents, subject, message = entry.split('\1')
        if len(parents.split()) != 1:
            yield f'{name} ("{subject}") is a merge: the changes are to be ' \
                  f'on top of {base}, one after the other'
        for credit in AI_CREDIT.finditer(message):
            line = message[message.rfind('\n', 0, credit.end()) + 1:]
            yield f'{name} ("{subject}") has "{line.splitlines()[0]}": ' \
                  'trailers that credit AI tools are not used here, though ' \
                  'the tools are welcome'


def main():
    parser = argparse.ArgumentParser(
        description="Check that a branch is a release of QEMU with Nephrite's "
                    'changes on top.')
    parser.add_argument('--base', metavar='REVISION',
                        help="the tag of QEMU's release (default: v<VERSION>)")
    parser.add_argument('commit', nargs='?', default='HEAD',
                        help='where the branch ends (default: HEAD)')
    args = parser.parse_args()

    found = list(faults(args.base, args.commit))
    for fault in found:
        print(f'error: {fault}')
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
