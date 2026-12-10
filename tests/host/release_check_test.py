#!/usr/bin/env python3
"""Host unit tests for the 084 release and APK packaging pipeline."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest


REPO = Path(__file__).resolve().parents[2]
RELEASE_SH = REPO / 'tools/release.sh'
PACKAGE_SH = REPO / 'android/surface/src/server/package.sh'
CMAKE_LISTS = REPO / 'android/surface/src/server/CMakeLists.txt'
TOOLS_DIR = REPO / 'tools'


def write_stub(path: Path, body: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('#!/bin/sh\n' + body + '\n', encoding='utf-8')
    path.chmod(0o755)


class ReleasePipelineCheckTest(unittest.TestCase):
    def test_shell_syntax(self) -> None:
        for shell, script in (
            ('bash', RELEASE_SH),
            ('bash', PACKAGE_SH),
            ('sh', PACKAGE_SH),
        ):
            proc = subprocess.run([shell, '-n', str(script)], capture_output=True, text=True)
            self.assertEqual(
                proc.returncode, 0,
                f'{shell} -n failed for {script.relative_to(REPO)}:\n{proc.stderr}',
            )

    def test_no_pm_install_trailing_dash_bug_in_tools(self) -> None:
        # On Android 14 (zeus), `pm install -r ... -S <bytes> -` fails with:
        #   IllegalArgumentException: Unknown option -
        # Stdin streaming must use `< "$apk"` without a trailing `-`.
        trailing_dash_re = re.compile(
            r'pm\s+install\b[^\n]*-S\s+\S+[^\n]*\s-(?:\s|$|["\';|&<])'
        )
        violations = []
        for path in sorted(TOOLS_DIR.rglob('*')):
            if not path.is_file():
                continue
            try:
                text = path.read_text(encoding='utf-8')
            except UnicodeDecodeError:
                continue
            for lineno, line in enumerate(text.splitlines(), 1):
                if trailing_dash_re.search(line):
                    violations.append(f'{path.relative_to(REPO)}:{lineno}: {line.strip()}')
        self.assertEqual(violations, [], 'Found broken pm install -S ... - trailing dash:\n' + '\n'.join(violations))

        # Verify release.sh classic install streams via -S and stdin without trailing `-`.
        rel_text = RELEASE_SH.read_text(encoding='utf-8')
        self.assertRegex(rel_text, r'pm install -r --user 0 -S "?\$\(stat -c %s "\$apk"\)"?\s*<\s*"\$apk"')

    def test_release_sh_references_all_084_components(self) -> None:
        text = RELEASE_SH.read_text(encoding='utf-8')
        required_tokens = [
            'build/ioswine-loader',
            'build/libsystem_kernel.dylib',
            'build/dsc/tls_sites.bin',
            'build/metal-helper-android',
            'IOSwineMetal.bundle/Info.plist',
            'IOSwineMetal.bundle/IOSwineMetal',
            'build/gles-helper/gles-helper-android',
            'IOSwineGLEngine.bundle/Info.plist',
            'IOSwineGLEngine.bundle/IOSwineGLEngine',
            'build/android/audio_helper',
            'android/audio-helper',
            'build/android/vdec_helper',
            'android/vdec-helper',
            'build/guest-pasteboard/pasted.dylib',
            'build/ioswine-trust-broker-android',
            'build/trust-bridge/daemon.dylib',
            'ioswine-surface.apk',
            'tools/launch.sh',
            'gpu/metal-helper/build.sh --android',
            'gpu/gles-helper/build.sh --android',
            'android/surface/src/server/package.sh apk',
        ]
        missing = [tok for tok in required_tokens if tok not in text]
        self.assertEqual(missing, [], f'tools/release.sh missing 084 component references: {missing}')

    def test_release_sh_respects_release_jobs_and_host_clang(self) -> None:
        with tempfile.TemporaryDirectory(prefix='ioswine-release-check-') as tmp:
            root = Path(tmp)
            repo = root / 'repo'
            for d in (
                'tools', 'gpu/metal-helper', 'gpu/gles-helper', 'android/surface/src/server',
                'build/surface', 'build/android', 'build/gles-helper',
                'build/gles-plugin/IOSwineGLEngine.bundle', 'build/guest-pasteboard',
                'build/dsc', 'build/080-turnip', 'build/metal-plugin/IOSwineMetal.bundle',
                'build/trust-bridge', 'build/tools', 'build/guest/webkit',
            ):
                (repo / d).mkdir(parents=True, exist_ok=True)
            shutil.copy(RELEASE_SH, repo / 'tools/release.sh')
            shutil.copy(REPO / 'tools/launch.sh', repo / 'tools/launch.sh')
            write_stub(repo / 'tools/check_lsk.sh', 'exit 0')
            write_stub(repo / 'tools/dev.sh', 'echo "dev.sh must not run in --dry-run" >&2; exit 99')

            log_file = root / 'invocations.log'
            fake_bin = root / 'bin'
            write_stub(
                fake_bin / 'make',
                f'printf "make:%s|HOST_CLANG=%s|HOST_CC=%s\\n" "$*" "${{HOST_CLANG:-}}" "${{HOST_CC:-}}" >> "{log_file}"',
            )
            write_stub(
                repo / 'gpu/metal-helper/build.sh',
                f'printf "metal:%s|JOBS=%s|HOST_CLANG=%s\\n" "$*" "${{JOBS:-}}" "${{HOST_CLANG:-}}" >> "{log_file}"',
            )
            write_stub(
                repo / 'gpu/gles-helper/build.sh',
                f'printf "gles:%s|JOBS=%s|HOST_CC=%s\\n" "$*" "${{JOBS:-}}" "${{HOST_CC:-}}" >> "{log_file}"',
            )
            write_stub(
                repo / 'android/surface/src/server/package.sh',
                f'printf "pkg:%s|JOBS=%s|SCANOUT=%s\\n" "$*" "${{JOBS:-}}" "${{SURFACE_SCANOUT:-}}" >> "{log_file}"\n'
                'mkdir -p "$SURFACE_OUT_DIR" && echo apk > "$SURFACE_OUT_DIR/ioswine-surface.apk"',
            )

            for rel, payload in (
                ('build/ioswine-loader', b'loader'),
                ('build/libsystem_kernel.dylib', b'lsk'),
                ('build/dsc/tls_sites.bin', b'tls'),
                ('build/metal-plugin/IOSwineMetal.bundle/Info.plist', b'plist'),
                ('build/metal-plugin/IOSwineMetal.bundle/IOSwineMetal', b'metal'),
                ('build/gles-plugin/IOSwineGLEngine.bundle/Info.plist', b'plist'),
                ('build/gles-plugin/IOSwineGLEngine.bundle/IOSwineGLEngine', b'gles'),
                ('build/guest-pasteboard/pasted.dylib', b'pasted'),
                ('build/tools/WebKitHelper', b'webkit helper'),
                ('build/guest/webkit/webkit_bridge.dylib', b'webkit bridge'),
                ('build/metal-helper-android', b'mhelper'),
                ('build/gles-helper/gles-helper-android', b'ghelper'),
                ('build/android/audio_helper', b'ahelper'),
                ('build/android/vdec_helper', b'vhelper'),
                ('build/ioswine-trust-broker-android', b'broker'),
                ('build/trust-bridge/daemon.dylib', b'daemon'),
                ('build/080-turnip/turnip-ad07xx-080.so', b'turnip'),
                ('build/surface/debug.keystore', b'keystore'),
            ):
                (repo / rel).write_bytes(payload)

            custom_clang = '/custom/bin/clang-test'
            env = {
                'PATH': f'{fake_bin}:{os.defpath}',
                'RELEASE_JOBS': '1',
                'HOST_CLANG': custom_clang,
            }
            proc = subprocess.run(
                ['bash', str(repo / 'tools/release.sh'), '--stage-classic-gpu', '--dry-run'],
                cwd=repo,
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn('Dry-run classic GPU candidate ', proc.stdout)

            lines = log_file.read_text(encoding='utf-8').splitlines()
            self.assertTrue(
                any(line.startswith('make:-j1 ') and f'HOST_CLANG={custom_clang}|HOST_CC={custom_clang}' in line for line in lines),
                f'Expected make -j1 with HOST_CLANG/HOST_CC={custom_clang}, got:\n' + '\n'.join(lines),
            )
            self.assertIn(f'metal:--android|JOBS=1|HOST_CLANG={custom_clang}', lines)
            self.assertIn(f'gles:--android|JOBS=1|HOST_CC={custom_clang}', lines)
            self.assertIn('pkg:apk|JOBS=1|SCANOUT=1', lines)

            # Invalid RELEASE_JOBS must fail fast with exit code 2.
            bad = subprocess.run(
                ['bash', str(repo / 'tools/release.sh'), '--stage-classic-gpu', '--dry-run'],
                cwd=repo,
                env={**env, 'RELEASE_JOBS': '0'},
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(bad.returncode, 2)
            self.assertIn('invalid job count', bad.stderr)

    def test_package_sh_cmake_and_fallback_sources_in_sync(self) -> None:
        cmake_text = CMAKE_LISTS.read_text(encoding='utf-8')
        pkg_text = PACKAGE_SH.read_text(encoding='utf-8')

        m = re.search(r'add_library\(ioswine-surface\s+SHARED\s+(.*?)\)', cmake_text, re.S)
        self.assertIsNotNone(m, 'Could not find add_library(ioswine-surface SHARED ...) in CMakeLists.txt')
        cmake_srcs = {Path(tok).name for tok in m.group(1).split() if tok.endswith('.c')}

        fb = re.search(
            r'-Wl,-soname,libioswine-surface\.so(.*?)-o "\$OUT/server-cmake/libioswine-surface\.so"',
            pkg_text,
            re.S,
        )
        self.assertIsNotNone(fb, 'Could not find direct-clang fallback block in package.sh')
        pkg_srcs = {Path(tok.rstrip('\\')).name for tok in fb.group(1).split() if tok.rstrip('\\').endswith('.c')}

        self.assertEqual(cmake_srcs, pkg_srcs, 'CMakeLists.txt and package.sh fallback C source lists diverged')
        self.assertIn('src/server/*.java', pkg_text)
        self.assertIn('SURFACE_KEYSTORE_SHA256', pkg_text)


if __name__ == '__main__':
    unittest.main()
