#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Find QEMU's name where users of Nephrite would read it.

What Nephrite's users see says Nephrite: the documentation, the help texts, the
messages, and the names of the files that they install, run, or open. QEMU's
name stays where it means QEMU, such as in its versions and links, and where
guests, drivers, file formats, or management tools depend on it. So do the
comments and the identifiers of the source, so that QEMU's changes apply to it.

QEMU's releases bring new text, so that this runs on each of them: with --fix,
it renames the files and the text, and without, it lists what it would change
and fails where there is anything. Where it is wrong, KEEP is to have what it
should have left alone.

As the commits that name Nephrite move to a new release, they conflict with
what QEMU has changed in the same lines. With --resolve, this takes QEMU's new
text there, and renames it.
"""

import argparse
import os
import pathlib
import re
import subprocess
import sys
import tempfile

SELF = 'scripts/nephrite-names.py'

# The files that users meet by their names, and which names they have here.
FILES = [
    (r'docs/(.*/)?qemu-([^/]*\.rst(\.inc)?)', r'docs/\1nephrite-\2'),
    (r'docs/qemupciserial\.inf', r'docs/nephritepciserial.inf'),
    (r'contrib/vhost-user-gpu/50-qemu-gpu\.json\.in',
     r'contrib/vhost-user-gpu/50-nephrite-gpu.json.in'),
    (r'qemu\.nsi', r'nephrite.nsi'),
    (r'qga/installer/qemu-ga\.wxs', r'qga/installer/nephrite-ga.wxs'),
    (r'scripts/qemu-(binfmt-conf\.sh|gdb\.py|plugin-symbols\.py|trace-stap)',
     r'scripts/nephrite-\1'),
    (r'scripts/qemu-guest-agent/(.*)', r'scripts/nephrite-guest-agent/\1'),
    (r'scripts/qmp/qemu-ga-client', r'scripts/qmp/nephrite-ga-client'),
]

# The files of which users read all: the documentation and the options. What is
# on following QEMU is about QEMU.
TEXT = re.compile(r'''
    docs/(?!sphinx|spin|requirements|devel/branches\.rst).*
        \.(rst|inc|txt|json|cfg|inf)
    | docs/conf\.py
    | [^/]*\.hx
    | qapi/.*\.json
    | qga/qapi-schema\.json
    | meson_options\.txt
''', re.VERBOSE)

# The files of which users read only the messages.
CODE = re.compile(r'(?!tests/|linux-headers/|include/standard-headers/'
                  r'|pc-bios/|roms/|subprojects/).*\.(c|h|m|rs|c\.inc|h\.inc)')

# QEMU's name as the name of QEMU, or as something that depends on it.
KEEP = [
    # QEMU itself: its versions, its project, and its places.
    r'QEMU(?:-| )v?\d+\.[\dx][\w.]*\+?',
    r'QEMU(?: version)? [<>]=?\s?\d',
    r'QEMU \(<\d',
    r'QEMU (?:\([^)]*\) )?(?:versions?|versioned|releases?)\b',
    r'(?:upstream QEMU|QEMU upstream)\b',
    r'(?<!reserved\x20by\x20the\x20)(?<!distributed\x20by\x20the\x20)'
    r'QEMU [Pp]roject\b',
    r'QEMU \(Quick Emulator\)',
    r'qemu-\d+\.\d+(?:\.\d+)?',
    r'qemu \d+\.\d+',
    r'(?:https?|git|ftp)://[^\s>)\'"]*',
    r'git@\S*',
    r'[\w.+-]+@[\w.-]*',
    r'\bqemu-devel\b',
    r'fork of QEMU',
    r'of QEMU that (?:it|Nephrite) is based on',
    r'QEMU(?: or |/)(?:kernel|KVM) versions',
    r'QEMU Dev Starter guide',
    r'Multi-target QEMU Simulator',
    # Names that QEMU's is a part of.
    r'QEMU Machine Protocol',
    r'QEMU Monitor Protocol',
    r'QEMU Object Model',
    r'QEMU API \(QAPI\)',
    r'QEMU Copy(?:-| )On(?:-| )Write',
    r'disk format developed by QEMU',
    r'QEMU image format',
    r'(?m:^\s*)\(QEMU\)(?!\S)',
    r'QEMU-aware',
    r'"qemu" CPU model',
    r'QEMU_EFI\b',
    r'qemu-kvm',
    # What guests, drivers, file formats, and other programs know.
    r'\bQEMU(?:000\d|VGID)\b',
    r'(?:opt/|nqn\.[\w-]+\.)org\.qemu\b',
    r'\bqemu:(?:allocation-depth|dirty-bitmap|(?=[`\x22]))',
    r'\b[qQ]?qemu\.(?:sstep(?:bits)?|PhyMemMode|Supported)\b',
    r'\bqemu(?:32|64)\b',
    r'(?<![/\w])qemu,[\w-]+',
    r'<<< QEMU VM Virtual Disk Image >>>',
    r'QEMU Virtual Machine',
    r'\(emulated by qemu\)',
    r'QEMU (?:TARGET|FILE|ppce500)\b',
    r'(?:HALT|RESET) QEMU\b',
    r'qemu extended regs',
    r'-cpu qemu\b',
    r'\bqemu-(?:xhci|vdagent|s390x-cpu)\b',
    # Other projects' names, and the names of their files.
    r'\bqemu-(?:efi|user-static|linux-stack|spdm|bits|monitor-command)\b',
    r'\bqemu-\w+_defconfig\b',
    r'\b(?:lib)?canokey-qemu\b',
    r'\bcoconut-qemu\.igvm\b',
    r'\bkernel-qemu-[\w-]+',
    r'\bbuild/qemu/debug\b',
    r'\blibvirt/qemu\b',
    r'\blaptop\.qemu\.org\b',
    # Options and identifiers, the source's paths, and the tests' programs.
    r'--(?:(?:enable|disable)-)?qemu-[\w-]+',
    r'\b_*QEMU_(?!(?:ARGS|PATH|ARGV0|CPU|GDB|LD_PREFIX|LOG(?:_FILENAME)?'
    r'|PLUGIN|CPR_EXEC_STATE|MODULE_DIR|RTSIG_MAP|STACK_SIZE|STRACE|TRACE'
    r'|UNAME)\b)\w*',
    r'\b_*qemu_\w*',
    r'\bQEMU[A-Z]\w*',
    r'\bQemu[A-Z]\w*',
    r'\|qemu_system(?:_x86)?\|',
    r'\bqemu/[\w/-]+\.h\b',
    r'(?:[\w*.-]+/)*qemu[\w-]*\.(?:c|h|hx|xml|build|yml)\b',
    r'\binvocation-qemu-options-\w+',
    r'\bqemu\.(?:machine|qmp|utils)\b',
    r'(?:\b|_)qemu-(?:iotests|fuzz|machine)\b[\w-]*',
    r'\bqemu/debian-',
    r'/\.cache/qemu\b',
]

# The same, in these files alone.
KEEP_IN = {
    'docs/index.rst': [r"are QEMU's"],
    'docs/devel/build-environment.rst': [r'(?:build-?dep|include-build) qemu'],
    'docs/interop/nbd.rst': [r'``qemu``'],
    'docs/rdma.txt': [r'the QEMU wiki'],
    'docs/specs/fw_cfg.rst': [r'``QEMU(?: CFG)?``'],
    'docs/specs/pci-ids.rst': [r'QEMU-specific'],
    'docs/system/i386/confidential-tcg.rst': [r'IGVM file for QEMU'],
    'docs/devel/rust.rst': [r'``QEMU`` prefix'],
    'docs/devel/testing/main.rst': [r'--suite qemu:', r'QEMU=/path',
                                    r'--build-qemu'],
    'hw/virtio/virtio-mem.c': [r'QEMU machine'],
    'meson_options.txt': [r'bhyve QEMU mode'],
    'qemu-options.hx': [r'\\\\smbserver\\qemu'],
    'target/i386/bhyve/bhyve-all.c': [r'QEMU mode'],
}

# What the program is called where it is the one that the text is about.
RENAME = [
    # Variables, which are in capitals all through.
    (re.compile(r'(\$[({]?(?:OTHER_)?|\b)QEMU(?=_[A-Z])'), r'\1NEPHRITE'),
    (re.compile(r'(\$[({]?)QEMU\b'), r'\1NEPHRITE'),
    (re.compile(r'(?:\b|(?<=\.\. _))(?:QEMU|Qemu)\b'), 'Nephrite'),
    # The program in a sentence, and not as a command or in a path.
    (re.compile(r'(?:(?<=\s)|(?<=\((?!qemu\)))|(?<=^))qemu'
                r'(?=[,;:]?\s|[,;)]|\.\s|\'s\b|$)(?!\s+[-\[.])'), 'Nephrite'),
    (re.compile(r'\blibqemu(?=util\b)'), r'libnephrite'),
    (re.compile(r'(?:\b|(?<=\.\. _))qemu\b'), 'nephrite'),
]

# Where faults are reported.
REPORT = (re.compile(r'(?<=[Rr]eport )(?:this )?to qemu-devel@nongnu\.org'),
          'this at https://github.com/Nephrite-Project/Nephrite/issues')

# Links to the source, which is on the branch of QEMU's release here.
SOURCE = re.compile(r'https://(?:gitlab\.com/qemu-project/qemu/-'
                    r'|github\.com/Nephrite-Project/Nephrite)'
                    r'/(tree|blob|raw)/(?:master|trunk|qemu-[\d.]+)/')

LITERAL = re.compile(r'''
    /\*.*?\*/ | //[^\n]* | '(?:\\.|[^'\\\n])*' | ("(?:\\.|[^"\\\n])*")
''', re.VERBOSE | re.DOTALL)
# The spaces between columns, and not those after a sentence.
COLUMNS = re.compile(r'(?<=[^\s.:?!])( {2,})(?=\S)')
# What is no text in QAPI's documentation, and what begins a new one.
EXAMPLE = re.compile(r'^# *(?:->|<-)|[{}]|": |^#$')
ANEW = re.compile(r'^# *(?:@|\.\. |[-*|:] |[A-Z]\w+:)')
UNDERLINE = re.compile(r'([=\-~^"\'`*+#.:_])\1+')


def rename_words(path, text):
    """Renames what the program is called, but for what KEEP has."""
    # A name may continue on the next line, which can be a comment's.
    gap = r'(?:[ \t]+|[ \t]*\n[ \t]*(?:#[ \t]*)?)'
    keep = re.compile('|'.join(f'(?:{k.replace(" ", gap)})'
                               for k in KEEP_IN.get(path, []) + KEEP))
    text = REPORT[0].sub(REPORT[1], text)
    version = pathlib.Path('VERSION').read_text(encoding='utf-8').strip()
    text = SOURCE.sub(r'https://github.com/Nephrite-Project/Nephrite/\1/qemu-'
                      + version + '/', text)
    out = []
    last = 0
    for kept in keep.finditer(text):
        out += [text[last:kept.start()], kept.group()]
        last = kept.end()
    out.append(text[last:])
    for i in range(0, len(out), 2):
        for pattern, name in RENAME:
            out[i] = pattern.sub(name, out[i])
    return ''.join(out)


def wrap(old, new):
    """Wraps what has grown past the 70 columns of QAPI's documentation."""
    before = old.split('\n')
    lines = new.split('\n')
    out = []
    i = 0
    while i < len(lines):
        line = lines[i]
        if (len(line) <= 70 or line == before[i] or not line.startswith('# ')
                or EXAMPLE.search(line)):
            out.append(line)
            i += 1
            continue
        # The rest of the paragraph, whose first line may stick out.
        first = re.match(r'# *', line).group()
        indent = first + ' ' * 4 if ANEW.match(line) else first
        j = i + 1
        while (j < len(lines) and re.match(r'# *(?=\S)', lines[j])
               and not EXAMPLE.search(lines[j]) and not ANEW.match(lines[j])):
            own = re.match(r'# *', lines[j]).group()
            if j > i + 1 and own != indent:
                break
            indent = own
            j += 1
        line = first
        end = ''
        for word in ' '.join(x[1:] for x in lines[i:j]).split():
            gap = '' if line in (first, indent) else '  ' if end == '.' else ' '
            if len(line) + len(gap) + len(word) > 70:
                out.append(line)
                line = indent
                gap = ''
            line += gap + word
            end = word[-1]
        out.append(line)
        i = j
    return '\n'.join(out)


