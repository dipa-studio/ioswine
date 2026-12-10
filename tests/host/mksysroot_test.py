#!/usr/bin/env python3
"""Check restore identity selection without extracting or supplying an Apple image."""

import plistlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import zipfile


SCRIPT = Path(__file__).resolve().parents[2] / 'tools/mksysroot.sh'


def identity(board, variant, os_image):
    return {'Info': {'DeviceClass': board, 'Variant': variant}, 'Manifest': {
        'OS': {'Info': {'Path': os_image}},
        'Cryptex1,SystemOS': {'Info': {'Path': 'first.dmg.aea'}},
    }}


class SysrootManifestTest(unittest.TestCase):
    def run_plan(self, identities, members):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            (root / 'tools').mkdir()
            script = shutil.copy(SCRIPT, root / 'tools')
            archive = root / 'not-the-build-number.ipsw'
            with zipfile.ZipFile(archive, 'w') as z:
                for member in members:
                    z.writestr(member, b'not a disk image')
                z.writestr('BuildManifest.plist', plistlib.dumps({
                    'BuildIdentities': identities, 'ProductBuildVersion': '23G90',
                    'SupportedProductTypes': ['iPhone17,3'],
                }, fmt=plistlib.FMT_BINARY))
            result = subprocess.run([script, '--dry-run', archive], capture_output=True, text=True, timeout=10)
            self.assertFalse((root / 'build').exists())
            return result

    def test_selects_customer_os_not_first_dmg_or_recovery(self):
        for os_image in ('Firmware/base.dmg', 'Firmware/base.dmg.aea'):
            with self.subTest(os_image=os_image):
                result = self.run_plan([
                    identity('d47ap', 'Recovery Customer Install', 'recovery.dmg'),
                    identity('other', 'Customer Erase Install (IPSW)', 'other.dmg'),
                    identity('d47ap', 'Customer Upgrade Install (IPSW)', os_image),
                    identity('d47ap', 'Customer Erase Install (IPSW)', os_image),
                ], ['first.dmg.aea', 'recovery.dmg', 'other.dmg', os_image])
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f'Manifest.OS: {os_image} (base filesystem)', result.stdout)
                self.assertIn('Cryptex1,SystemOS: first.dmg.aea', result.stdout)
                self.assertIn('build/sysroot-23G90', result.stdout)

    def test_refuses_ambiguous_or_missing_manifest_image(self):
        erase = identity('d47ap', 'Customer Erase Install (IPSW)', 'base.dmg')
        update = identity('d47ap', 'Customer Upgrade Install (IPSW)', 'other.dmg')
        self.assertNotEqual(self.run_plan([erase, update], ['first.dmg.aea', 'base.dmg', 'other.dmg']).returncode, 0)
        self.assertNotEqual(self.run_plan([erase], ['first.dmg.aea']).returncode, 0)


if __name__ == '__main__':
    unittest.main()
