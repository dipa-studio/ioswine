"""Exercise recorder staging with real DAC and two user-namespace UIDs; no adb."""
import os
import fcntl
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

import record


class StageTest(unittest.TestCase):
    def setUp(self):
        # Mapped root and shell in a private user namespace, not host root.
        self.tmp = tempfile.TemporaryDirectory(prefix='iw-stage-', dir='/tmp/opencode')
        self.addCleanup(self.tmp.cleanup)
        self.d = Path(self.tmp.name)
        self.d.chmod(0o711)
        self.base = self.d/'device'
        self.base.mkdir()
        os.chown(self.base, 2000, 2000)  # parent of the new stage may be shell-owned
        self.base.chmod(0o755)
        self.host = self.d/'host'
        self.host.mkdir()
        (self.host/'config.txt').write_text('ioswine recorder staging control\n')
        self.bin = self.d/'bin'
        self.bin.mkdir()
        su = self.bin/'su'
        su.write_text('#!/bin/sh\ntest "$1" = 2000 || exit 2\nshift\nexec setpriv --reuid=2000 --regid=2000 --clear-groups "$@"\n')
        su.chmod(0o755)
        # Reproduce mksh's CLOEXEC on high fd 9, then use the real flock.
        # With the old `flock -x 9` both acquisition and cleanup get EBADF.
        flock = self.bin/'flock'
        flock.write_text('#!/bin/sh\nexec 9>&-\nexec /usr/bin/flock "$@"\n')
        flock.chmod(0o755)
        self.enterContext(patch.dict(os.environ, PATH=f'{self.bin}:'+os.environ['PATH']))
        self.enterContext(patch.object(record, 'BASE', str(self.base)))
        self.enterContext(patch.object(record, 'dev', self.dev))
        self.tamper = None
        self.bad_pull = None

    def shell(self, *cmd, **kwargs):
        return subprocess.run(['su', '2000', *cmd], capture_output=True, **kwargs)

    def dev(self, op, target, local=None, *, timeout=12, script=None):
        if op == 'root':
            self.assertEqual(target, 'sh -s')
            p = subprocess.run(['sh', '-s'], input=script, text=True, capture_output=True, timeout=timeout)
            if p.returncode:
                raise ValueError(p.stdout+p.stderr)
            return p.stdout+'[exit 0]\n'
        if op == 'push':
            dest = self.base/local
            self.assertEqual(dest.parent.stat().st_uid, 2000)
            self.assertNotEqual(self.shell('test', '-x', str(dest.parent.parent/'work')).returncode, 0)
            data = Path(target).read_bytes()
            if dest.name == self.tamper:
                data = b'echo tampered\n'
            self.shell('sh', '-c', 'cat > "$1" && chmod 755 "$1"', 'push', str(dest), input=data, check=True)
        else:
            self.assertEqual(op, 'pull')
            path = Path(target)
            for p in (path, path.parent, path.parent.parent):
                self.assertEqual(p.stat().st_uid, 0)
                self.assertNotEqual(self.shell('test', '-w', str(p)).returncode, 0)
            self.assertNotEqual(self.shell('test', '-r', str(path.parent/'record-device.sh')).returncode, 0)
            self.assertEqual(path.stat().st_mode & 0o777, 0o440)
            self.assertEqual(path.stat().st_gid, 2000)
            Path(local).write_bytes(self.shell('cat', str(path), check=True).stdout)
            if self.bad_pull == 'corrupt':
                Path(local).write_text('incomplete')
            if self.bad_pull == 'interrupt':
                raise OSError('interrupted pull')

    def smoke(self):
        record.transfer(self.host, ('stage-smoke',), 0, ('stage-ok.txt',))

    def test_permissions(self):
        self.smoke()
        self.assertEqual((self.host/'stage-ok.txt').read_text(), (self.host/'config.txt').read_text())
        self.assertEqual(list(self.base.iterdir()), [])

    def test_digest_and_short_pull_cleanup(self):
        for self.tamper in record.INPUTS:
            with self.subTest(file=self.tamper), self.assertRaisesRegex(ValueError, 'FAILED'):
                self.smoke()
            self.assertEqual(list(self.base.iterdir()), [])
        self.tamper = None
        self.bad_pull = 'corrupt'
        with self.assertRaisesRegex(ValueError, 'partial or replaced'):
            self.smoke()
        self.bad_pull = 'interrupt'
        with self.assertRaisesRegex(OSError, 'interrupted pull'):
            self.smoke()
        self.assertEqual(list(self.base.iterdir()), [])
        self.assertEqual(list(self.host.iterdir()), [self.host/'config.txt'])

    def test_sigterm(self):
        # The remote Perfetto stand-in stays alive independently of the host
        # client. The same recorder cancels only that child, then removes work.
        fake = self.bin/'perfetto'
        fake.write_text('#!/bin/sh\nexec sleep 300\n')
        fake.chmod(0o755)
        pidof = self.bin/'pidof'
        pidof.write_text(f'#!/bin/sh\necho {os.getpid()}\n')
        pidof.chmod(0o755)
        child = os.fork()
        if not child:
            signal.pthread_sigmask(signal.SIG_UNBLOCK, record.INTERRUPTS)
            signal.signal(signal.SIGTERM, record.interrupted)
            try:
                record.transfer(self.host, ('private-virtual', os.getppid(),60,'ioswine-metal-0000000000000001'),60,record.OUTPUTS)
            except record.RecordingInterrupted:
                os._exit(0)
            except BaseException:
                os._exit(3)
            os._exit(4)
        started = False
        for _ in range(200):
            if list(self.base.glob('*/work/perfetto.log')):
                started = True
                break
            time.sleep(.025)
        try:
            if started:
                # The flock utility exited already. The *parent's* fd 9 must
                # still prevent a separate open from locking this same file.
                with next(self.base.glob('*/work/lock')).open('rb') as lock:
                    with self.assertRaises(BlockingIOError):
                        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.kill(child, signal.SIGTERM)
            _, status = os.waitpid(child, 0)
        self.assertTrue(started)
        self.assertEqual(os.waitstatus_to_exitcode(status), 0)
        self.assertEqual(list(self.base.iterdir()), [])


if __name__ == '__main__':
    if os.getuid() != 0:
        os.execvp('unshare', ['unshare', '--user', '--map-auto', '--map-root-user', sys.executable, *sys.argv])
    if Path('/proc/self/uid_map').read_text().splitlines()[0].split()[1] == '0':
        sys.exit('Run this test as a regular user with subordinate UID/GID mappings, not host root.')
    unittest.main()
