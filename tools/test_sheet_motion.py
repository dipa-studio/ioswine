"""Portable controls for the QEMU readback motion check (no guest assets)."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


TOOL = Path(__file__).with_name('sheet_motion.py')


class SheetMotionTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.run_dir = Path(tmp.name)
        self.rb = self.run_dir / 'rb'
        self.rb.mkdir()

    def capture(self, positions):
        log = ['[dyld] image base=0x100000000 slide=0x0 path=/OpenCode.app/OpenCode',
               '[ca-layers] accepted frame=1 output=readback']
        for i, y in enumerate(positions):
            if i == 1:
                log.extend(['[touch] direct readback phase=0 loc=1,2',
                            '[touch] direct readback phase=3 loc=1,2'])
            log.append(f'[ca-prof] t_ms={10 * i} frame={2 * i + 1} out=new scene={i + 1}')
            dark = b'\x00' * (3 * 16 * y)
            light = b'\xff' * (3 * 16 * (100 - y))
            (self.rb / f'f{i:06d}.ppm').write_bytes(b'P6\n16 100\n255\n' + dark + light)
        (self.run_dir / 'q.log').write_text('\n'.join(log) + '\n')

    def check(self, expected, direction='present'):
        result = subprocess.run([sys.executable, TOOL, self.run_dir, 'OpenCode', direction],
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, expected, result.stdout + result.stderr)

    def test_intermediate_pixels_and_no_model_fallback_required(self):
        self.capture([0, 0, 8])
        self.check(1)  # Correct endpoint, multiple frames, no visible motion.
        self.capture([0, 4, 8])
        self.check(0)
        with (self.run_dir / 'q.log').open('a') as log:
            log.write('[ca-layers] model-fallback reason=nested-rounded-clip layer=CALayer\n')
        self.check(1)

    def test_missing_action_or_partial_dump_is_incomplete(self):
        self.capture([0, 4, 8])
        self.check(2, 'dismiss')
        last = self.rb / 'f000002.ppm'
        last.write_bytes(last.read_bytes()[:-1])
        self.check(2)
        last.unlink()
        self.check(2)


if __name__ == '__main__':
    unittest.main()
