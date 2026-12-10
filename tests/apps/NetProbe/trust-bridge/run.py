"""Two isolated PC guests under one outer qhost lock. Only public DER enters NetProbe."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[4]
BUILD = ROOT / 'build'
OUT = BUILD / 'trust-bridge'
launch = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'trust-launch/run.py'))
LIMIT = 32 + 512 * 1024
RESULT = re.compile(r'^NetProbe: SecTrustEvaluateWithError accepted=(\d+) domain=(\S+) code=(-?\d+)$', re.M)


def sandbox_args(role):
    uid = '282' if role == 'daemon' else '501'
    return ['bwrap', '--unshare-all', '--unshare-user', '--uid', uid, '--gid', uid, '--cap-drop', 'ALL',
            '--disable-userns', '--new-session', '--die-with-parent', '--clearenv', '--proc', '/proc',
            '--remount-ro', '/proc', '--dev', '/dev']


def sandbox(qemu, role, state, files, env, command):
    args = sandbox_args(role)
    if role == 'network':  # only the fixture's real URLSession uses the host network
        args.append('--share-net')
    dylib = 'daemon.dylib' if role == 'daemon' else 'client.dylib'
    mounts = [(qemu, '/qemu'), (BUILD / 'ioswine-loader', '/loader'), (OUT / dylib, '/kernel'),
              (BUILD / 'dsc/tls_sites.bin', '/tls'), (BUILD / 'sysroot-23G90', '/sysroot'),
              (ROOT / 'vendor-local/23G90__iPhone17,3', '/dsc'), *files]
    mounts += [(p, p) for p in launch['qemu_libraries'](qemu)]
    if Path('/etc/ld.so.cache').is_file():
        mounts.append(('/etc/ld.so.cache', '/etc/ld.so.cache'))
    for src, dst in mounts:
        args += ['--ro-bind', str(src), str(dst)]
    args += ['--bind', str(state), '/private/var', '--symlink', 'private/var', '/var', '--symlink', 'var/tmp', '/tmp',
             '--remount-ro', '/', '--chdir', '/']
    base = {'QEMU_CPU': 'max', 'IOSWINE_SYSROOT': '/sysroot', 'IOSWINE_TLS': '/tls', 'IOSWINE_LSK': '/kernel',
            'IOSWINE_DSC': '/dsc/dyld_shared_cache_arm64e', 'TMPDIR': '/var/tmp/', 'HOME': '/var/db/home',
            'CFFIXED_USER_HOME': '/var/db/home', 'IOSWINE_TRUST_BRIDGE_SOCK': '/var/run/bridge.sock'}
    for key, val in (base | env).items():
        args += ['--setenv', key, val]
    return args + ['/qemu', *command]


@contextmanager
def guest(command, log):
    with log.open('wb') as output, tempfile.TemporaryFile() as info:
        args = command[:1] + ['--info-fd', str(info.fileno())] + command[1:]
        proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=output, stderr=output, pass_fds=(info.fileno(),))
        try:
            end = time.monotonic() + 8
            while time.monotonic() < end:
                data = os.pread(info.fileno(), 4096, 0)
                if data.rstrip().endswith(b'}'):
                    break
                if proc.poll() is not None:
                    raise RuntimeError(f'bwrap exited {proc.returncode}: {log}')
                time.sleep(.025)
            else:
                raise TimeoutError(f'no bwrap namespace receipt: {log}')
            yield proc, json.loads(data)['pid-namespace']
        finally:
            if proc.poll() is None:
                proc.kill()  # --die-with-parent, separate PID namespace per guest
            proc.wait(timeout=5)


def peer(sock, namespace):
    pid, uid, gid = struct.unpack('3i', sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    if (uid, gid) != (os.geteuid(), os.getegid()) or pid <= 1 or os.stat(f'/proc/{pid}/ns/pid').st_ino != namespace:
        raise PermissionError('Unix peer does not belong to the launched sandbox')
    return pid


def copy_frame(src, dst, pid, end):
    # The audit prelude is produced by the supervisor, never passed through
    # from a guest. One half-close-terminated frame in each direction.
    def set_deadline(sock):
        remaining = end - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('frame deadline')
        sock.settimeout(remaining)

    set_deadline(dst)
    dst.sendall(struct.pack('!4sI', b'TPI1', pid))
    total = 0
    while True:
        set_deadline(src)
        buf = src.recv(min(65536, LIMIT + 1 - total))
        if not buf:
            break
        total += len(buf)
        if total > LIMIT:
            raise ValueError('frame exceeds 512 KiB budget')
        set_deadline(dst)
        dst.sendall(buf)
    dst.shutdown(socket.SHUT_WR)


def activated(path):
    if not path.exists():
        return False
    trace = path.read_bytes()
    # QEMU's exec records (not the translator's IN listing), main CPU 0.
    pcs = re.findall(rb'^Trace 0: [^\n]*?\[[^/]+/([0-9a-f]+)/', trace, re.M)
    return [int(x, 16) for x in pcs if int(x, 16) in (0x10002913c, 0x1835c5da4)][:2] == [0x10002913c, 0x1835c5da4]


def arm(qemu, stage, public, name, mode, expect):
    work = Path(name).absolute()
    for role in ('daemon', 'app'):
        for sub in ('run', 'tmp', 'db/home/Documents', 'db/home/Library/Preferences', 'db/home/Library/Caches',
                    'db/home/Library/SharedResources', 'db/home/Library/Application Support'):
            (work / role / sub).mkdir(parents=True, mode=0o700, exist_ok=True)
    (work / 'daemon/protected/trustd').mkdir(parents=True, mode=0o700)
    bundle = launch['BUNDLE']
    files = [(stage / 'usr/libexec/trustd', '/usr/libexec/trustd'), (stage / bundle, '/' + str(bundle))]
    if (BUILD / 'sysroot-23G90' / bundle).is_dir():
        files.append((stage / bundle, '/sysroot/' + str(bundle)))
    daemon = sandbox(qemu, 'daemon', work / 'daemon', files, {'IOSWINE_TRUST_LAUNCH': 'declare'},
                     ['-d', 'in_asm,exec,nochain', '-dfilter', '0x10002912c..0x100029140,0x1835c5da4+4',
                      '-D', '/var/pc.log', '/loader', '/usr/libexec/trustd'])
    # Relative host-side socket names also work in deeply nested worktrees.
    server_addr = f'{name}/daemon/run/bridge.sock'
    entry = f'{name}/app.sock'
    with guest(daemon, work/'trustd.log') as (dp, dns), socket.socket(socket.AF_UNIX) as listener:
        end = time.monotonic()+90
        while not (Path(server_addr).is_socket() and activated(work/'daemon/pc.log')):
            if dp.poll() is not None or time.monotonic() >= end:
                raise RuntimeError(f'{name}: daemon not ready; see trustd.log and daemon/pc.log')
            time.sleep(.05)
        listener.bind(entry)
        listener.listen(4)
        listener.settimeout(.1)
        network = mode == 'urlsession-public'
        app_files = [(BUILD/'tests/apps/NetProbe.app', '/NetProbe.app'), (Path(entry).absolute(), '/client.sock')]
        app_env = {'IOSWINE_TRUST_BRIDGE_SOCK': '/client.sock', 'IOSWINE_NET_FIXTURE_PROBE': mode}
        if network:
            app_files.extend([(Path('/etc/resolv.conf').resolve(strict=True), '/etc/resolv.conf'),
                              (Path('/etc/hosts'), '/etc/hosts')])
        else:
            app_env['IOSWINE_NO_DNSSD'] = '1'  # offline certificate inputs only
            inputs = ('public-chain.plist',) if mode.startswith('trust-public') else ('leaf.der', 'ca.der')
            app_files.extend((public/f, '/certs/'+f) for f in inputs)
            app_env['IOSWINE_NET_FIXTURE_CERTS'] = '/certs'
        app = sandbox(qemu, 'network' if network else 'client', work/'app', app_files, app_env,
                      ['/loader', '/NetProbe.app/NetProbe'])
        receipts = 0
        with guest(app, work/'app.log') as (ap, ans):
            end = time.monotonic()+(90 if network else 60)
            while ap.poll() is None:
                if time.monotonic() >= end:
                    raise TimeoutError(f'{name}: client deadline')
                try:
                    client, _ = listener.accept()
                except TimeoutError:
                    continue
                with client, socket.socket(socket.AF_UNIX) as service:
                    try:
                        service.settimeout(20)
                        service.connect(server_addr)
                        client_pid, daemon_pid = peer(client, ans), peer(service, dns)
                        deadline = min(end, time.monotonic()+20)
                        copy_frame(client, service, client_pid, deadline)
                        copy_frame(service, client, daemon_pid, deadline)
                        receipts += 1
                    except (OSError, ValueError) as exc:
                        print(f'{name}: relay closed: {exc}', flush=True)
        log = (work/'app.log').read_text(errors='replace')
        if network:
            daemon_log = (work/'trustd.log').read_text(errors='replace')
            print(f'{name}: rc={ap.returncode} exchanges={receipts}', flush=True)
            if not (ap.returncode == 0 and receipts and dp.poll() is None and
                    '[trust-bridge] Apple reply:' in daemon_log and '[trust-bridge] daemon reply delivered' in log and
                    'NetProbe: http status=200 path=/todos/1' in log and 'NetProbe: public HTTPS body OK (83 exact bytes)' in log):
                raise RuntimeError(f'{name}: live URLSession gate failed; see {work}/app.log')
            return
        results = RESULT.findall(log)
        print(f'{name}: {results} rc={ap.returncode} exchanges={receipts}', flush=True)
        if (not receipts or '[trust-bridge] daemon reply delivered' not in log or len(results)!=1 or
            not any(results[0] == item for item in expect) or ap.returncode != (0 if results[0][0]=='1' else 25) or
            dp.poll() is not None or '[trust-bridge] Apple reply:' not in (work/'trustd.log').read_text(errors='replace')):
            raise RuntimeError(f'{name}: policy gate failed')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('stage', type=Path)
    p.add_argument('--expired-certs', type=Path, help='optional matching localhost leaf (expired) and valid public test CA')
    p.add_argument('--public-chain', type=Path, help='directory with public-chain.plist from public_chain.py')
    p.add_argument('--live-https', action='store_true', help='also fetch the public fixture via guest URLSession')
    p.add_argument('--case', action='append', help='run just the named case; repeat to select several')
    args = p.parse_args()
    sys.path.insert(0, str(ROOT/'tools'))
    from qhost_lock import inherited
    if not inherited():
        p.error('run under tools/qhost_lock.py')
    stage = args.stage.resolve(strict=True)
    if not stage.is_relative_to((ROOT/'vendor-local').resolve()) or hashlib.sha256((stage/'usr/libexec/trustd').read_bytes()).hexdigest()!=launch['TRUSTD_SHA']:
        p.error('expected pinned 23G90 trustd under vendor-local')
    bundle = stage / launch['BUNDLE']
    if len(list((bundle/'Anchors').glob('*.cer'))) != 290 or not all((bundle/n).is_file() for n in
            ('Info.plist','Anchors.plist','certsIndex.data','certsTable.data','valid.sqlite3','CertificatePinning.plist','TrustedCTLogs.plist')):
        p.error('complete pinned Certificates.bundle required')
    qemu = Path(os.environ.get('QEMU', Path.home()/'bin/qemu-aarch64-ios')).resolve(strict=True)
    expired = args.expired_certs.resolve(strict=True) if args.expired_certs else None
    chain = args.public_chain.resolve(strict=True) if args.public_chain else None
    if chain and not (chain / 'public-chain.plist').is_file():
        p.error('missing public-chain.plist')
    out = Path(tempfile.mkdtemp(dir=OUT, prefix='live-'))
    public = out/'public'
    print(f'logs: {out}', flush=True)
    subprocess.run([sys.executable, '-B', ROOT/'tests/apps/NetProbe/https_fixture.py', '--self-test', '--named',
                    '--export-certs', public], check=True)
    os.chdir(out)
    cases = [('trust-ca','trust-ca',public,[('1','(none)','0')]),
             ('trust-wrong-name','trust-wrong-name',public,[('0','NSOSStatusErrorDomain','-67602')]),
             ('trust-default','trust-default',public,[('0','NSOSStatusErrorDomain',c) for c in ('-25318','-67843')])]
    if expired:
        cases.append(('expired','trust-ca',expired,[('0','NSOSStatusErrorDomain','-67818')]))
    if args.live_https:
        cases.append(('urlsession-public', 'urlsession-public', None, None))
    if chain:
        for mode, expected in [('trust-public', [('1','(none)','0')]),
                               ('trust-public-wrong-name', [('0','NSOSStatusErrorDomain','-67602')]),
                               ('trust-public-expired', [('0','NSOSStatusErrorDomain','-67818')]),
                               ('trust-public-incomplete', [('0','NSOSStatusErrorDomain','-25318')])]:
            cases.append((mode, mode, chain, expected))
    if args.case:
        missing = set(args.case) - {c[0] for c in cases}
        if missing:
            p.error(f'unknown or unavailable cases: {sorted(missing)}')
        cases = [case for case in cases if case[0] in args.case]
    success = True
    for name, mode, certs, expected in cases:
        try:
            arm(qemu, stage, certs, name, mode, expected)
        except (RuntimeError, OSError, ValueError) as exc:
            print(f'FAIL: {exc}', file=sys.stderr)
            success = False
    return 0 if success else 1


if __name__ == '__main__':
    sys.exit(main())
