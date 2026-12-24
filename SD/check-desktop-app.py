#!/usr/bin/env python3
"""Starts a built FPP app and checks that it works: Desktop CI's test, and
runnable by hand.

  SD/check-desktop-app.py PATH/TO/FPP.app        (macOS)
  python SD\\check-desktop-app.py PATH\\TO\\FPP.exe  (Windows)

It uses a media folder of its own and port 8099, sends nothing to other
computers' MultiSync, and uploads nothing.  On a Mac the app is also run with
only the loopback network, since fppd looks for other FPPs even with MultiSync
off.  Windows has no such sandbox: there, on a network with a running show, block
the app in the firewall first.

Exits 0 when every check passed.  --logs FOLDER keeps the app's logs there.
"""

import argparse
import functools
import http.server
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile

MAC = sys.platform == 'darwin'
PORT = 8099
URL = f'http://127.0.0.1:{PORT}'
SETTINGS = {
    'fppMode': 'player', 'HTTPPort': PORT, 'initialSetup-02': 1,
    'MultiSyncEnabled': 0, 'MultiSyncUnicast': 0, 'MultiSyncMulticast': 0, 'MultiSyncBroadcast': 0,
    'statsPublish': 'Disabled', 'FetchVendorLogos': 0, 'SendVendorSerial': 0,
    'ShareCrashData': 0,  # make the report, keep it here
}
PAGES = ['index.php', 'settings.php', 'channeloutputs.php', 'playlists.php', 'scheduler.php', 'filemanager.php',
         'testing.php', 'plugins.php', 'multisync.php', 'troubleshooting.php', 'about.php',
         'api/system/status', 'api/system/info', 'api/settings', 'api/playlists']
PHP_ERROR = re.compile(r'<b>(?:Fatal error|Parse error|Warning|Deprecated)</b>|Uncaught \w*(?:Error|Exception)')
LOOPBACK_ONLY = ('(version 1)(allow default)'
                 '(deny network-outbound (literal "/private/var/run/mDNSResponder"))'
                 '(deny network-outbound (remote ip "*:*"))'
                 '(allow network-outbound (remote ip "localhost:*"))')
failures = []


def check(what, ok, detail=''):
    print(f'{"ok  " if ok else "FAIL"} {what}{": " + str(detail) if detail else ""}', flush=True)
    if not ok:
        failures.append(what)
    return ok


def get(path, timeout=30):
    """(status, text) of a page; status 0 when there was no answer."""
    try:
        with urllib.request.urlopen(f'{URL}/{path}', timeout=timeout) as r:
            return r.status, r.read().decode('utf-8', 'replace')
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode('utf-8', 'replace')
    except OSError as e:
        return 0, str(e)


def ask(method, path, body=None, timeout=120):
    """The JSON answer to a request that changes something, {} without one."""
    request = urllib.request.Request(f'{URL}/{path}', method=method, data=json.dumps(body or {}).encode(),
                                     headers={'Content-Type': 'application/json'})
    try:
        with urllib.request.urlopen(request, timeout=timeout) as r:
            return json.loads(r.read())
    except (OSError, ValueError) as e:
        return {'Message': str(e)}


def wait_for(condition, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.25)
    return None


def fppd_answers():
    status, text = get('api/fppd/status', 5)
    return status == 200 and '"fppd"' in text


def processes(folder):
    """{pid: program path} of what runs from the app's folder."""
    if MAC:
        out = subprocess.run(['ps', '-axo', 'pid=,comm='], capture_output=True, text=True).stdout
        rows = [line.strip().split(None, 1) for line in out.splitlines()]
    else:
        out = subprocess.run(['powershell', '-NoProfile', '-Command',
                              'Get-Process | Where-Object Path | ForEach-Object { "$($_.Id) $($_.Path)" }'],
                             capture_output=True, text=True).stdout
        rows = [line.split(None, 1) for line in out.splitlines()]
    prefix = os.path.normcase(folder) + os.sep
    return {int(r[0]): r[1] for r in rows if len(r) == 2 and os.path.normcase(r[1]).startswith(prefix)}


def fppd_pid(folder):
    pids = [p for p, path in processes(folder).items() if re.search(r'[\\/]fppd(\.exe)?$', path)]
    return pids[0] if pids else None