def realign(old, new):
    """
    Keeps the columns after the longer names, and the lines of titles, in
    place. Returns the text, and the numbers of the lines where a column has no
    room to do so.
    """
    before = old.split('\n')
    after = new.split('\n')
    tight = []
    for i, (was, now) in enumerate(zip(before, after)):
        if len(now) <= len(was):
            continue
        cells = COLUMNS.split(now)
        extra = 0
        for j, cell in enumerate(COLUMNS.split(was)):
            extra += len(cells[j]) - len(cell)
            if j % 2 and extra:
                room = min(extra, len(cell) - 2)
                cells[j] = cell[room:]
                extra -= room
                if extra:
                    tight.append(i + 1)
        after[i] = ''.join(cells)
        for j in (i - 1, i + 1):
            if (0 <= j < len(after) and UNDERLINE.fullmatch(before[j])
                    and len(was) == len(before[j])):
                after[j] = before[j][0] * len(after[i])
    return '\n'.join(after), tight


def rename_messages(path, text):
    """Renames in the string literals that are prose, not identifiers."""
    def literal(m):
        string = m.group(1)
        if string is None or not re.search(r'\S\s+\S', string[1:-1]):
            return m.group()
        return rename_words(path, string)
    return LITERAL.sub(literal, text)


def tracked_files():
    out = subprocess.run(['git', 'ls-files', '-z'], stdout=subprocess.PIPE,
                         check=True).stdout.decode()
    return [name for name in out.split('\0') if pathlib.Path(name).is_file()]


