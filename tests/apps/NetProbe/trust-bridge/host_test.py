"""Native Linux substitutes for the two guests; no QEMU or Apple code."""
from contextlib import ExitStack
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile
import time

from run import LIMIT, copy_frame, guest, launch, peer, sandbox_args


def command(exe, path, daemon, mounts, network=False):
    args = sandbox_args('daemon' if daemon else 'client') + ['--ro-bind', str(exe), '/test']
    for lib in launch['qemu_libraries'](exe):
        args += ['--ro-bind', lib, lib]
    args += mounts + ['--remount-ro', '/', '--setenv', 'IOSWINE_TRUST_BRIDGE_SOCK', path]
    if daemon:
        args += ['--setenv', 'IOSWINE_TRUST_LAUNCH', 'declare']
    elif not network:
        args += ['--setenv', 'IOSWINE_NO_DNSSD', '1']
    return args + ['/test']


def read_fixture(sock):
    data = bytearray()
    while buf := sock.recv(65536):
        data.extend(buf)
        assert len(data) <= LIMIT
    assert data[:4] == b'TB81' and data[32:36] == b'CPX@'
    assert struct.unpack_from('!I', data, 28)[0] == len(data) - 32
    return data


def damaged_reply(service, client, daemon_pid, mode):
    # Mutate an otherwise valid, correlated response from the isolated daemon.
    # Its token and padding distinguish it from the locally generated error.
    data = read_fixture(service)
    assert struct.unpack_from('!I', data, 12)[0] == 0x20000000
    if mode == 'truncated':
        del data[-1:]
    elif mode == 'oversize':
        struct.pack_into('!I', data, 28, 524289)
    elif mode == 'invalid-dictionary':
        data[40:44] = bytes(4)  # invalid CPX root, intact frame lengths
    elif mode == 'wrong-id':
        data[11] ^= 2
    elif mode == 'trailing-byte':
        data.append(0)
    else:
        raise AssertionError(mode)
    client.sendall(struct.pack('!4sI', b'TPI1', daemon_pid) + data)
    client.shutdown(socket.SHUT_WR)


def reordered_exchange(client, service, pid, daemon_pid, delivered_id):
    # Force daemon arrival order independently of scheduler timing, while
    # preserving the client's original request/reply correlation.
    client.settimeout(3)
    service.settimeout(3)
    request = read_fixture(client)
    original_id = request[4:12]
    struct.pack_into('!Q', request, 4, delivered_id)
    service.sendall(struct.pack('!4sI', b'TPI1', pid) + request)
    service.shutdown(socket.SHUT_WR)
    reply = read_fixture(service)
    assert reply[4:12] == request[4:12]
    reply[4:12] = original_id
    client.sendall(struct.pack('!4sI', b'TPI1', daemon_pid) + reply)
    client.shutdown(socket.SHUT_WR)

    # The same authenticated frame on a new connection must be dropped
    # before dispatching a second Mach request.
    with socket.socket(socket.AF_UNIX) as duplicate:
        duplicate.settimeout(3)
        duplicate.connect('private/daemon.sock')
        duplicate.sendall(struct.pack('!4sI', b'TPI1', pid) + request)
        duplicate.shutdown(socket.SHUT_WR)
        assert duplicate.recv(1) == b''


