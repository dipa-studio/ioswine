"""Host unit controls for TabBarVisual using genuine Aidoku/Feather references and strict negative faults."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest

import numpy as np
from tabbar_visual import (
    ICON_HALF_W,
    ICON_Y0,
    ICON_Y1,
    VisualMismatch,
    controller,
    recognize,
    references,
    scene_receipt,
    viewport,
)

RUN = 'a1b2c3d4e5f60718'
PID = 9142

# Exact IEEE-754 words observed for CAColorMatrix on 23G90.
VIBRANT_MATRIX_WORDS = (
    0x3F99BA5E, 0xBF1670B0, 0xBDE82060, 0x00000000, 0x3DCCCCCD,
    0xBE98FBCA, 0x3F69BD51, 0xBDE9FB61, 0x00000000, 0x3DCCCCCD,
    0xBE99728A, 0xBF1617A0, 0x3FB16873, 0x00000000, 0x3DCCCCCD,
    0x00000000, 0x00000000, 0x00000000, 0x3F800000, 0x00000000,
)
VIBRANT_MATRIX = np.array(
    [struct.unpack('<f', struct.pack('<I', w))[0] for w in VIBRANT_MATRIX_WORDS],
    dtype=np.float32,
).reshape(4, 5)


def apply_vibrant_matrix(base_rgb, alpha_mask):
    """Apply the exact 23G90 vibrantColorMatrix mix(base, M*base, coverage) to a patch."""
    base = base_rgb.astype(np.float32) / 255.0
    ones = np.ones((*base.shape[:2], 1), dtype=np.float32)
    rgba = np.concatenate([base, ones], axis=2)
    transformed = np.clip(rgba @ VIBRANT_MATRIX[:3, :4].T + VIBRANT_MATRIX[:3, 4], 0.0, 1.0)
    cov = alpha_mask.astype(np.float32)[..., None]
    mixed = base * (1.0 - cov) + transformed * cov
    return np.clip(np.round(mixed * 255.0), 0, 255).astype(np.uint8)


def save_rgb_png(rgb, path):
    subprocess.run(
        ['magick', '-size', f'{rgb.shape[1]}x{rgb.shape[0]}', '-depth', '8', 'rgb:-', '-strip', str(path)],
        input=rgb.astype(np.uint8).tobytes(),
        check=True,
    )
    return path


def load_rgb360(path):
    raw = subprocess.check_output(
        ['magick', str(path), '-filter', 'box', '-resize', '360x800!', '-depth', '8', 'rgb:-']
    )
    return np.frombuffer(raw, dtype=np.uint8).reshape(800, 360, 3).copy()


def compose_vibrant_icon(canvas, cx, mask):
    x0, x1 = cx - ICON_HALF_W, cx + ICON_HALF_W + 1
    patch = canvas[ICON_Y0:ICON_Y1, x0:x1]
    canvas[ICON_Y0:ICON_Y1, x0:x1] = apply_vibrant_matrix(patch, mask)


def build_positive_images(root, refs):
    """Compose realistic vibrant GPU targets from the pinned 23G90 reference captures."""
    sils = refs['silhouettes']

    # Aidoku Library: real classic-library.png + real 23G90 vibrant inactive icons (Browse/History/Settings/Search).
    aidoku = refs['frames']['aidoku_library'].rgb.copy()
    for name, cx in (('browse', 106), ('history', 179), ('settings', 251), ('search', 322)):
        compose_vibrant_icon(aidoku, cx, sils[f'aidoku:{name}'])

    # Feather Sources: real Feather-sources.png + real 23G90 Library & Settings gear vibrant icons.
    feather_sources = refs['frames']['feather_sources'].rgb.copy()
    compose_vibrant_icon(feather_sources, 179, sils['feather:library'])
    compose_vibrant_icon(feather_sources, 299, sils['aidoku:settings'])

    # Feather Library: real Feather-library.png + real 23G90 Sources & Settings gear vibrant icons.
    feather_library = refs['frames']['feather_library'].rgb.copy()
    compose_vibrant_icon(feather_library, 59, sils['feather:sources'])
    compose_vibrant_icon(feather_library, 299, sils['aidoku:settings'])

    return {
        'aidoku_library': save_rgb_png(aidoku, root / 'pos-aidoku-library.png'),
        'feather_sources': save_rgb_png(feather_sources, root / 'pos-feather-sources.png'),
        'feather_library': save_rgb_png(feather_library, root / 'pos-feather-library.png'),
    }


class SoftwareStage:
    """Explicitly software host-side fake of the private device stage for unit controls."""

    def __init__(self, app, pictures, out, scale=3, defect='', lead_blank=False, static_frames=False):
        self.app = app
        self.pictures = pictures
        self.out = Path(out)
        self.scale = scale
        self.defect = defect
        self.lead_blank = lead_blank
        self.static_frames = static_frames
        self.requests = 0
        self.actions = []
        self.contacts = ''
        self.helper_reads = 0

    def shell(self, command):
        if command == 'cat guest.pid':
            return str(PID)
        parts = command.split()
        if parts[0] == 'mkdir':
            self.requests += 1
            assert parts[1] == f'request-{self.requests}'
            return ''
        if parts[0] == 'timeout':
            return ''
        assert parts[:6] == ['sh', 'gpu-device.sh', self.app, RUN, 'action', str(PID)]
        tab = parts[6]
        if len(parts) == 8:
            assert parts[7] == str(1 + len(self.actions))
            journey = ('browse','library')*2 if self.app == 'aidoku' else ('library','sources')*2
            assert journey[len(self.actions)] == tab
        else:
            assert len(parts) == 7 and self.app == 'feather' and tab == 'library'
        self.actions.append(tab)
        if self.defect != 'missing touch':
            target = 'UIView' if self.defect == 'wrong touch hit' else 'UITabBarButton>UITabBar'
            x = {'aidoku': {'library':36, 'browse':108}, 'feather': {'sources':60, 'library':180}}[self.app][tab]
            self.contacts += (
                f'[touch] down x={x} y=788 id=0\n'
                f'[touch] hit window=UIWindow@1 leaf.window=same responder=UITabBarButton chain={target}\n'
                '[touch] direct phase=3 setters=5/5\n'
            )
        return ''

    def _current_picture(self):
        if self.lead_blank and self.requests == 1:
            blank = self.out / 'lead-blank.png'
            if not blank.exists():
                save_rgb_png(np.full((800, 360, 3), 255, dtype=np.uint8), blank)
            return blank
        idx = min(len(self.actions), len(self.pictures) - 1)
        return self.pictures[idx]

    def pull(self, name):
        dest = self.out / name
        pic = self._current_picture()
        if name.endswith('.meta'):
            meta_app = 'aidoku' if (self.defect == 'foreign app' and self.app == 'feather') else self.app
            mark = hashlib.sha256(f'{self.app}:{RUN}:{PID}'.encode()).hexdigest()[:8]
            if self.defect == 'watermark':
                mark = '00000000'
            raster = subprocess.check_output(['magick', str(pic), '-depth', '8', 'rgba:-'])
            digest = '0' * 64 if self.defect == 'wrong raster' else hashlib.sha256(raster).hexdigest()
            dest.write_text(f'{meta_app} {RUN} {PID} 7 11 {self.requests} {100 + self.requests} {mark} {digest}\n')
        else:
            shutil.copyfile(pic, dest)
        return dest

    def log(self, name):
        w, h = 360 * self.scale, 800 * self.scale
        if name == 'control.log':
            return (
                f'[tabbar-visual] accepted single guest pid={PID}\n'
                f'[hostpresent] client HELLO {w}x{h} stride={w * 4} -> INFO 1440x3200 scale=1.33 session=1\n'
            )
        if name == 'guest.log':
            marker = (
                '/data/local/tmp/ioswine/Aidoku.app/Aidoku: 5 descriptors'
                if self.app == 'aidoku'
                else '/data/local/tmp/ioswine/Feather.app/Feather: 17 descriptors'
            )
            vib_count = 4 if self.app == 'aidoku' else 2
            lines = [
                f'[tlv] {marker}',
                '[ca-layers] armed source=UIWindow.layer snapshot=off',
            ]
            if self.defect == 'cpu snapshot':
                lines.append('[snapshot] frame 1 720x1600 windows=1 rc=0 src=pump')
            if self.defect == 'decline vibrant only':
                lines.append('[ca-layers] declined reason=filter-order-or-type layer=CALayer')
                lines.append('[ca-layers] vibrant list=filters index=0 matrixValueClass=NSConcreteValue finite=1 identity=0')
            if self.contacts:
                lines.append(self.contacts.rstrip('\n'))
            vib_field = ''
            if self.defect == 'vibrant zero':
                vib_field = ' vibrant=0'
            elif self.defect not in ('no vibrant', 'decline vibrant only', 'guest missing vibrant'):
                vib_field = f' vibrant={vib_count}'
            output_mode = 'readback' if self.defect == 'readback output' else 'scanout'
            frame_num = (1 + len(self.actions)) if self.static_frames else self.requests
            lines.append(
                f'[ca-layers] accepted frame={frame_num} windows=1 nodes=48 draws=22 textures=12 '
                f'uploaded=2 reused=10 images=10 surfaces=0 stores=2 tinted=4{vib_field} backdrops=0 output={output_mode}'
            )
            if self.defect == 'pre-release scene' and len(self.actions) == 3:
                lines[-2], lines[-1] = lines[-1], lines[-2]
            return '\n'.join(lines) + '\n'

        # helper.log
        self.helper_reads += 1
        dev_line = (
            'IWM1 device: llvmpipe (LLVM 19.1.0, 256 bits) | Vulkan 1.3'
            if self.defect == 'software vulkan'
            else 'IWM1 device: Turnip Adreno (TM) 730 | turnip Mesa driver Mesa 26.3.1 | Vulkan 1.4.363'
        )
        lines = ['direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/turnip-ad07xx-080.so', dev_line]
        if self.defect != 'missing ahb':
            ahb_dim = '360x800' if self.defect == 'wrong ahb size' else f'{w}x{h}'
            lines.append(f'IWM2 AHB negotiated: guest={PID} RGBA8 {ahb_dim} stride={w + 8} buffers=2')
        if self.defect != 'missing iwc1' and not (self.defect == 'late iwc1' and self.helper_reads == 1):
            lines.append('IWC1 complete generation=42 frame=1 released=0 latch_ns=999123 present_fence=true')
        draws = 0 if self.defect == 'no op20' else 22
        rb = 'true' if self.defect == 'pixel readback' else 'false'
        vib_count = 4 if self.app == 'aidoku' else 2
        if self.defect == 'vibrant mismatch':
            h_vib = f' vibrant={vib_count - 1}'
        elif self.defect == 'vibrant zero':
            h_vib = ' vibrant=0'
        elif self.defect in ('no vibrant', 'decline vibrant only', 'helper missing vibrant'):
            h_vib = ''
        else:
            h_vib = f' vibrant={vib_count}'
        frame_num = (1 + len(self.actions)) if self.static_frames else self.requests
        lines.append(
            f'IWM2 layer frame={frame_num} draws={draws} output=1 pixel_readback={rb}'
            f'{h_vib} scene_commands=0123456789abcdef'
        )
        return '\n'.join(lines) + '\n'


class TabBarVisualTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch_parent = Path(__file__).resolve().parents[3] / 'build'
        scratch_parent.mkdir(parents=True, exist_ok=True)
        cls.tmp = tempfile.TemporaryDirectory(dir=scratch_parent, prefix='tabbar-unit-')
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.root = Path(cls.tmp.name)
        cls.refs = references(BUILD, 'both')
        cls.pos = build_positive_images(cls.root, cls.refs)

    # --- Positive controls ---

    def test_positive_aidoku_library_scale3_and_scale4(self):
        for scale in (3, 4):
            with self.subTest(scale=scale):
                out = Path(tempfile.mkdtemp(dir=self.root))
                dev = SoftwareStage('aidoku', [self.pos['aidoku_library']], out, scale=scale)
                receipts = controller(dev, out, 'aidoku', RUN, self.refs, scale, retry_delay=0)
                self.assertEqual(len(receipts), 1)
                self.assertEqual(dev.actions, [])
                self.assertTrue((out / 'library.png').is_file())
                rec = json.loads((out / 'library.json').read_text())
                self.assertEqual(rec['scene']['ahb'], f'{360 * scale}x{800 * scale}')
                self.assertEqual(rec['scene']['guest_vibrant_draws'], 4)
                self.assertEqual(len(rec['visual']['tab_icons']), 5)
                self.assertTrue(rec['visual']['tab_icons'][0]['active'])
                self.assertTrue(all(not t['active'] for t in rec['visual']['tab_icons'][1:]))
                self.assertGreaterEqual(rec['visual']['active_vs_inactive_chroma_gap'], 35.0)

    def test_positive_feather_sequence_sources_to_library(self):
        out = Path(tempfile.mkdtemp(dir=self.root))
        dev = SoftwareStage(
            'feather', [self.pos['feather_sources'], self.pos['feather_library']], out, scale=3
        )
        receipts = controller(dev, out, 'feather', RUN, self.refs, 3, sources_only=False, retry_delay=0)
        self.assertEqual([r['stage'] for r in receipts], ['sources', 'library'])
        self.assertEqual(dev.actions, ['library'])
        self.assertTrue((out / 'sources.png').is_file())
        self.assertTrue((out / 'library.png').is_file())
        src_rec = json.loads((out / 'sources.json').read_text())
        lib_rec = json.loads((out / 'library.json').read_text())
        self.assertTrue(src_rec['visual']['tab_icons'][0]['active'])
        self.assertFalse(src_rec['visual']['tab_icons'][1]['active'])
        self.assertFalse(lib_rec['visual']['tab_icons'][0]['active'])
        self.assertTrue(lib_rec['visual']['tab_icons'][1]['active'])

    def test_positive_feather_sources_only_zero_touches(self):
        out = Path(tempfile.mkdtemp(dir=self.root))
        dev = SoftwareStage('feather', [self.pos['feather_sources']], out, scale=3)
        receipts = controller(dev, out, 'feather', RUN, self.refs, 3, sources_only=True, retry_delay=0)
        self.assertEqual([r['stage'] for r in receipts], ['sources'])
        self.assertEqual(dev.actions, [])

    def test_two_round_trips_one_authenticated_guest(self):
        for app, home, away in [('aidoku','library','browse'), ('feather','sources','library')]:
            with self.subTest(app=app):
                refs = references(BUILD, app, repeat=True)
                images = ([BUILD / '082-aidoku-5tab-zeus-vW6rse1a' / f'frame-{n:02d}.png' for n in (3,5)]
                          if app == 'aidoku' else [self.pos['feather_sources'], self.pos['feather_library']])
                out = Path(tempfile.mkdtemp(dir=self.root))
                dev = SoftwareStage(app, images*2 + images[:1], out)
                visits = controller(dev, out, app, RUN, refs, 3, retry_delay=0, repeat=True)
                self.assertEqual(dev.actions, [away,home]*2)
                self.assertEqual([v['stage'] for v in visits], [home,away,home,away,home])
                self.assertEqual([v['verified_taps'] for v in visits], list(range(5)))
                for step, v in enumerate(visits):
                    self.assertTrue((out / f"{step:02d}-{v['stage']}.json").is_file())
                    self.assertTrue(v['visual']['tab_icons'][step % 2]['active'])
                self.assertEqual(visits[0]['rgba_sha256'], visits[4]['rgba_sha256'])

    def test_repeat_stops_at_first_unconfirmed_visit(self):
        home, away = self.pos['feather_sources'], self.pos['feather_library']
        for fault in ('frozen page', 'selection only', 'content only', 'pre-release scene'):
            with self.subTest(fault=fault):
                out = Path(tempfile.mkdtemp(dir=self.root))
                rgb = load_rgb360(away if fault in ('content only','pre-release scene') else home)
                if fault == 'selection only': rgb[750:] = load_rgb360(away)[750:]
                if fault == 'content only': rgb[750:] = load_rgb360(home)[750:]
                bad = save_rgb_png(rgb, out/'candidate.png')
                dev = SoftwareStage('feather', [home,away,home,bad,home], out, defect=fault)
                with self.assertRaises(ValueError):
                    controller(dev, out, 'feather', RUN, self.refs, 3, retry_delay=0, max_attempts=2, repeat=True)
                self.assertEqual(dev.actions, ['library','sources','library'])
                failure = json.loads((out/'failure-03-library.json').read_text())
                self.assertTrue((out/'01-library.png').is_file())
                self.assertFalse((out/'04-sources.png').exists())
                if fault == 'pre-release scene':
                    self.assertIn('no newer accepted textured guest scene', failure['error'])
                else:
                    self.assertEqual(failure['first_visual_mismatch'], 'capture-4.png')
                    first = json.loads((out/'first-mismatch-03-library.json').read_text())
                    self.assertEqual(first['capture'], 'capture-4.png')
                    self.assertEqual((out/'first-mismatch-03-library.png').read_bytes(),bad.read_bytes())

    def test_archived_browse_selection_precedes_page_content(self):
        # This real 082 frame already has the red Browse tab and the Browse
        # title/search bar, but the globe, No Sources and guide have not drawn.
        refs = references(BUILD, 'aidoku', repeat=True)
        early = viewport(BUILD/'082-aidoku-5tab-zeus-vW6rse1a/frame-04.png')
        with self.assertRaises(VisualMismatch) as fail:
            recognize(refs, early, 'aidoku', 'browse')
        diag = fail.exception.diagnostics
        self.assertTrue(all(not icon['failures'] for icon in diag['tab_icons']))
        self.assertEqual(diag['landmark_scores']['no_sources'], 0)

    def test_positive_subpixel_resampled_and_light_gray_tabbar(self):
        """Real 3x->1x bilinear downscale and translucent #f2f2f7 tab bar still pass cleanly."""
        # Aidoku over #f2f2f7 bar with real vibrant matrix + bilinear 0.5px phase shift.
        rgb = self.refs['frames']['aidoku_library'].rgb.copy()
        bar_bg = np.array([242, 242, 247], dtype=np.uint8)
        # Replace white tab-bar pixels above labels with #f2f2f7, preserving active Library icon.
        tab_band = rgb[748:786, :]
        is_white = tab_band.min(axis=2) > 245
        tab_band[is_white] = bar_bg
        for name, cx in (('browse', 106), ('history', 179), ('settings', 251), ('search', 322)):
            compose_vibrant_icon(rgb, cx, self.refs['silhouettes'][f'aidoku:{name}'])
        base_png = save_rgb_png(rgb, self.root / 'gray-bar-base.png')
        shifted_png = self.root / 'gray-bar-subpx.png'
        subprocess.run(
            ['magick', str(base_png), '-distort', 'SRT', '0,0 1 0 0.5,0.5', '-filter', 'Triangle',
             '-resize', '360x800!', '-strip', str(shifted_png)],
            check=True,
        )
        diag = recognize(self.refs, viewport(shifted_png), 'aidoku', 'library')
        self.assertEqual(diag['failures'], [])

    def test_positive_splash_then_settled_frame_retains_rejected_capture(self):
        out = Path(tempfile.mkdtemp(dir=self.root))
        dev = SoftwareStage('aidoku', [self.pos['aidoku_library']], out, lead_blank=True)
        receipts = controller(dev, out, 'aidoku', RUN, self.refs, 3, retry_delay=0)
        self.assertEqual(receipts[0]['request'], 2)
        self.assertTrue((out / 'capture-1.png').is_file())
        self.assertTrue((out / 'capture-1.diag.json').is_file())
        self.assertTrue((out / 'library.png').is_file())

    def test_positive_static_feather_single_frame_per_page_and_late_iwc1(self):
        # Single static frame=1 on Sources (with lead blank on capture-1 and late IWC1 on capture-2),
        # then one static frame per tapped page across the full repeat round trip.
        out = Path(tempfile.mkdtemp(dir=self.root))
        images = [self.pos['feather_sources'], self.pos['feather_library']]
        dev = SoftwareStage(
            'feather', images * 2 + images[:1], out, scale=3,
            defect='late iwc1', lead_blank=True, static_frames=True,
        )
        visits = controller(dev, out, 'feather', RUN, self.refs, 3, retry_delay=0, repeat=True)
        self.assertEqual(dev.actions, ['library', 'sources', 'library', 'sources'])
        self.assertEqual([v['scene']['app_frame'] for v in visits], [1, 2, 3, 4, 5])
        # capture-1 was lead blank; capture-2 confirmed Sources via log recheck without burning request-3.
        self.assertEqual(visits[0]['request'], 2)
        self.assertEqual(dev.requests, 6)
        self.assertGreaterEqual(dev.helper_reads, 6)

    def test_java_request_gate_static_capture_and_gutter_layout(self):
        here = Path(__file__).resolve().parent
        out = Path(tempfile.mkdtemp(dir=self.root))
        subprocess.run(
            ['javac', '--release', '8', '-d', str(out),
             str(here / 'TabBarRequestGate.java'), str(here / 'TabBarRequestGateTest.java')],
            check=True,
        )
        res = subprocess.run(
            ['java', '-cp', str(out), 'org.ioswine.tests.surface.TabBarRequestGateTest', str(out)],
            capture_output=True, text=True, check=True,
        )
        self.assertIn('PASS TabBarRequestGateTest', res.stdout)

    # --- Negative visual oracle controls ---

    def test_negative_raw_cpu_snapshots_without_vibrant_icons_fail(self):
        """Unmodified CPU snapshots omit inactive tab-bar icons and MUST fail."""
        for app, stage, key in (
            ('aidoku', 'library', 'aidoku_library'),
            ('feather', 'sources', 'feather_sources'),
            ('feather', 'library', 'feather_library'),
        ):
            with self.subTest(app=app, stage=stage):
                path = save_rgb_png(self.refs['frames'][key].rgb, self.root / f'raw-cpu-{app}-{stage}.png')
                with self.assertRaisesRegex(VisualMismatch, 'missing icon'):
                    recognize(self.refs, viewport(path), app, stage)

    def test_negative_blank_white_and_black_screens_fail(self):
        for name, val in (('white', 255), ('black', 0)):
            path = save_rgb_png(np.full((800, 360, 3), val, dtype=np.uint8), self.root / f'blank-{name}.png')
            for app, stage in (('aidoku', 'library'), ('feather', 'sources'), ('feather', 'library')):
                with self.subTest(blank=name, app=app, stage=stage):
                    with self.assertRaises(VisualMismatch):
                        recognize(self.refs, viewport(path), app, stage)

    def test_negative_shifted_screen_and_shifted_tab_icon_fail(self):
        # Full-frame 10px shift
        aidoku_rgb = load_rgb360(self.pos['aidoku_library'])
        shifted = np.full_like(aidoku_rgb, 255)
        shifted[:, 10:] = aidoku_rgb[:, :-10]
        p_full = save_rgb_png(shifted, self.root / 'shifted-full.png')
        with self.assertRaises(VisualMismatch):
            recognize(self.refs, viewport(p_full), 'aidoku', 'library')

        # Single tab icon shifted by 8px horizontally
        one_shift = aidoku_rgb.copy()
        band = one_shift[ICON_Y0:ICON_Y1, 159:200].copy()
        one_shift[ICON_Y0:ICON_Y1, 159:200] = 255
        one_shift[ICON_Y0:ICON_Y1, 167:208] = band
        p_icon = save_rgb_png(one_shift, self.root / 'shifted-icon.png')
        with self.assertRaisesRegex(VisualMismatch, 'history.*(shifted|silhouette)'):
            recognize(self.refs, viewport(p_icon), 'aidoku', 'library')

    def test_negative_missing_single_tab_icon_fails(self):
        # Erase one inactive icon in Aidoku (History)
        aidoku_rgb = load_rgb360(self.pos['aidoku_library'])
        aidoku_rgb[ICON_Y0:ICON_Y1, 159:200] = 255
        p_a = save_rgb_png(aidoku_rgb, self.root / 'missing-aidoku-history.png')
        with self.assertRaisesRegex(VisualMismatch, 'tab history: missing icon'):
            recognize(self.refs, viewport(p_a), 'aidoku', 'library')

        # Erase Settings icon in Feather Sources
        feather_rgb = load_rgb360(self.pos['feather_sources'])
        feather_rgb[ICON_Y0:ICON_Y1, 279:320] = 255
        p_f = save_rgb_png(feather_rgb, self.root / 'missing-feather-settings.png')
        with self.assertRaisesRegex(VisualMismatch, 'tab settings: missing icon'):
            recognize(self.refs, viewport(p_f), 'feather', 'sources')

        # Erase active icon in Feather Library
        flib_rgb = load_rgb360(self.pos['feather_library'])
        flib_rgb[ICON_Y0:ICON_Y1, 159:200] = 255
        p_fl = save_rgb_png(flib_rgb, self.root / 'missing-feather-active.png')
        with self.assertRaisesRegex(VisualMismatch, 'tab library: missing icon'):
            recognize(self.refs, viewport(p_fl), 'feather', 'library')

    def test_negative_fake_black_or_solid_box_or_wrong_color_inactive_icon_fails(self):
        # Crushed pure-black inactive icon (not vibrant gray)
        rgb_black = load_rgb360(self.pos['aidoku_library'])
        mask = self.refs['silhouettes']['aidoku:browse']
        patch = rgb_black[ICON_Y0:ICON_Y1, 106 - ICON_HALF_W:106 + ICON_HALF_W + 1]
        patch[mask] = [0, 0, 0]
        p_black = save_rgb_png(rgb_black, self.root / 'fake-black-inactive.png')
        with self.assertRaisesRegex(VisualMismatch, 'luminance'):
            recognize(self.refs, viewport(p_black), 'aidoku', 'library')

        # Solid gray square in Feather Settings slot (fails fill-ratio check)
        rgb_box = load_rgb360(self.pos['feather_sources'])
        rgb_box[757:781, 287:311] = [153, 153, 153]
        p_box = save_rgb_png(rgb_box, self.root / 'fake-solid-box.png')
        with self.assertRaisesRegex(VisualMismatch, 'fill ratio'):
            recognize(self.refs, viewport(p_box), 'feather', 'sources')

        # Chromatic red inactive icon (fails neutrality + active/inactive separation)
        rgb_col = load_rgb360(self.pos['aidoku_library'])
        patch = rgb_col[ICON_Y0:ICON_Y1, 106 - ICON_HALF_W:106 + ICON_HALF_W + 1]
        patch[mask] = [255, 60, 95]
        p_col = save_rgb_png(rgb_col, self.root / 'fake-chromatic-inactive.png')
        with self.assertRaisesRegex(VisualMismatch, 'chromatic'):
            recognize(self.refs, viewport(p_col), 'aidoku', 'library')

    def test_negative_missing_page_landmarks_and_cross_app_swaps_fail(self):
        # Erase Aidoku "Library" title
        rgb = load_rgb360(self.pos['aidoku_library'])
        rgb[46:92, 12:146] = 255
        p_title = save_rgb_png(rgb, self.root / 'missing-aidoku-title.png')
        with self.assertRaisesRegex(VisualMismatch, 'page landmarks mismatch'):
            recognize(self.refs, viewport(p_title), 'aidoku', 'library')

        # Cross-app / cross-tab swaps
        with self.assertRaises(VisualMismatch):
            recognize(self.refs, viewport(self.pos['aidoku_library']), 'feather', 'sources')
        with self.assertRaises(VisualMismatch):
            recognize(self.refs, viewport(self.pos['feather_library']), 'feather', 'sources')
        with self.assertRaises(VisualMismatch):
            recognize(self.refs, viewport(self.pos['feather_sources']), 'feather', 'library')

        # In-place icon swaps (same tab bar colors/landmarks, swapped glyph silhouettes)
        aidoku_swap = load_rgb360(self.pos['aidoku_library'])
        a_set = aidoku_swap[ICON_Y0:ICON_Y1, 251 - ICON_HALF_W:251 + ICON_HALF_W + 1].copy()
        a_src = aidoku_swap[ICON_Y0:ICON_Y1, 322 - ICON_HALF_W:322 + ICON_HALF_W + 1].copy()
        aidoku_swap[ICON_Y0:ICON_Y1, 251 - ICON_HALF_W:251 + ICON_HALF_W + 1] = a_src
        aidoku_swap[ICON_Y0:ICON_Y1, 322 - ICON_HALF_W:322 + ICON_HALF_W + 1] = a_set
        p_aswap = save_rgb_png(aidoku_swap, self.root / 'swap-aidoku-icons.png')
        with self.assertRaisesRegex(VisualMismatch, 'silhouette mismatch'):
            recognize(self.refs, viewport(p_aswap), 'aidoku', 'library')

        # Hollow gray square in Aidoku Search slot (passes fill ratio, must fail silhouette)
        aidoku_hollow = load_rgb360(self.pos['aidoku_library'])
        aidoku_hollow[ICON_Y0:ICON_Y1, 322 - ICON_HALF_W:322 + ICON_HALF_W + 1] = 255
        aidoku_hollow[757:781, 310:334] = [153, 153, 153]
        aidoku_hollow[760:778, 313:331] = 255
        p_hollow = save_rgb_png(aidoku_hollow, self.root / 'hollow-box-search.png')
        with self.assertRaisesRegex(VisualMismatch, 'search.*silhouette mismatch'):
            recognize(self.refs, viewport(p_hollow), 'aidoku', 'library')

        # In-place Feather Sources <-> Library icon swap (preserving each slot's tint)
        f_swap = load_rgb360(self.pos['feather_sources'])
        f_swap[ICON_Y0:ICON_Y1, 179 - ICON_HALF_W:179 + ICON_HALF_W + 1] = 255
        compose_vibrant_icon(f_swap, 179, self.refs['silhouettes']['feather:sources'])
        p_fswap = save_rgb_png(f_swap, self.root / 'swap-feather-library-icon.png')
        with self.assertRaisesRegex(VisualMismatch, 'library.*silhouette mismatch'):
            recognize(self.refs, viewport(p_fswap), 'feather', 'sources')

    # --- Negative security / log / controller controls ---

    def test_negative_controller_faults_fail_closed_and_retain_diagnostics(self):
        cases = [
            ('watermark', 'aidoku', []),
            ('wrong raster', 'aidoku', []),
            ('foreign app', 'feather', []),
            ('cpu snapshot', 'aidoku', []),
            ('readback output', 'aidoku', []),
            ('pixel readback', 'aidoku', []),
            ('software vulkan', 'aidoku', []),
            ('missing ahb', 'aidoku', []),
            ('wrong ahb size', 'aidoku', []),
            ('missing iwc1', 'aidoku', []),
            ('no op20', 'aidoku', []),
            ('no vibrant', 'aidoku', []),
            ('guest missing vibrant', 'aidoku', []),
            ('helper missing vibrant', 'aidoku', []),
            ('vibrant zero', 'aidoku', []),
            ('decline vibrant only', 'aidoku', []),
            ('vibrant mismatch', 'aidoku', []),
            ('missing touch', 'feather', ['library']),
            ('wrong touch hit', 'feather', ['library']),
        ]
        for defect, app, expected_actions in cases:
            with self.subTest(defect=defect, app=app):
                out = Path(tempfile.mkdtemp(dir=self.root))
                pics = (
                    [self.pos['aidoku_library']]
                    if app == 'aidoku'
                    else [self.pos['feather_sources'], self.pos['feather_library']]
                )
                dev = SoftwareStage(app, pics, out, scale=3, defect=defect)
                with self.assertRaises(ValueError):
                    controller(dev, out, app, RUN, self.refs, 3, retry_delay=0, max_attempts=2)
                self.assertEqual(dev.actions, expected_actions)
                if defect not in ('watermark', 'wrong raster', 'foreign app'):
                    stage = 'library' if expected_actions == ['library'] or app == 'aidoku' else 'sources'
                    self.assertTrue((out / 'capture-1.png').is_file())
                    self.assertTrue((out / f'mismatch-{stage}.png').is_file())
                    fail_doc = json.loads((out / f'failure-{stage}.json').read_text())
                    self.assertIn('error', fail_doc)
                    self.assertIn('capture', fail_doc)

    def test_negative_mismatch_retains_visual_metrics(self):
        out = Path(tempfile.mkdtemp(dir=self.root))
        raw_cpu = save_rgb_png(self.refs['frames']['aidoku_library'].rgb, out / 'raw-cpu-src.png')
        dev = SoftwareStage('aidoku', [raw_cpu], out, scale=3)
        with self.assertRaisesRegex(ValueError, 'missing icon'):
            controller(dev, out, 'aidoku', RUN, self.refs, 3, retry_delay=0, max_attempts=2)
        self.assertTrue((out / 'capture-1.png').is_file())
        self.assertTrue((out / 'capture-2.png').is_file())
        self.assertTrue((out / 'mismatch-library.png').is_file())
        diag = json.loads((out / 'failure-library.json').read_text())
        self.assertEqual(len(diag['visual']['tab_icons']), 5)
        self.assertEqual(diag['visual']['tab_icons'][1]['area'], 0)

    def test_scene_receipt_requires_matching_guest_and_helper_vibrant_counts(self):
        """Both guest accepted vibrant=<n> and helper layer vibrant=<n> must match and be > 0."""
        ctrl = (
            f'[tabbar-visual] accepted single guest pid={PID}\n'
            '[hostpresent] client HELLO 1080x2400 stride=4320 -> INFO 1440x3200 scale=1.33 session=1\n'
        )
        guest_with_vib = (
            '[tlv] /data/local/tmp/ioswine/Aidoku.app/Aidoku: 5 descriptors\n'
            '[ca-layers] armed source=UIWindow.layer snapshot=off\n'
            '[ca-layers] accepted frame=5 windows=1 nodes=48 draws=22 textures=12 '
            'uploaded=2 reused=10 images=10 surfaces=0 stores=2 tinted=4 vibrant=4 backdrops=0 output=scanout\n'
        )
        guest_no_vib = (
            '[tlv] /data/local/tmp/ioswine/Aidoku.app/Aidoku: 5 descriptors\n'
            '[ca-layers] armed source=UIWindow.layer snapshot=off\n'
            '[ca-layers] accepted frame=5 windows=1 nodes=48 draws=22 textures=12 backdrops=0 output=scanout\n'
        )
        helper_head = (
            'direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/turnip-ad07xx-080.so\n'
            'IWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4.363\n'
            f'IWM2 AHB negotiated: guest={PID} RGBA8 1080x2400 stride=1088 buffers=2\n'
            'IWC1 complete generation=9 frame=1 released=0 latch_ns=12345\n'
        )
        helper_with_vib = (
            helper_head
            + 'IWM2 layer frame=5 draws=22 output=1 pixel_readback=false vibrant=4 scene_commands=0123456789abcdef\n'
        )
        helper_no_vib = (
            helper_head
            + 'IWM2 vibrant_matrix id=1\n'
            + 'IWM2 layer frame=5 draws=22 output=1 pixel_readback=false scene_commands=0123456789abcdef\n'
        )
        helper_mismatch = (
            helper_head
            + 'IWM2 layer frame=5 draws=22 output=1 pixel_readback=false vibrant=3 scene_commands=0123456789abcdef\n'
        )
        rec = scene_receipt('aidoku', guest_with_vib, helper_with_vib, ctrl, PID, 3, 0, require_vibrant=True)
        self.assertEqual(rec['guest_vibrant_draws'], 4)
        self.assertEqual(rec['helper_vibrant_draws'], 4)

        # Missing guest vibrant=<n>, missing helper vibrant=<n>, op21-only, and count mismatch must all fail.
        with self.assertRaisesRegex(ValueError, 'vibrant'):
            scene_receipt('aidoku', guest_no_vib, helper_with_vib, ctrl, PID, 3, 0, require_vibrant=True)
        with self.assertRaisesRegex(ValueError, 'vibrant'):
            scene_receipt('aidoku', guest_with_vib, helper_no_vib, ctrl, PID, 3, 0, require_vibrant=True)
        with self.assertRaisesRegex(ValueError, 'vibrant'):
            scene_receipt('aidoku', guest_no_vib, helper_no_vib, ctrl, PID, 3, 0, require_vibrant=True)
        with self.assertRaisesRegex(ValueError, 'mismatch'):
            scene_receipt('aidoku', guest_with_vib, helper_mismatch, ctrl, PID, 3, 0, require_vibrant=True)

    def test_negative_reference_hash_and_wrong_guest_app(self):
        fake_build = Path(tempfile.mkdtemp(dir=self.root))
        target = fake_build / '077-aidoku-views' / 'classic-library.png'
        target.parent.mkdir(parents=True)
        save_rgb_png(np.full((800, 360, 3), 255, dtype=np.uint8), target)
        with self.assertRaisesRegex(ValueError, 'wrong reference hash'):
            references(fake_build, 'aidoku')

        ctrl = (
            f'[tabbar-visual] accepted single guest pid={PID}\n'
            '[hostpresent] client HELLO 1080x2400 stride=4320 -> INFO 1440x3200 scale=1.33 session=1\n'
        )
        aidoku_guest = (
            '[tlv] /data/local/tmp/ioswine/Aidoku.app/Aidoku: 5 descriptors\n'
            '[ca-layers] armed source=UIWindow.layer snapshot=off\n'
            '[ca-layers] accepted frame=5 windows=1 nodes=48 draws=22 textures=12 backdrops=0 vibrant=4 output=scanout\n'
        )
        helper_ok = (
            'direct Android Vulkan HAL vk0: /data/local/tmp/ioswine/turnip-ad07xx-080.so\n'
            'IWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4.363\n'
            f'IWM2 AHB negotiated: guest={PID} RGBA8 1080x2400 stride=1088 buffers=2\n'
            'IWC1 complete generation=9 frame=1 released=0 latch_ns=12345\n'
            'IWM2 vibrant_matrix id=1\n'
            'IWM2 layer frame=5 draws=22 output=1 pixel_readback=false vibrant=4 scene_commands=0123456789abcdef\n'
        )
        with self.assertRaisesRegex(ValueError, 'wrong guest'):
            scene_receipt('feather', aidoku_guest, helper_ok, ctrl, PID, 3, 0, require_vibrant=True)

        probe_guest = aidoku_guest + 'ClassicToolbarProbe\n'
        with self.assertRaisesRegex(ValueError, 'wrong guest'):
            scene_receipt('aidoku', probe_guest, helper_ok, ctrl, PID, 3, 0, require_vibrant=True)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('build', type=Path)
    BUILD = p.parse_args().build.resolve()
    unittest.main(argv=['test_tabbar_visual'], verbosity=2)
