#!/usr/bin/env python3
"""Put file names and line numbers in the stacks of a crash report from FPP.app.

  SD/macOS-App/symbolicate.py REPORT SYMBOLS

REPORT is the report's zip, or its fppd_crash.log with fppd_crash_context.log
beside it.  SYMBOLS is the FPP-<version>-dSYM.zip that build-app.sh made with
the app, or the folder it unpacks to, or that of a build tree (src).  Needs
Xcode's command-line tools (atos, dwarfdump).

A library is looked up only when the symbols are of the very build that
crashed, going by its UUID; the others are named on stderr.
"""

import os
import re
import subprocess
import sys
import tempfile
import zipfile

FRAME = re.compile(r'^(#(\d+)\s+0x[0-9a-f]+ in )(.*)( from (\S+)\+0x([0-9a-f]+))$')
MODULE = re.compile(r'^[0-9a-f]+-[0-9a-f]+ (.+) ([0-9A-F]{8}(?:-[0-9A-F]{4}){3}-[0-9A-F]{12})$')
OURS = re.compile(r'^(fpp|libfpp)')


def read_report(path):
    names = ('fppd_crash.log', 'fppd_crash_context.log')
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            return [z.read(n).decode('utf-8', 'replace') for n in names]
    texts = []
    for p in (path, os.path.join(os.path.dirname(path), names[1])):
        with open(p, encoding='utf-8', errors='replace') as f:
            texts.append(f.read())
    return texts


def find_symbols(folder):
    """{uuid: (arch, file)} of every dSYM under folder."""
    found = {}
    for top, dirs, files in os.walk(folder):
        if top.endswith('.dSYM/Contents/Resources/DWARF'):
            for name in files:
                path = os.path.join(top, name)
                out = subprocess.run(['dwarfdump', '--uuid', path], capture_output=True, text=True).stdout
                for uuid, arch in re.findall(r'^UUID: (\S+) \((\S+)\)', out, re.M):
                    found[uuid] = (arch, path)
    return found


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    stacks, context = read_report(sys.argv[1])
    uuids = dict(m.groups() for m in map(MODULE.match, context.splitlines()) if m)
    with tempfile.TemporaryDirectory() as tmp:
        folder = sys.argv[2]
        if zipfile.is_zipfile(folder):
            subprocess.run(['ditto', '-x', '-k', folder, tmp], check=True)
            folder = tmp
        symbols = find_symbols(folder)

        lines = stacks.splitlines()
        wanted, missing = {}, set()
        for i, line in enumerate(lines):
            m = FRAME.match(line)
            if not m:
                continue
            module = m.group(5)
            if uuids.get(module) in symbols:
                # A return address is the next line's as often as not.
                offset = int(m.group(6), 16) - (1 if int(m.group(2)) else 0)
                wanted.setdefault(module, []).append((i, offset))
            elif OURS.match(module):
                missing.add(module)
        # The lines of the inlined functions a frame stands for, innermost
        # first, take its place.
        for module, frames in wanted.items():
            arch, path = symbols[uuids[module]]
            out = subprocess.run(['atos', '-i', '-o', path, '-arch', arch, '-offset'] + [hex(o) for _, o in frames],
                                 capture_output=True, text=True, check=True).stdout
            answers = out.strip('\n').split('\n\n')
            if len(answers) != len(frames):
                sys.exit(f'atos gave {len(answers)} answers for {len(frames)} addresses in {module}')
            for (i, _), answer in zip(frames, answers):
                m = FRAME.match(lines[i])
                calls = []
                for call in answer.split('\n'):
                    a = re.match(r'^(.*) \(in [^)]*\) \((.*)\)$', call)
                    calls.append(f'{a.group(1)} () at {a.group(2)}' if a else m.group(3))
                lines[i] = '\n'.join(m.group(1) + c + m.group(4) for c in calls)
    for module in sorted(missing):
        print(f'no symbols of this build for {module} ({uuids.get(module, "not in the module map")})', file=sys.stderr)
    print('\n'.join(lines))


main()