def check(directory, mode):
    with tempfile.TemporaryDirectory(dir=directory) as temp, ExitStack() as stack:
        state = Path(temp)
        old = Path.cwd()
        os.chdir(state)
        stack.callback(os.chdir, old)
        Path('private').mkdir()
        app_sock = stack.enter_context(socket.socket(socket.AF_UNIX))
        app_sock.bind('app.sock')
        app_sock.listen(4)
        app_sock.settimeout(5)
        cmd = command(directory/'daemon', '/private/daemon.sock', True, ['--bind', str(state/'private'), '/private'])
        if mode == 'death':
            cmd.append('die-with-request')
        dp, dns = stack.enter_context(guest(cmd, state/'daemon.log'))
        end = time.monotonic()+5
        while not Path('private/daemon.sock').is_socket():
            if dp.poll() is not None or time.monotonic()>end:
                raise AssertionError(Path('daemon.log').read_text())
            time.sleep(.01)
        network = mode == 'network'
        success = mode in ('live', 'network', 'reordered')
        mounts = ['--ro-bind', str(state/'app.sock'), '/app.sock']
        if network:
            (state/'hosts').write_text('127.0.0.1 localhost\n')
            mounts += ['--ro-bind', str(state/'hosts'), '/etc/hosts']
        cmd = command(directory/'client', '/app.sock', False, mounts, network=network)
        if not success:
            cmd.append(mode)
        ap, ans = stack.enter_context(guest(cmd, state/'client.log'))
        assert dns != ans
        try:
            relays = 4 if success else 0 if mode == 'audit-token' else 1
            pid = dpid = None
            for i in range(relays):
                conn, _ = app_sock.accept()
                with conn, socket.socket(socket.AF_UNIX) as ds:
                    ds.connect('private/daemon.sock')
                    pid, dpid = peer(conn, ans), peer(ds, dns)
                    assert pid != dpid
                    if mode == 'reordered':
                        reordered_exchange(conn, ds, pid, dpid, (2, 1, 4, 3)[i])
                        continue
                    if mode == 'invalid-request':
                        request = read_fixture(conn)
                        request[40:44] = bytes(4)  # daemon receives a malformed CPX dictionary
                        ds.sendall(struct.pack('!4sI', b'TPI1', pid) + request)
                        ds.shutdown(socket.SHUT_WR)
                    elif mode == 'daemon-unsupported-op':
                        request = read_fixture(conn)
                        needle = b'operation\x00\x00\x00' + struct.pack('<IQ', 0x4000, 8)
                        pos = request.index(needle)
                        request[pos + 16:pos + 24] = struct.pack('<Q', 0x71)
                        ds.sendall(struct.pack('!4sI', b'TPI1', pid) + request)
                        ds.shutdown(socket.SHUT_WR)
                    else:
                        copy_frame(conn, ds, pid, time.monotonic()+3)
                    if success or mode in ('death', 'invalid-request', 'daemon-unsupported-op', 'unsupported-op'):
                        copy_frame(ds, conn, dpid, time.monotonic()+3)
                    elif mode == 'timeout':
                        assert ap.wait(timeout=5) == 0  # client exits while reply is withheld
                    else:
                        damaged_reply(ds, conn, dpid, mode)
            assert ap.wait(timeout=5)==0
            if mode=='death':
                assert dp.wait(timeout=5)==70
            else:
                assert dp.poll() is None
            log = Path('daemon.log').read_text().splitlines()
            client_log = Path('client.log').read_text().splitlines()
            if mode == 'audit-token':
                assert not any(line.startswith('audit uid=501 ') for line in log)
                assert client_log.count('[trust-bridge] local service error') == 2
                assert '[trust-bridge] unsupported operation rejected locally' not in client_log
            else:
                expected_audits = {'live': 5, 'network': 5, 'reordered': 5, 'invalid-request': 0, 'daemon-unsupported-op': 0}.get(mode, 2)
                assert log.count(f'audit uid=501 pid={pid}') == expected_audits
            if mode == 'unsupported-op':
                assert client_log.count(f'audit uid=282 pid={dpid}') == 1
                assert client_log.count('[trust-bridge] unsupported operation rejected locally') == 1
                assert client_log.count('[trust-bridge] daemon reply delivered') == 1
                assert '[trust-bridge] local service error' not in client_log
            elif mode == 'daemon-unsupported-op':
                assert client_log.count('[trust-bridge] local service error') == 1
                assert '[trust-bridge] unsupported operation rejected locally' not in client_log
            elif success:
                assert client_log.count(f'audit uid=282 pid={dpid}') == 4
                assert ('client: stock DNS-SD returned localhost A before trust exchange' in client_log) == network
                for shape in ('inline body', 'whole OOL', 'data memory entries'):
                    assert log.count(f'[trust-bridge] Apple reply: {shape}') == 2
        except BaseException:
            for name in ('client.log','daemon.log'):
                if Path(name).exists(): print(Path(name).read_text(),file=sys.stderr)
            raise
        print(f'{directory.name}/{mode}: passed',flush=True)


