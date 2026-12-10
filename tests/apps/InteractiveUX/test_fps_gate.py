"""Unit tests for Gate 3 interactive scanout FPS & per-stage profiler analyzer."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fps_gate


def _iwc1(gen: int, frame: int, latch_s: float) -> str:
    released = max(0, frame - 1)
    latch_ns = int(round(latch_s * 1e9))
    return (
        f'IWC1 complete generation={gen} frame={frame} '
        f'released={released} latch_ns={latch_ns} present_fence=true'
    )


def _prof(
    frame: int,
    uploads: int = 1,
    upload_us: int = 400,
    decode_us: int = 80,
    acquire_us: int = 200,
    submit_us: int = 900,
    total_us: int = 1300,
) -> str:
    return (
        f'[iwm-prof] frame={frame} uploads={uploads} upload_us={upload_us} '
        f'decode_us={decode_us} acquire_us={acquire_us} '
        f'submit_us={submit_us} total_us={total_us}'
    )


class FpsGateTests(unittest.TestCase):
    def test_smooth_60fps_scroll_passes_with_action_windows(self) -> None:
        # 5 seconds of idle (1 frame/s), then 1 second of smooth 60fps scrolling during swipe.
        lines = [
            'IWM1 device: Turnip Adreno (TM) 730',
            'IWM2 AHB negotiated: guest=100 RGBA8 1080x2400 stride=1088 buffers=3',
        ]
        # Idle frames at t = 10.0 .. 14.0
        for i in range(1, 6):
            lines.append(_iwc1(42, i, 9.0 + i))
        # Active 60fps scroll frames from t = 20.000 to 21.000 (61 frames, 16.67ms apart)
        for k in range(61):
            f = 5 + k + 1
            lines.append(_iwc1(42, f, 20.0 + k * (1.0 / 60.0)))
            lines.append(_prof(f, uploads=2, upload_us=600, decode_us=90, acquire_us=150, submit_us=900, total_us=1200))
        # DRAIN record must be ignored
        lines.append('IWC1 complete generation=42 frame=0 released=66 latch_ns=22000000000 present_fence=true')

        action_lines = [
            '[20.00] swipe 720 2400 720 800 300',
            '[20.50] shot scrolled-down src=frame-1.ppm accepted=60 declined=0',
        ]
        report = fps_gate.analyze_lines(lines, action_lines=action_lines)
        self.assertEqual(report['verdict'], 'PASS')
        self.assertTrue(report['passed'])
        self.assertEqual(report['bottleneck'], 'none')
        self.assertEqual(report['active_window']['source'], 'action_log')
        self.assertEqual(report['active_window']['sampling_mode'], 'per_frame')
        self.assertAlmostEqual(report['active_window']['active_fps'], 60.0, delta=0.5)
        self.assertAlmostEqual(report['active_window']['latch_ms']['p50'], 16.667, delta=0.1)
        self.assertEqual(report['active_window']['jank_over_25ms'], 0)
        self.assertEqual(report['active_window']['jank_over_50ms'], 0)
        self.assertEqual(report['metal_helper_stages']['frames_profiled'], 61)
        self.assertEqual(report['metal_helper_stages']['total_uploads'], 122)
        self.assertAlmostEqual(report['metal_helper_stages']['ms']['upload']['p50'], 0.6, delta=0.01)
        self.assertEqual(report['stability']['vulkan_reinits'], 0)
        self.assertEqual(report['stability']['broken_pipe'], 0)

    def test_texture_upload_bottleneck_fails_and_attributes(self) -> None:
        lines = ['IWM1 device: Turnip Adreno (TM) 730']
        # 25 fps (40ms/frame) dominated by 26ms texture uploads
        for k in range(30):
            f = k + 1
            lines.append(_iwc1(7, f, 100.0 + k * 0.040))
            lines.append(
                _prof(
                    f,
                    uploads=18,
                    upload_us=26_000,
                    decode_us=200,
                    acquire_us=300,
                    submit_us=2_500,
                    total_us=3_200,
                )
            )
        report = fps_gate.analyze_lines(lines)
        self.assertEqual(report['verdict'], 'FAIL')
        self.assertFalse(report['passed'])
        self.assertEqual(report['bottleneck'], 'texture_upload')
        self.assertEqual(report['active_window']['jank_over_25ms'], 29)
        self.assertEqual(report['active_window']['jank_over_50ms'], 0)
        self.assertAlmostEqual(report['metal_helper_stages']['ms']['upload']['p50'], 26.0, delta=0.1)

    def test_guest_capture_bottleneck_when_helper_is_fast(self) -> None:
        lines = ['IWM1 device: Turnip Adreno (TM) 730']
        # 30 fps (33.3ms/frame) while helper takes only ~2ms total -> guest_capture bottleneck
        for k in range(30):
            f = k + 1
            lines.append(_iwc1(9, f, 50.0 + k * 0.0333))
            lines.append(
                _prof(
                    f,
                    uploads=1,
                    upload_us=300,
                    decode_us=100,
                    acquire_us=200,
                    submit_us=1_200,
                    total_us=1_600,
                )
            )
        report = fps_gate.analyze_lines(lines)
        self.assertEqual(report['verdict'], 'FAIL')
        self.assertEqual(report['bottleneck'], 'guest_capture')

    def test_acquire_wait_and_vulkan_submit_attribution(self) -> None:
        lines_acq = ['IWM1 device: Turnip Adreno (TM) 730']
        lines_sub = ['IWM1 device: Turnip Adreno (TM) 730']
        for k in range(20):
            f = k + 1
            lines_acq.append(_iwc1(11, f, 10.0 + k * 0.035))
            lines_acq.append(_prof(f, upload_us=200, decode_us=100, acquire_us=25_000, submit_us=2_000, total_us=27_500))
            lines_sub.append(_iwc1(12, f, 10.0 + k * 0.035))
            lines_sub.append(_prof(f, upload_us=200, decode_us=100, acquire_us=500, submit_us=26_000, total_us=27_000))
        self.assertEqual(fps_gate.analyze_lines(lines_acq)['bottleneck'], 'acquire_wait')
        self.assertEqual(fps_gate.analyze_lines(lines_sub)['bottleneck'], 'vulkan_submit')

    def test_stability_failures_fail_gate3_even_if_fps_high(self) -> None:
        lines = [
            'IWM1 device: Turnip Adreno (TM) 730',
            'IWM1 op=16: Broken pipe (os error 32)',
            'Metal connection: Connection reset by peer (os error 104)',
            'IWM1 device: Turnip Adreno (TM) 730',
            '[ca-layers] declined reason=filter-order-or-type layer=UICABackdropLayer',
        ]
        for k in range(30):
            lines.append(_iwc1(99, k + 1, 5.0 + k * 0.016))
        report = fps_gate.analyze_lines(lines)
        self.assertEqual(report['verdict'], 'FAIL')
        self.assertTrue(report['checks']['active_cadence_ok'])
        self.assertFalse(report['checks']['zero_broken_pipe'])
        self.assertFalse(report['checks']['zero_vulkan_reinits'])
        self.assertEqual(report['stability']['broken_pipe'], 2)
        self.assertEqual(report['stability']['vulkan_reinits'], 1)
        self.assertEqual(report['stability']['declines_total'], 1)
        self.assertEqual(report['bottleneck'], 'helper_instability')

    def test_sampled_120_frame_log_and_cli_verify_dir(self) -> None:
        lines = [
            'IWM1 device: Turnip Adreno (TM) 730',
            'IWM2 AHB negotiated: guest=1 RGBA8 1080x2400 stride=1088 buffers=3',
            'AHB submitted frame=120 draws=96 cpu_readback=false acquire_fd=true',
            'IWM2 layer frame=124 draws=96 output=1 pixel_readback=false vibrant=8 scene_commands=dd44e80738b4a911',
            _iwc1(500, 1, 100.000),
            _iwc1(500, 120, 124.000),  # idle + startup (201ms/frame)
            _iwc1(500, 240, 126.000),  # 120 frames in 2.0s = 60.0 fps
            _iwc1(500, 360, 128.000),  # 120 frames in 2.0s = 60.0 fps
        ]
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            (d / 'helper.log').write_text('\n'.join(lines) + '\n')
            out_json = d / 'gate3.json'
            rc = fps_gate.main(['--verify-dir', str(d), '--json-out', str(out_json)])
            self.assertEqual(rc, 0)
            parsed = json.loads(out_json.read_text())
            self.assertEqual(parsed['verdict'], 'PASS')
            self.assertEqual(parsed['active_window']['sampling_mode'], 'sampled')
            self.assertAlmostEqual(parsed['active_window']['active_fps'], 60.0, delta=0.1)
            self.assertEqual(parsed['overall']['max_draws'], 96)
            self.assertEqual(parsed['overall']['iwm2_scanout_lines'], 1)


if __name__ == '__main__':
    unittest.main()
