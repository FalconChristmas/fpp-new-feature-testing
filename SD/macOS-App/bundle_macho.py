#!/usr/bin/env python3
#
# Makes FPP.app's programs and libraries load only from inside the app.
#
#   bundle_macho.py APP [--sign IDENTITY] [--entitlements FILE]
#
# Every Mach-O file under APP/Contents (programs, dylibs, GStreamer's and
# GraphicsMagick's plugins) is walked for the libraries it loads.  Each one
# that isn't the system's (/usr/lib, /System) is copied into
# Contents/Frameworks, once, by the name it is loaded by, and walked in turn.
# Every reference is then rewritten to @rpath/<name>, each file's rpaths are
# replaced by the app's own two folders (Contents/Frameworks, and
# Contents/Resources/fpp/src for libfpp and the output plugins), and each
# library's own id becomes @rpath/<name>.  Last, everything is signed: ad hoc,
# or with IDENTITY (hardened runtime, for notarization).
#
# Fails if any file still refers to a path outside the app afterwards.

import os
import shutil
import subprocess
import sys

SYSTEM = ('/usr/lib/', '/System/')


def run(*args, check=True):
    r = subprocess.run(args, capture_output=True, text=True)
    if check and r.returncode != 0:
        raise SystemExit(f"{' '.join(args)}: {r.stderr.strip()}")
    return r.stdout