def crash(pid):
    if MAC:
        os.kill(pid, signal.SIGSEGV)
        return
    # A thread started at an address with no code in it.
    import ctypes
    from ctypes import wintypes
    k = ctypes.WinDLL('kernel32', use_last_error=True)
    k.OpenProcess.restype = k.CreateRemoteThread.restype = wintypes.HANDLE
    k.CreateRemoteThread.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                                     ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
    h = k.OpenProcess(0x1FFFFF, False, pid)
    if not h or not k.CreateRemoteThread(h, None, 0, 0x10, None, 0, None):
        raise ctypes.WinError(ctypes.get_last_error())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('app')
    parser.add_argument('--logs', help='copy the app\'s logs to this folder')
    args = parser.parse_args()
    app = os.path.realpath(args.app)
    folder = app if MAC else os.path.dirname(app)
    program = os.path.join(app, 'Contents', 'MacOS', 'FPP') if MAC else app
    if not os.path.isfile(program):
        sys.exit(f'{program} is not there')
    if processes(folder):
        sys.exit('this app is already running: quit it first')
    if get('', 2)[0]:
        sys.exit(f'something else is using port {PORT}')

    # With a space, as the folders people choose have.
    top = os.path.realpath(tempfile.mkdtemp())
    media = os.path.join(top, 'FPP media')
    for d in ('logs', 'scripts'):
        os.makedirs(os.path.join(media, d))
    with open(os.path.join(media, 'settings'), 'w', newline='\n') as f:
        f.writelines(f'{k} = "{v}"\n' for k, v in SETTINGS.items())
    with open(os.path.join(media, 'scripts', 'check.sh'), 'w', newline='\n') as f:
        f.write('#!/bin/sh\ncommand -v git > "$MEDIADIR/git.txt"\necho ran > "$MEDIADIR/ran.txt"\n')

    if MAC:
        command = ['sandbox-exec', '-p', LOOPBACK_ONLY, program, '-MediaFolder', media, '-OpenBrowser', 'NO']
    else:
        command = [program, '--media', media, '--no-open']
    started = time.monotonic()
    process = subprocess.Popen(command)
    try:
        if check('fppd starts', wait_for(fppd_answers, 90), f'{time.monotonic() - started:.0f} s'):
            run_checks(folder, media)
        if MAC:
            process.send_signal(signal.SIGTERM)
        else:
            subprocess.run([program, '--quit'], timeout=60)
        try:
            check('the app quits', process.wait(60) == 0, f'exit code {process.returncode}')
        except subprocess.TimeoutExpired:
            check('the app quits', False, 'still running after 60 s')
        check('nothing is left running', wait_for(lambda: not processes(folder), 15),
              ', '.join(os.path.basename(p) for p in processes(folder).values()))
    finally:
        # Only what this started: the folder had nothing running before.
        if process.poll() is None:
            process.kill()
        for pid in processes(folder):
            try:
                os.kill(pid, signal.SIGTERM)
            except OSError:
                pass
        if args.logs:
            shutil.copytree(os.path.join(media, 'logs'), args.logs, dirs_exist_ok=True)
            if os.path.isdir(os.path.join(media, 'crashes')):
                shutil.copytree(os.path.join(media, 'crashes'), os.path.join(args.logs, 'crashes'), dirs_exist_ok=True)
        shutil.rmtree(top, ignore_errors=True)
    if failures:
        sys.exit(f'{len(failures)} failed: {", ".join(failures)}')
    print('all passed')


def check_plugins(folder, media):
    """Installs, updates and removes a plugin with the app's own git, from a
    web server here."""
    git = os.path.join(folder, *(['Contents', 'Resources', 'bin', 'git'] if MAC else ['git', 'cmd', 'git.exe']))
    if not os.path.isfile(git) or subprocess.run([git, '--version'], capture_output=True).returncode:
        print('--   the app was built without git: plugins not checked', flush=True)
        return
    # Scripts get this one too, not the system's, which on a Mac without
    # developer tools only offers to install them.
    with open(os.path.join(media, 'git.txt')) as f:
        used = f.read().strip()
    check("scripts use the app's git", os.path.normcase(os.path.realpath(used)).startswith(
        os.path.normcase(folder) + os.sep), used)

    site = os.path.join(os.path.dirname(media), 'site')
    work = os.path.join(site, 'work')
    environment = {**os.environ, 'GIT_CONFIG_GLOBAL': os.devnull}

    def run_git(*args):
        subprocess.run([git, '-c', 'user.name=check', '-c', 'user.email=check@example.com', *args], cwd=work,
                       env=environment, check=True, capture_output=True)

    def release(number):
        with open(os.path.join(work, 'release'), 'w', newline='\n') as f:
            f.write(f'{number}\n')
        run_git('add', '.')
        run_git('commit', '-q', '-m', f'release {number}')
        # What a server without git of its own needs to have up to date.
        run_git('update-server-info')

    os.makedirs(os.path.join(work, 'scripts'))
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), functools.partial(QuietFiles, directory=site))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        info = {'repoName': 'app-check', 'name': 'App check', 'author': 'FPP', 'description': 'check-desktop-app.py',
                'srcURL': f'http://127.0.0.1:{server.server_port}/work/.git',
                'versions': [{'minFPPVersion': '1.0', 'maxFPPVersion': '0', 'branch': 'master', 'sha': ''}]}
        with open(os.path.join(work, 'pluginInfo.json'), 'w', newline='\n') as f:
            json.dump(info, f)
        # The way most plugins' scripts find their folder, without quotes.
        for name in 'install', 'upgrade', 'uninstall':
            with open(os.path.join(work, 'scripts', f'fpp_{name}.sh'), 'w', newline='\n') as f:
                f.write(f'#!/bin/sh\ncd $(dirname $0)/..\necho "{name} $(cat release)" >> "$MEDIADIR/plugin.txt"\n')
        run_git('init', '-q', '-b', 'master')
        release(1)
        answers = [ask('POST', 'api/plugin', {**info, 'branch': 'master', 'sha': ''})]
        release(2)
        answers.append(ask('POST', 'api/plugin/app-check/upgrade?stream=false'))
        answers.append(ask('DELETE', 'api/plugin/app-check'))
    finally:
        server.shutdown()
    try:
        with open(os.path.join(media, 'plugin.txt')) as f:
            ran = f.read().split('\n')[:-1]
    except OSError:
        ran = []
    check('a plugin installs, updates and goes', ran == ['install 1', 'upgrade 2', 'uninstall 2'] and
          not os.path.exists(os.path.join(media, 'plugins', 'app-check')) and
          all(a.get('Status') == 'OK' for a in answers),
          ', '.join(ran) + ''.join(f'; {a.get("Message")}' for a in answers if a.get('Status') != 'OK'))