def check_promoted(directory):
    exe = directory / 'promoted-client'
    if not exe.exists():
        return
    # 1. Inactive controls: unset and relative IOSWINE_TRUST_SOCK must not activate.
    for mode, env_val in (('unset', None), ('relative', 'relative.sock')):
        args = sandbox_args('client') + ['--ro-bind', str(exe), '/test']
        for lib in launch['qemu_libraries'](exe):
            args += ['--ro-bind', lib, lib]
        args += ['--remount-ro', '/', '--setenv', 'IOSWINE_NO_DNSSD', '1']
        if env_val is not None:
            args += ['--setenv', 'IOSWINE_TRUST_SOCK', env_val]
        args += ['/test', mode]
        with tempfile.TemporaryDirectory(dir=directory) as temp, ExitStack() as stack:
            log_path = Path(temp) / 'client.log'
            ap, _ = stack.enter_context(guest(args, log_path))
            assert ap.wait(timeout=5) == 0, log_path.read_text()
            assert f'promoted client ({mode}): trustd inactive as expected' in log_path.read_text()
        print(f'{directory.name}/promoted-{mode}: passed', flush=True)

    # 2. Active controls: live 4-shape exchange, unsupported-op + auditToken local reject, dead socket.
    for mode in ('live', 'unsupported-op', 'dead'):
        with tempfile.TemporaryDirectory(dir=directory) as temp, ExitStack() as stack:
            state = Path(temp)
            old = Path.cwd()
            os.chdir(state)
            stack.callback(os.chdir, old)
            Path('private').mkdir()
            app_sock = stack.enter_context(socket.socket(socket.AF_UNIX))
            app_sock.bind('app.sock')
            app_sock.listen(4)
            app_sock.settimeout(5)
            dcmd = command(directory / 'daemon', '/private/daemon.sock', True, ['--bind', str(state / 'private'), '/private'])
            dp, dns = stack.enter_context(guest(dcmd, state / 'daemon.log'))
            end = time.monotonic() + 5
            while not Path('private/daemon.sock').is_socket():
                if dp.poll() is not None or time.monotonic() > end:
                    raise AssertionError(Path('daemon.log').read_text())
                time.sleep(.01)
            ccmd = sandbox_args('client') + ['--ro-bind', str(exe), '/test']
            for lib in launch['qemu_libraries'](exe):
                ccmd += ['--ro-bind', lib, lib]
            if mode != 'dead':
                ccmd += ['--ro-bind', str(state / 'app.sock'), '/app.sock']
            ccmd += ['--remount-ro', '/', '--setenv', 'IOSWINE_NO_DNSSD', '1',
                     '--setenv', 'IOSWINE_TRUST_SOCK', '/nonexistent.sock' if mode == 'dead' else '/app.sock',
                     '/test', mode]
            ap, ans = stack.enter_context(guest(ccmd, state / 'client.log'))
            relays = 4 if mode == 'live' else 1 if mode == 'unsupported-op' else 0
            pid = dpid = None
            for _ in range(relays):
                conn, _ = app_sock.accept()
                with conn, socket.socket(socket.AF_UNIX) as ds:
                    ds.connect('private/daemon.sock')
                    pid, dpid = peer(conn, ans), peer(ds, dns)
                    copy_frame(conn, ds, pid, time.monotonic() + 3)
                    copy_frame(ds, conn, dpid, time.monotonic() + 3)
            assert ap.wait(timeout=5) == 0, Path('client.log').read_text()
            assert dp.poll() is None
            clog = Path('client.log').read_text().splitlines()
            dlog = Path('daemon.log').read_text().splitlines()
            if mode == 'live':
                assert clog.count(f'audit uid=282 pid={dpid}') == 4
                assert clog.count('[trust-bridge] daemon reply delivered') == 4
                assert clog.count('[trust-bridge] op=8 result=5') == 3
                assert clog.count('[trust-bridge] op=8 error=-4') == 1
                assert dlog.count(f'audit uid=501 pid={pid}') == 5
            elif mode == 'unsupported-op':
                assert clog.count('[trust-bridge] unsupported operation rejected locally') == 1
                assert clog.count('[trust-bridge] local service error') == 1
                assert clog.count('[trust-bridge] daemon reply delivered') == 1
                assert clog.count('[trust-bridge] op=8 error=-4') == 1
                assert clog.count(f'audit uid=282 pid={dpid}') == 1
                assert dlog.count(f'audit uid=501 pid={pid}') == 2
            else:
                assert clog.count('[trust-bridge] local service error') == 1
                assert not any(line.startswith('audit uid=501 ') for line in dlog)
        print(f'{directory.name}/promoted-{mode}: passed', flush=True)


if __name__ == '__main__':
    target = Path(sys.argv[1]).resolve()
    for case in ('live','reordered','network','unsupported-op','audit-token','daemon-unsupported-op','death','timeout','truncated','oversize','invalid-dictionary','invalid-request','wrong-id','trailing-byte'):
        check(target, case)
    check_promoted(target)