def is_macho(path):
    if os.path.islink(path) or not os.path.isfile(path):
        return False
    with open(path, 'rb') as f:
        magic = f.read(4)
    return magic in (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca')


def load_commands(path):
    """(id, [dependencies], [rpaths]) from otool -l."""
    out = run('otool', '-l', path)
    ident, deps, rpaths = None, [], []
    cmd = None
    for line in out.splitlines():
        s = line.strip()
        if s.startswith('cmd '):
            cmd = s.split()[1]
        elif s.startswith('name ') and cmd in ('LC_LOAD_DYLIB', 'LC_LOAD_WEAK_DYLIB', 'LC_REEXPORT_DYLIB', 'LC_LAZY_LOAD_DYLIB', 'LC_ID_DYLIB'):
            name = s[5:].rsplit(' (offset', 1)[0]
            if cmd == 'LC_ID_DYLIB':
                ident = name
            else:
                deps.append(name)
        elif s.startswith('path ') and cmd == 'LC_RPATH':
            rpaths.append(s[5:].rsplit(' (offset', 1)[0])
    return ident, deps, rpaths


# Where an @rpath reference is found: the dependencies the app is built from
# (build-app.sh --deps: an fpp-dependencies bundle, whose GStreamer framework
# holds the rest, or a build-deps.sh prefix), else Homebrew.
if os.environ.get('FPP_MACOS_DEPS'):
    HOMEBREW_LIBS = [os.path.join(os.environ['FPP_MACOS_DEPS'], 'lib')]
    _fw = os.path.join(os.environ['FPP_MACOS_DEPS'], 'GStreamer.framework', 'Versions', '1.0', 'lib')
    if os.path.isdir(_fw):
        HOMEBREW_LIBS.append(_fw)
else:
    HOMEBREW_LIBS = ['/opt/homebrew/lib']
    if os.path.isdir('/opt/homebrew/opt'):
        HOMEBREW_LIBS += sorted(os.path.join('/opt/homebrew/opt', d, 'lib') for d in os.listdir('/opt/homebrew/opt'))


def resolve(dep, origin, rpaths):
    """The file a dependency names, as the original file would have found it."""
    if dep.startswith('@loader_path/') or dep.startswith('@executable_path/'):
        p = os.path.join(os.path.dirname(origin), dep.split('/', 1)[1])
        return os.path.realpath(p) if os.path.exists(p) else None
    if dep.startswith('@rpath/'):
        rest = dep[len('@rpath/'):]
        for r in rpaths + HOMEBREW_LIBS:
            if r.startswith('@loader_path'):
                r = os.path.join(os.path.dirname(origin), r[len('@loader_path/'):] if r != '@loader_path' else '')
            p = os.path.join(r, rest)
            if os.path.exists(p):
                return os.path.realpath(p)
        return None
    if dep.startswith('/'):
        # One copy of each library: where the deps folder holds a library by
        # this name, that one is used, also by libraries built against
        # another copy (a GStreamer framework's libpng, for one built from
        # MacPorts against MacPorts' libpng).
        if 'FPP_MACOS_DEPS' in os.environ:
            p = os.path.join(os.environ['FPP_MACOS_DEPS'], 'lib', os.path.basename(dep))
            if os.path.exists(p):
                return os.path.realpath(p)
        return os.path.realpath(dep) if os.path.exists(dep) else None
    return None  # a bare name: FPP's own (libfpp.dylib), found through the rpath


def same_file(a, b):
    with open(a, 'rb') as fa, open(b, 'rb') as fb:
        return fa.read() == fb.read()


def main():
    args = sys.argv[1:]
    if not args:
        raise SystemExit(__doc__ if __doc__ else 'usage: bundle_macho.py APP [--sign IDENTITY] [--entitlements FILE]')
    app = os.path.abspath(args[0])
    sign, entitlements = '-', None
    i = 1
    while i < len(args):
        if args[i] == '--sign':
            sign = args[i + 1]
            i += 2
        elif args[i] == '--entitlements':
            entitlements = args[i + 1]
            i += 2
        else:
            raise SystemExit('unknown option ' + args[i])

    contents = os.path.join(app, 'Contents')
    frameworks = os.path.join(contents, 'Frameworks')
    fppsrc = os.path.join(contents, 'Resources', 'fpp', 'src')
    os.makedirs(frameworks, exist_ok=True)

    # file in the app -> where it came from (for @loader_path and rpaths)
    origin = {}
    files = []
    for root, _, names in os.walk(contents):
        for n in names:
            p = os.path.join(root, n)
            if is_macho(p):
                files.append(p)
                origin[p] = p
    own = set(os.listdir(fppsrc))  # libfpp.dylib, libfpp-co-*.dylib
    own |= set(os.listdir(frameworks))  # put there by build-app.sh (libsoup)

    # The original rpaths, read before anything is changed.
    original_rpaths = {}
    todo = list(files)
    copied = {}  # name in Frameworks -> source
    clashes = set()
    while todo:
        f = todo.pop()
        _, deps, rpaths = load_commands(f)
        src = origin[f]
        if src != f and src not in original_rpaths:
            original_rpaths[src] = load_commands(src)[2]
        rp = original_rpaths.get(src, rpaths) if src != f else rpaths
        for d in deps:
            if d.startswith(SYSTEM):
                continue
            name = os.path.basename(d)
            if name in own:
                continue
            if name in copied:
                real = resolve(d, src, rp)
                if real is not None and real != copied[name] and not same_file(real, copied[name]):
                    clashes.add(f'{name}: {copied[name]} and {real}')
                continue
            real = resolve(d, src, rp)
            if real is None:
                raise SystemExit(f'{f}: cannot find {d}')
            dest = os.path.join(frameworks, name)
            shutil.copy2(real, dest)
            os.chmod(dest, 0o755)
            copied[name] = real
            origin[dest] = real
            files.append(dest)
            todo.append(dest)

    # Two different files by one name: the app can hold only one of them.
    if clashes:
        raise SystemExit('two libraries by one name:\n' + '\n'.join(sorted(clashes)))

    # Rewrite every file.
    for f in files:
        ident, deps, rpaths = load_commands(f)
        if not any(not d.startswith(SYSTEM) for d in deps) and not rpaths and not ident:
            continue  # loads only the system's (the launcher): nothing to change
        cmd = ['install_name_tool']
        for d in deps:
            if d.startswith(SYSTEM):
                continue
            cmd += ['-change', d, '@rpath/' + os.path.basename(d)]
        if ident and f.startswith(frameworks + '/') or (ident and os.path.dirname(f) == fppsrc):
            cmd += ['-id', '@rpath/' + os.path.basename(f)]
        for r in sorted(set(rpaths)):
            cmd += ['-delete_rpath', r]
        here = os.path.dirname(f)
        for target in (frameworks, fppsrc):
            rel = os.path.relpath(target, here)
            cmd += ['-add_rpath', '@loader_path' if rel == '.' else '@loader_path/' + rel]
        r = subprocess.run(cmd + [f], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f'{f}: install_name_tool: {r.stderr.strip()}')

    # Nothing may point outside the app now.
    bad = []
    for f in files:
        ident, deps, rpaths = load_commands(f)
        for d in deps:
            if not d.startswith(SYSTEM) and not d.startswith('@rpath/'):
                bad.append(f'{f}: loads {d}')
        for r in rpaths:
            if not r.startswith('@loader_path'):
                bad.append(f'{f}: rpath {r}')
    if bad:
        raise SystemExit('still outside the app:\n' + '\n'.join(bad[:40]))

    # Sign: every Mach-O file first (deepest paths first), then the app.  The
    # main executable (Contents/MacOS) is signed with the app, last: codesign
    # treats signing it as signing the bundle, and checks that everything in
    # it is signed already (an Intel slice the linker didn't sign is not).
    base = ['codesign', '--force', '--sign', sign]
    if sign != '-':
        base += ['--options', 'runtime', '--timestamp']
    macos = os.path.join(app, 'Contents', 'MacOS')
    for f in sorted(files, key=lambda p: -p.count('/')):
        if os.path.dirname(f) == macos:
            continue
        extra = ['--entitlements', entitlements] if entitlements and sign != '-' and not f.endswith(('.dylib', '.so')) else []
        run(*base, *extra, f)
    run(*base, *(['--entitlements', entitlements] if entitlements and sign != '-' else []), app)
    print(f'{len(files)} Mach-O files, {len(copied)} libraries copied into Frameworks')


if __name__ == '__main__':
    main()
