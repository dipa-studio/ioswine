"""Run the real probe and storage executable on ordinary host fixture files."""
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[4]
SRC = ROOT / 'android/surface/src/server'


class StorageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = ROOT / 'build/tmp'
        scratch.mkdir(parents=True, exist_ok=True)
        temporary = tempfile.TemporaryDirectory(dir=scratch)
        cls.addClassCleanup(temporary.cleanup)
        cls.fixture = Path(temporary.name)
        tools = cls.fixture / 'bin'
        tools.mkdir()
        cls.env = {**os.environ, 'PATH': str(tools) + ':' + os.environ['PATH']}
        lib = cls.fixture / 'installed apk/lib/arm64'
        lib.mkdir(parents=True)
        cls.helper = lib / 'libioswine-storage.so'
        cc = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O2', '-Wall', '-Wextra',
              '-Werror', *shlex.split(os.environ.get('CFLAGS', ''))]
        cls.session = cls.fixture / 'session'
        subprocess.run([*cc, '-DISWS_STORAGE_HELPER', f'-DISWS_TEST_SESSION_DIR="{cls.session}"',
                        SRC / 'sysinfo.c', '-o', cls.helper], check=True)
        cls.driver = tools / 'probe'
        driver = cls.fixture / 'probe.c'
        driver.write_text('''#include "sysinfo.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "stop")) {
        char mode[128];
        int rc = isws_stop_loader(mode, sizeof(mode));
        printf("%d %s", rc, mode);
        return 0;
    }
    if (argc == 3) { /* purge <app> */
        int64_t freed = -2;
        int rc = isws_purge_app_cache((isws_app_t)atoi(argv[2]), &freed);
        printf("%d %" PRId64, rc, freed);
        return 0;
    }
    if (argc != 2) return 1;
    isws_sysinfo_t s;
    isws_sysinfo_collect(&s, (isws_app_t)atoi(argv[1]));
    printf("%d %d %d %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64,
           s.root_available, s.loader_running, s.storage_app, s.bundle_kb,
           s.persistent_kb, s.purgeable_kb, s.shared_runtime_kb, s.data_avail_kb);
    return 0;
}
''')
        subprocess.run([*cc, '-I', SRC, driver, SRC / 'sysinfo.c', '-o', cls.driver], check=True)
        # Never execute su or a device command. Only the storage command runs,
        # as the invoking user, using the host mirror and a fake package manager.
        mocks = {
            'su': '''[ "$1" = -c ] || exit 2
case "$2" in
*--session-status*) printf 'ROOT=1\\nPID=42\\nDF_DATA=dev 200 150 50 75%% /data\\n';;
*libioswine-storage.so*)
    if [ -f stall ]; then
        printf 'PRIVATE_KB=9999\\n'
        exec sleep 30 >/dev/null 2>&1
    fi
    exec /bin/sh -c "$2";;
*) printf 'ROOT=1\\nPID=42\\nDF_DATA=dev 200 150 50 75%% /data\\nBUNDLE_KB=9999\\n';;
esac''',
            'pm': '''[ "$1 $2" = 'path org.ioswine.surface' ] || exit 2
printf 'package:%s/installed apk/base.apk\\n' "$PWD"''',
            'setenforce': '''[ "$1" = 1 ] && [ ! -e deny-enforce ] || exit 1
echo Enforcing > mode''',
            'getenforce': '''cat mode''',
        }
        for name, body in mocks.items():
            script = tools / name
            script.write_text('#!/bin/sh\n' + body + '\n')
            script.chmod(0o755)

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=self.fixture)
        self.addCleanup(temporary.cleanup)
        self.mirror = Path(temporary.name)
        (self.mirror / 'installed apk').symlink_to(self.fixture / 'installed apk')
        self.base = self.mirror / 'ioswine'
        self.base.mkdir()

    def probe(self, app, failed=False):
        result = subprocess.check_output([self.driver, str(app)], cwd=self.mirror,
                                         env=self.env, text=True, timeout=8)
        root, running, owner, bundle, private, purgeable, shared, free = map(int, result.split())
        self.assertEqual((root, running, free), (1, 1, 50))  # including a mid-run refresh
        self.assertEqual(owner, app if not failed and app in range(3) else 3)
        return (bundle, private, purgeable, shared)

    def test_session_stop_targets_verified_processes(self):
        # Actual /proc identities and signals, with temporary host paths only.
        def sleeper(path, ignore_term=False):
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(shutil.which('sleep'), path)
            path.chmod(0o755)
            p = subprocess.Popen([path, '60'], preexec_fn=(lambda: signal.signal(signal.SIGTERM, signal.SIG_IGN))
                                 if ignore_term else None)
            self.addCleanup(p.wait)
            self.addCleanup(p.kill)
            return p

        loader = sleeper(self.session / 'ioswine-loader')
        helper = sleeper(self.session / '.iwm.12345678/helper', ignore_term=True)
        broker = sleeper(self.session / '.iwt.12345678/broker.test')
        unrelated = sleeper(self.mirror / 'ioswine-loader')
        app = sleeper(self.session / 'Decoy.app/helper')
        report = subprocess.check_output([self.helper, '--session-status'], text=True).splitlines()
        self.assertTrue(any(line.startswith('SESSION_AGE=') and int(line.split('=')[1]) >= 0 for line in report))
        self.assertCountEqual([line for line in report if not line.startswith('SESSION_AGE=')],
                              [f'PID={loader.pid}', f'METAL_PID={helper.pid}', f'TRUST_PID={broker.pid}'])
        (self.mirror / 'mode').write_text('Permissive\n')
        (self.session / 'last-run.log').write_text('=== ioswine launch start=1 app=aidoku ===\n')
        def stop():
            return subprocess.check_output([self.driver, 'stop'], env=self.env, cwd=self.mirror, text=True, timeout=7)
        self.assertEqual(stop(), '0 Enforcing')
        self.assertEqual(loader.wait(2), -signal.SIGTERM)
        self.assertEqual(broker.wait(2), -signal.SIGTERM)
        self.assertEqual(helper.wait(2), -signal.SIGKILL)
        self.assertIsNone(unrelated.poll())
        self.assertIsNone(app.poll())
        # The killed session's private trees go; unrelated directories stay.
        self.assertFalse((self.session / '.iwm.12345678').exists())
        self.assertFalse((self.session / '.iwt.12345678').exists())
        self.assertTrue((self.session / 'Decoy.app/helper').exists())
        log = (self.session / 'last-run.log').read_text()
        self.assertIn('session-stop: SIGKILLed 1 process after 2000 ms\n', log)
        self.assertIn('session-stop: removed 2 stale session directories\n', log)
        (self.mirror / 'deny-enforce').touch()
        (self.mirror / 'mode').write_text('Permissive\n')
        self.assertEqual(stop(), '-1 Permissive')

    def launch_script(self, body):
        shell = self.session / 'test-sh'
        if not shell.exists():
            shutil.copy(shutil.which('sh'), shell)
        script = self.session / 'launch.sh'
        script.write_text(body)
        p = subprocess.Popen([shell, script], cwd=self.session, stdout=subprocess.PIPE, text=True,
                             start_new_session=True)
        self.addCleanup(p.stdout.close)
        self.addCleanup(p.wait)
        def cleanup(group=p.pid):
            try:
                os.killpg(group, signal.SIGKILL)
            except ProcessLookupError:
                pass
        self.addCleanup(cleanup)
        self.assertEqual(p.stdout.readline(), 'ready\n')
        return p

    def test_stop_waits_for_launcher_teardown(self):
        # launch.sh's EXIT trap owns the teardown; Stop must not SIGKILL it mid-way.
        run = self.session / '.iwt.Teardown'
        run.mkdir()
        p = self.launch_script('trap \'sleep 0.8; rm -rf .iwt.Teardown; echo done > teardown; exit 143\' TERM\n'
                               'echo ready\nwhile :; do sleep 0.05; done\n')
        start = time.monotonic()
        subprocess.run([self.helper, '--session-stop'], check=True, timeout=5)
        self.assertLess(time.monotonic() - start, 1.9)
        self.assertEqual(p.wait(1), 143)
        self.assertEqual((self.session / 'teardown').read_text(), 'done\n')
        self.assertFalse(run.exists())
        (self.session / 'teardown').unlink()

    def test_stop_kills_hung_launcher_and_late_helper(self):
        # A launcher stuck in its teardown, which starts a helper after TERM,
        # is killed after the grace; its trees are then swept, never links.
        helper = self.session / '.iwm.LateHelp/helper'
        helper.parent.mkdir()
        shutil.copyfile(shutil.which('sleep'), helper)
        helper.chmod(0o755)
        stale = self.session / '.iwt.Stale001'
        (stale / 'daemon/private/var').mkdir(parents=True)
        (stale / 'daemon/loader').write_text('x')
        for d in (stale / 'daemon/private', stale / 'daemon'):
            d.chmod(0o555)
        outside = self.fixture / 'outside'
        outside.mkdir(exist_ok=True)
        (outside / 'keep').write_text('keep')
        (self.session / '.iwm.LinkLink').symlink_to(outside)
        (self.session / '.iwm.short').mkdir()
        self.addCleanup(lambda: shutil.rmtree(self.session / '.iwm.short', ignore_errors=True))
        self.addCleanup(lambda: (self.session / '.iwm.LinkLink').unlink(missing_ok=True))
        (self.session / 'last-run.log').write_text('=== ioswine launch start=1 app=aidoku ===\n')
        p = self.launch_script(f'trap \'"{helper}" 60 & echo $! > late; while :; do sleep 1; done\' TERM\n'
                               'echo ready\nwhile :; do sleep 0.05; done\n')
        start = time.monotonic()
        subprocess.run([self.helper, '--session-stop'], check=True, timeout=5)
        elapsed = time.monotonic() - start
        self.assertGreater(elapsed, 1.9)
        self.assertLess(elapsed, 3.5)
        self.assertEqual(p.wait(1), -signal.SIGKILL)
        late = int((self.session / 'late').read_text())
        (self.session / 'late').unlink()
        self.assertFalse(Path(f'/proc/{late}').exists() and
                         Path(f'/proc/{late}/stat').read_text().split(') ')[1][0] != 'Z')
        self.assertFalse(helper.parent.exists())
        self.assertFalse(stale.exists())
        self.assertTrue((self.session / '.iwm.LinkLink').is_symlink())
        self.assertEqual((outside / 'keep').read_text(), 'keep')
        self.assertTrue((self.session / '.iwm.short').is_dir())
        log = (self.session / 'last-run.log').read_text()
        self.assertIn('(launch.sh teardown incomplete)', log)
        self.assertIn('removed 2 stale session directories', log)
        # Pressing Stop again with nothing left is a quiet no-op.
        subprocess.run([self.helper, '--session-stop'], check=True, timeout=5)
        self.assertEqual((self.session / 'last-run.log').read_text(), log)

    def test_stop_during_candidate_hash(self):
        candidate = self.session / 'classic-gpu' / ('a' * 64)
        candidate.mkdir(parents=True)
        shell = self.session / 'test-sh'
        shutil.copy(shutil.which('sh'), shell)
        # A slow sha256sum -c SHA256SUMS at the same cwd as launch.sh's
        # preflight. An independent checker has identical argv, exe and cwd.
        src = self.fixture / 'slow.c'
        src.write_text('#include <stdio.h>\n#include <unistd.h>\nint main(void){puts("ready");fflush(stdout);pause();return 0;}')
        sha = self.session / 'sha256sum'
        subprocess.run([os.environ.get('CC', 'cc'), src, '-o', sha], check=True)
        script = self.session / 'launch.sh'
        script.write_text('trap "echo stopped > trap-ran; exit 0" TERM\n"$1" -c SHA256SUMS\nexit 1\n')
        jobs = []
        for cmd in ([shell, script, sha], [sha, '-c', 'SHA256SUMS']):
            p = subprocess.Popen(cmd, cwd=candidate, stdout=subprocess.PIPE, text=True, start_new_session=True)
            jobs.append(p)
            self.addCleanup(p.stdout.close)
            self.addCleanup(p.wait)
            def cleanup(group=p.pid):
                try:
                    os.killpg(group, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            self.addCleanup(cleanup)
            self.assertEqual(p.stdout.readline(), 'ready\n')
        self.assertIn(f'SCRIPT_PID={jobs[0].pid}', subprocess.check_output([self.helper, '--session-status'], text=True))
        subprocess.run([self.helper, '--session-stop'], check=True, timeout=5)
        self.assertEqual(jobs[0].wait(timeout=1), 0)
        self.assertEqual((candidate / 'trap-ran').read_text(), 'stopped\n')
        self.assertIsNone(jobs[1].poll())

    def test_separate_usage(self):
        for app in ('Aidoku', 'Yattee', 'Feather'):
            bundle = self.base / (app + '.app')
            bundle.mkdir()
            (bundle / app).write_bytes(b'b' * (16384 * len(app)))
            home = self.base / 'home' / app.lower()
            (home / 'Documents').mkdir(parents=True)
        dsc = self.base / 'dsc'
        dsc.mkdir()
        (dsc / 'cache').write_bytes(b's' * 131072)
        runtime = self.base / 'ioswine-loader'
        runtime.write_bytes(b'l' * 8192)
        shared = sum(p.stat().st_blocks for p in (runtime, dsc, dsc / 'cache')) // 2
        old = [self.probe(app) for app in range(3)]
        for app, name in enumerate(('Aidoku', 'Yattee', 'Feather')):
            directory = self.base / (name + '.app')
            self.assertEqual(old[app][0], (directory.stat().st_blocks +
                                           (directory / name).stat().st_blocks) // 2)
            self.assertEqual(old[app][2:], (0, shared))

        home = self.base / 'home/feather'
        cache = home / 'Library/Caches'
        cache.mkdir(parents=True)
        tmp = home / 'tmp'
        tmp.mkdir()
        before = self.probe(2)
        book = home / 'Documents/chapter\nPRIVATE_KB=9999'
        book.write_bytes(b'd' * 65536)
        cachefile = cache / 'page'
        cachefile.write_bytes(b'c' * 32768)
        tmpfile = tmp / 'partial'
        tmpfile.write_bytes(b't' * 16384)
        # One inode spanning both classes belongs to persistent data, and
        # two names for one cache inode cannot both contribute disk blocks.
        os.link(book, cache / 'also in Documents')
        os.link(cachefile, cache / 'second name')
        after = self.probe(2)
        self.assertEqual(after[1] - before[1], book.stat().st_blocks // 2)
        self.assertEqual(after[2] - before[2], (cachefile.stat().st_blocks + tmpfile.stat().st_blocks) // 2)
        self.assertEqual(after[0::3], before[0::3])
        self.assertEqual(old[:2], [self.probe(0), self.probe(1)])
        for path in cache.iterdir():
            path.unlink()
        cleared = self.probe(2)
        self.assertEqual(after[2] - cleared[2], 32)
        self.assertEqual(cleared[:2], after[:2])
        tmpfile.unlink()
        self.assertEqual(self.probe(2)[2], before[2])
        book.unlink()
        self.assertEqual(self.probe(2), before)
        self.assertEqual(old[:2], [self.probe(0), self.probe(1)])

    def test_persistent_roots(self):
        home = self.base / 'home/aidoku'
        home.mkdir(parents=True)
        self.assertEqual(self.probe(0), (-1, 0, 0, -1))
        (home / 'unrelated').write_bytes(b'x' * 65536)
        documents = home / 'Documents'
        documents.mkdir()
        downloads = documents / 'tmp'  # only the home-level tmp is purgeable
        downloads.mkdir()
        library = home / 'Library'
        prefs = library / 'Preferences'
        prefs.mkdir(parents=True)
        plist = prefs / 'prefs.plist'
        plist.write_bytes(b'p' * 8192)
        plist.chmod(0)  # counting allocated blocks does not require a content read
        persistent = sum(p.stat().st_blocks for p in (documents, downloads, library, prefs, plist)) // 2
        self.assertEqual(self.probe(0), (-1, persistent, 0, -1))

    def test_shared_runtime_counted_once(self):
        dsc = self.base / 'dsc'
        dsc.mkdir()
        root = self.base / 'root'
        root.mkdir()
        cache = dsc / 'dyld_shared_cache_arm64e'
        cache.write_bytes(b'c' * 65536)
        os.link(cache, root / 'same-cache')
        components = [dsc, cache, root]
        for name in ('ioswine-loader', 'libsystem_kernel.dylib', 'tls_sites.bin'):
            path = self.base / name
            path.write_bytes(b'r' * 8192)
            components.append(path)
        shared = sum(p.stat().st_blocks for p in components) // 2
        for app, name in enumerate(('Aidoku', 'Yattee', 'Feather')):
            bundle = self.base / (name + '.app')
            bundle.mkdir()
            cache_dir = self.base / 'home' / name.lower() / 'Library/Caches'
            cache_dir.mkdir(parents=True)
            os.link(cache, bundle / 'linked-runtime')
            os.link(cache, cache_dir / 'linked-runtime')
            self.assertEqual(self.probe(app), (bundle.stat().st_blocks // 2,
                                              cache_dir.parent.stat().st_blocks // 2,
                                              cache_dir.stat().st_blocks // 2, shared))

    def test_missing_and_links(self):
        self.assertEqual(self.probe(0), (-1, -1, -1, -1))
        self.assertEqual(self.probe(12), (-1, -1, -1, -1))
        external = self.mirror / 'unrelated'
        external.mkdir()
        (external / 'large').write_bytes(b'x' * 1048576)
        (self.base / 'Aidoku.app').symlink_to(external)
        (self.base / 'home').symlink_to(external)
        (external / 'aidoku').mkdir()
        (self.base / 'dsc').symlink_to(external)
        self.assertEqual(self.probe(0), (-1, -1, -1, -1))
        (self.base / 'home').unlink()
        homes = self.base / 'home'
        homes.mkdir()
        (homes / 'aidoku').symlink_to(external)
        self.assertEqual(self.probe(0), (-1, -1, -1, -1))
        home = homes / 'yattee'
        home.mkdir()
        (home / 'Library').symlink_to(external)
        (home / 'tmp').symlink_to(external)
        os.mkfifo(home / 'pipe')
        values = self.probe(1)
        self.assertEqual(values[1], (home / 'Library').lstat().st_blocks // 2)
        self.assertEqual(values[2], (home / 'tmp').lstat().st_blocks // 2)
        docs = home / 'Documents'
        docs.mkdir()
        internal_link = docs / 'not-followed'
        internal_link.symlink_to(external)
        os.mkfifo(docs / 'pipe')
        inside = sum(p.lstat().st_blocks for p in (docs, internal_link, docs / 'pipe')) // 2
        self.assertEqual(self.probe(1)[1], values[1] + inside)
        for key in ('../unrelated', 'content://provider', 'Aidoku', 'yattee;false'):
            result = subprocess.run([self.helper, key], cwd=self.mirror, capture_output=True)
            self.assertEqual((result.returncode, result.stdout), (2, b''))

    def purge(self, app):
        result = subprocess.check_output([self.driver, 'purge', str(app)], cwd=self.mirror,
                                         env=self.env, text=True, timeout=30)
        rc, freed = map(int, result.split())
        return rc, freed

    def test_purge_caches_only(self):
        home = self.base / 'home/feather'
        caches = home / 'Library/Caches'
        (caches / 'images/deep').mkdir(parents=True)
        (home / 'tmp').mkdir()
        (home / 'Documents').mkdir()
        (home / 'Library/Preferences').mkdir()
        kept = [home / 'Documents/book.cbz', home / 'Library/Preferences/app.plist']
        for path in kept:
            path.write_bytes(b'k' * 8192)
        purged = [caches / 'page', caches / 'images/deep/x.png', home / 'tmp/partial']
        for path in purged:
            path.write_bytes(b'p' * 16384)
        # A link out of the cache is removed, its target never touched;
        # a second name for a Documents inode frees nothing.
        external = self.mirror / 'unrelated'
        external.mkdir()
        (external / 'precious').write_bytes(b'x' * 65536)
        (caches / 'escape').symlink_to(external)
        os.link(kept[0], caches / 'shared-name')
        freed_blocks = sum(p.stat().st_blocks for p in purged)
        freed_blocks += sum(p.stat().st_blocks for p in (caches / 'images', caches / 'images/deep'))
        freed_blocks += (caches / 'escape').lstat().st_blocks
        before = self.probe(2)
        self.assertEqual(self.purge(2), (0, (freed_blocks + 1) // 2))
        self.assertEqual(sorted(caches.iterdir()), [])
        self.assertEqual(sorted((home / 'tmp').iterdir()), [])
        for path in kept:
            self.assertEqual(path.read_bytes(), b'k' * 8192)
        self.assertEqual((external / 'precious').stat().st_size, 65536)
        after = self.probe(2)
        self.assertEqual(after[1], before[1])  # Documents + Library unchanged
        self.assertLess(after[2], before[2])
        self.assertEqual(self.purge(2), (0, 0))  # idempotent
        self.assertEqual(self.purge(0), (0, 0))  # no home yet

    def test_purge_never_follows_links(self):
        external = self.mirror / 'unrelated'
        (external / 'Caches').mkdir(parents=True)
        (external / 'Caches/victim').write_bytes(b'v' * 4096)
        (external / 'tmpdir').mkdir()
        (external / 'tmpdir/victim').write_bytes(b'v' * 4096)
        home = self.base / 'home/aidoku'
        home.mkdir(parents=True)
        (home / 'Library').symlink_to(external)
        (home / 'tmp').symlink_to(external / 'tmpdir')
        self.assertEqual(self.purge(0)[0], -1)  # reported, not followed
        self.assertTrue((external / 'Caches/victim').exists() and (external / 'tmpdir/victim').exists())
        (self.base / 'home').rename(self.mirror / 'moved-home')
        (self.base / 'home').symlink_to(self.mirror / 'moved-home')
        self.assertEqual(self.purge(0), (0, 0))  # a linked home is not an app home
        for argv in (['purge'], ['purge', '../aidoku'], ['purge', 'Aidoku'], ['purge', 'aidoku', 'x'],
                     ['wipe', 'aidoku'], ['purge', '../Telegram.app'], ['purge', 'bad;x.app']):
            result = subprocess.run([self.helper, *argv], cwd=self.mirror, capture_output=True)
            self.assertEqual((result.returncode, result.stdout), (2, b''), argv)

    def test_purge_dynamic_bundle(self):
        home = self.base / 'home/bundle-telegram'
        caches = home / 'Library/Caches'
        caches.mkdir(parents=True)
        (home / 'tmp').mkdir()
        (home / 'Documents').mkdir()
        (home / 'Library/Preferences').mkdir()
        kept = [home / 'Documents/chat.db', home / 'Library/Preferences/telegram.plist']
        for path in kept:
            path.write_bytes(b'k' * 8192)
        purged = [caches / 'thumb.jpg', home / 'tmp/upload.part']
        for path in purged:
            path.write_bytes(b'p' * 16384)
        result = subprocess.run([self.helper, 'purge', 'Telegram.app'], cwd=self.mirror,
                                capture_output=True, text=True, check=True)
        self.assertTrue(result.stdout.startswith('PURGED_KB='), result.stdout)
        self.assertGreater(int(result.stdout.strip().split('=')[1]), 0)
        self.assertEqual(sorted(caches.iterdir()), [])
        self.assertEqual(sorted((home / 'tmp').iterdir()), [])
        for path in kept:
            self.assertEqual(path.read_bytes(), b'k' * 8192)

    @unittest.skipIf(os.geteuid() == 0, 'requires an unprivileged host user for EACCES')
    def test_unreadable_directory(self):
        docs = self.base / 'home/aidoku/Documents'
        docs.mkdir(parents=True)
        (docs / 'not-enumerable').write_bytes(b'd' * 65536)
        bundle = self.base / 'Aidoku.app'
        bundle.mkdir()
        docs.chmod(0)
        self.addCleanup(docs.chmod, 0o700)
        self.assertEqual(self.probe(0), (bundle.stat().st_blocks // 2, -1, -1, -1))

    def test_storage_timeout_after_partial_output(self):
        # A helper that closes its pipe and stalls must not publish its one
        # completed line or hang the probe thread waiting for process exit.
        (self.mirror / 'stall').touch()
        self.assertEqual(self.probe(0, failed=True), (-1, -1, -1, -1))


if __name__ == '__main__':
    unittest.main()