def new_name(path):
    for pattern, name in FILES:
        m = re.fullmatch(pattern, path)
        if m:
            return m.expand(name)
    return path


def references(moved):
    """What finds the names of the files that are renamed, and their new ones."""
    names = {pathlib.Path(old).name: pathlib.Path(new).name
             for old, new in moved}
    # What a template is for.
    names.update({old.removesuffix('.in'): new.removesuffix('.in')
                  for old, new in names.items() if old.endswith('.in')})
    for old, new in moved:
        # The directories that are renamed, as scripts/qemu-guest-agent.
        for was, now in zip(pathlib.Path(old).parts, pathlib.Path(new).parts):
            if was != now:
                names[was] = now
    if not names:
        return None, names
    found = '|'.join(map(re.escape, sorted(names, key=len, reverse=True)))
    return re.compile(rf'(?<![\w-])(?:{found})(?![\w-])'), names


def resolve():
    """Settles the conflicts in text that users read with QEMU's side of it."""
    sides = {}
    out = subprocess.run(['git', 'ls-files', '-u', '-z'],
                         stdout=subprocess.PIPE, check=True).stdout.decode()
    for entry in filter(None, out.split('\0')):
        about, path = entry.split('\t')
        _, blob, stage = about.split()
        sides.setdefault(path, {})[stage] = blob
    left = 0
    for path, blobs in sides.items():
        if len(blobs) < 3 or not (TEXT.fullmatch(path) or CODE.fullmatch(path)):
            print(f'{path}: is to be settled by hand')
            left += 1
            continue
        with tempfile.TemporaryDirectory() as tmp:
            for stage, blob in blobs.items():
                text = subprocess.run(['git', 'cat-file', 'blob', blob],
                                      stdout=subprocess.PIPE, check=True).stdout
                (pathlib.Path(tmp) / stage).write_bytes(text)
            # The new release is "ours" as commits move on top of it.
            merged = subprocess.run(['git', 'merge-file', '-p', '--ours',
                                     f'{tmp}/2', f'{tmp}/1', f'{tmp}/3'],
                                    stdout=subprocess.PIPE, check=True).stdout
        pathlib.Path(path).write_bytes(merged)
        _, new, tight = renamed(path, (None, {}))
        for line in tight:
            print(f'{path}:{line}: is to be lined up by hand')
        pathlib.Path(path).write_bytes(new.encode())
        subprocess.run(['git', 'add', '--', path], check=True)
    return 1 if left else 0


