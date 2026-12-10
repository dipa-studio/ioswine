from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from verify import CHECKS, verify


def sample(statuses):
    rows = [f'CTS_CHECK name={name} status={s} detail=observed value' for name, s in statuses.items()]
    counts = list(statuses.values())
    rows.append('CTS_SUMMARY pass=%d fail=%d skip=%d' % tuple(counts.count(s) for s in ('PASS', 'FAIL', 'SKIP')))
    return '\n'.join(rows)


class VerifyTests(unittest.TestCase):
    def test_full_run(self):
        self.assertEqual(len(CHECKS), 30)
        self.assertEqual(len(set(CHECKS)), 30)
        self.assertEqual(verify('[loader] startup\n' + sample(dict.fromkeys(CHECKS, 'PASS')))[0], 0)

    def test_cli_exit_codes(self):
        with tempfile.TemporaryDirectory(dir=HERE) as temp:
            log = Path(temp) / 'guest.log'
            for content, expected in [('PASS', 0), ('FAIL', 1), ('SKIP', 3), ('BROKEN', 2)]:
                with self.subTest(content=content):
                    log.write_text(sample({'uname_ios': content}))
                    result = subprocess.run([sys.executable, '-B', HERE/'verify.py', log, '--only', 'uname_ios'], capture_output=True)
                    self.assertEqual(result.returncode, expected, result.stdout)

    def test_every_contract_required_and_individually_selectable(self):
        for name in CHECKS:
            with self.subTest(name=name):
                self.assertEqual(verify(sample({name: 'PASS'}), name)[0], 0)
                remaining = {other: 'PASS' for other in CHECKS if other != name}
                code, detail = verify(sample(remaining))
                self.assertEqual(code, 2)
                self.assertIn('missing results: ' + name, detail)

    def test_fail_outweighs_skip(self):
        states = dict.fromkeys(CHECKS, 'PASS')
        states.update(uname_ios='FAIL', metal_device_and_lib='SKIP')
        self.assertEqual(verify(sample(states))[0], 1)

    def test_truncated(self):
        rc, message = verify('CTS_BEGIN name=dyld_sdk\n[loader] stopped')
        self.assertEqual(rc, 2)
        self.assertIn('last begin: dyld_sdk', message)
        self.assertIn('missing results:', message)

    def test_corrupt_or_concatenated_runs(self):
        output = sample({'uname_ios': 'PASS'})
        row, summary = output.splitlines()
        for bad in (row, summary, row+'\n'+output, output+'\n'+summary, output+'\n'+row,
                    output.replace('pass=1', 'pass=2'), output.replace('uname_ios', 'unknown'),
                    output.replace('detail=observed value', 'detail='), output.replace('status=PASS', 'status=OK')):
            with self.subTest(bad=bad):
                self.assertEqual(verify(bad, 'uname_ios')[0], 2)

    def test_single_does_not_pass_for_full_run(self):
        self.assertEqual(verify(sample({'uname_ios': 'PASS'}))[0], 2)