class QuietFiles(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def run_checks(folder, media):
    version = json.loads(get('api/fppd/version')[1]).get('version')
    check('fppd knows its version', version and version != 'Unknown', version)

    for page in PAGES:
        status, text = get(page)
        error = PHP_ERROR.search(text)
        if status != 200 or error or not text.strip():
            check(page, False, f'status {status}' + (f', {error.group()}' if error else ''))
    if not failures:
        check(f'{len(PAGES)} pages load', True)

    get('api/command/Test%20Start/1000/RGB%20Cycle/1-300/R-G-B')
    check('a channel test starts', wait_for(lambda: '"testing"' in get('api/fppd/status')[1], 10))
    get('api/command/Test%20Stop')

    get('api/scripts/check.sh/run')
    check('a script runs', wait_for(lambda: os.path.exists(os.path.join(media, 'ran.txt')), 15))

    check_plugins(folder, media)

    # GPL and LGPL: to be handed on with the license and the source.
    top = os.path.join(folder, 'Contents', 'Resources') if MAC else folder
    programs = {'ffmpeg': 'bin/ffmpeg' if MAC else 'bin/ffmpeg.exe', 'git': 'libexec/git-core' if MAC else 'git/cmd/git.exe'}
    missing = [t for t, program in programs.items() if os.path.exists(os.path.join(top, program))
               and not os.path.isfile(os.path.join(top, 'licenses', t, 'SOURCE.txt'))]
    check('licenses are in the app', not missing, ', '.join(missing))

    before = fppd_pid(folder)
    crash(before)
    after = wait_for(lambda: (lambda p: p if p and p != before else None)(fppd_pid(folder)), 60)
    check('fppd comes back after a crash', after and wait_for(fppd_answers, 60))
    crashes = os.path.join(media, 'crashes')

    def finished_reports():
        """fppd can be back before the report of its crash is complete."""
        names = os.listdir(crashes) if os.path.isdir(crashes) else []
        return [p for p in (os.path.join(crashes, n) for n in names if n.endswith('.zip')) if zipfile.is_zipfile(p)]
    reports = wait_for(finished_reports, 60) or []
    if check('the crash leaves a report', len(reports) == 1, f'{len(reports)} reports'):
        with zipfile.ZipFile(reports[0]) as z:
            names = z.namelist()
            stacks = z.read('fppd_crash.log').decode('utf-8', 'replace') if 'fppd_crash.log' in names else ''
        # Not only the stacks, which are all there is when the script that
        # makes the report fails.
        check('it is a full report', 'settings' in names and 'fpp-info.json' in names, f'{len(names)} files')
        # The main thread, by name: needs every thread's stack, and the
        # symbols (fppd.pdb on Windows).
        check('its stacks have names', 'MainLoop' in stacks, f'{stacks.count(chr(10) + "Thread ") + stacks.startswith("Thread ")} threads')

    # Scripts have their own PHP, which has to be the app's as well.
    logs = os.path.join(media, 'logs')
    bad = set()
    for name in os.listdir(logs):
        if name.startswith(('php', 'crash_report')):
            with open(os.path.join(logs, name), encoding='utf-8', errors='replace') as f:
                bad.update(line.strip()[:160] for line in f if 'PHP Startup' in line or 'PHP Fatal' in line)
    check('PHP has nothing to complain about', not bad, sorted(bad)[0] if bad else '')


main()