def renamed(path, files):
    """Returns a file's text, what it is to be, and the lines to line up."""
    try:
        with open(path, encoding='utf-8', newline='') as f:
            text = f.read()
    except UnicodeDecodeError:
        return None, None, []
    if 'qemu' not in text.lower():
        return text, text, []
    pattern, names = files
    new = text
    if pattern:
        new = pattern.sub(lambda m: names[m.group()], new)
    tight = []
    if TEXT.fullmatch(path):
        new, tight = realign(new, rename_words(path, new))
        if path.startswith(('qapi/', 'qga/')):
            new = wrap(text, new)
    elif CODE.fullmatch(path):
        new = rename_messages(path, new)
    return text, new, tight


def main():
    parser = argparse.ArgumentParser(
        description="Find QEMU's name where users of Nephrite would read it.")
    what = parser.add_mutually_exclusive_group()
    what.add_argument('--fix', action='store_true',
                      help='rename, instead of listing what has to be')
    what.add_argument('--resolve', action='store_true',
                      help="settle conflicts with QEMU's text, renamed")
    args = parser.parse_args()
    top = subprocess.run(['git', 'rev-parse', '--show-toplevel'],
                         stdout=subprocess.PIPE, check=True).stdout.decode()
    os.chdir(top.rstrip('\n'))
    if args.resolve:
        return resolve()

    paths = tracked_files()
    moved = [(path, new_name(path)) for path in paths
             if new_name(path) != path]
    files = references(moved)
    found = len(moved)
    for old, name in moved:
        if args.fix:
            pathlib.Path(name).parent.mkdir(parents=True, exist_ok=True)
            subprocess.run(['git', 'mv', old, name], check=True)
        else:
            print(f'{old}: is to be {name}')
    for path in paths:
        path = new_name(path) if args.fix else path
        if path == SELF:
            continue
        text, new, tight = renamed(path, files)
        for line in tight:
            print(f'{path}:{line}: is to be lined up by hand')
        if text == new:
            continue
        for i, (was, now) in enumerate(zip(text.split('\n'),
                                           new.split('\n')), 1):
            if was != now:
                found += 1
                if not args.fix:
                    print(f'{path}:{i}: {was.strip()}')
        if args.fix:
            with open(path, 'w', encoding='utf-8', newline='') as f:
                f.write(new)
    if found and not args.fix:
        print(f"{found} places have QEMU's name where users read it; "
              f'{SELF} --fix renames them')
    return 1 if found and not args.fix else 0


if __name__ == '__main__':
    sys.exit(main())
