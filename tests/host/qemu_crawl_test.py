"""Offline controls for crawl target selection, visual hints and baseline diffs."""

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from qemu_crawl_report import diff, GRID_H, GRID_W, spinner_hint, visual
from qemu_crawl_ui import point, snapshots


class CrawlTest(unittest.TestCase):
    def test_only_complete_target_sets_and_centered_mapping(self):
        rows = list(snapshots(['[crawl-ui] sample=50 role=row rect10=0,0,10,10',
                               '[crawl-ui] end=51 frames=1 bounds10=0,0,100,200 targets=1',
                               '[crawl-ui] sample=52 role=tab rect10=30,70,40,60',
                               '[crawl-ui] end=52 frames=1 bounds10=0,0,100,200 targets=1']))
        self.assertEqual(len(rows), 1)
        _, _, bounds, targets = rows[0]
        self.assertEqual(targets[0][0], 'tab')
        self.assertEqual(point(bounds, targets[0][1]), (720, 1600))

    def test_indicator_needs_five_seconds_of_continuous_observation(self):
        thumbs = {0: (b'\xff\xff\xff',) * (GRID_W * GRID_H)}
        active = [('spinner', (20, 20, 5, 5))]
        samples = [(t, 1, (0, 0, 100, 200), active) for t in (0, 1501, 3002, 4503, 6004)]
        self.assertTrue(spinner_hint(samples, thumbs))
        self.assertFalse(spinner_hint(samples[:-1], thumbs))
        self.assertFalse(spinner_hint([samples[0], samples[-1]], thumbs))
        self.assertFalse(spinner_hint([(*s[:3], []) for s in samples], thumbs))

    def test_visual_changes_skip_partial_ppm(self):
        with tempfile.TemporaryDirectory() as tmp:
            run = Path(tmp)
            (run / 'rb').mkdir()
            for i, body in enumerate([bytes(24), b'\xff' * 24, bytes(5)]):
                (run / 'rb' / f'f{i:06d}.ppm').write_bytes(b'P6\n4 2\n255\n' + body)
            res = visual(run, [], [{'action': 'tap 1 1', 'touch_up': True, 'frames_before': 1}])
            self.assertEqual((res['frames'], res['changes'], res['flat_frames']), (2, 1, [0, 1]))
            self.assertEqual(res['invalid_frames'], ['f000002.ppm'])

    def test_gap_is_new_only_for_a_comparable_attempt(self):
        row = dict(id='test', version='1', build='1', frames=0, crashes=[], exceptions=[], gaps=['api A'], status='no readback')
        self.assertNotIn('new_gaps', diff(row, None))
        self.assertNotIn('new_gaps', diff(row, dict(row, version='2')))
        self.assertIsNone(diff(row, dict(row, status='not run'))['new_gaps'])
        self.assertEqual(diff(row, dict(row, gaps=[]))['new_gaps'], ['api A'])


if __name__ == '__main__':
    unittest.main()
