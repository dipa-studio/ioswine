#!/usr/bin/env python3
"""Fake-phone tests for tools/real-gate.py (no device). The fake answers tools/dev.sh calls the way zeus does for
main's tools/surface-ui.py (automation API LAUNCH/STATUS/STOP broadcasts, --session-stop, screencap) and for the
passive tools/real-gate-dev.sh reads. Any Android input event (input tap/swipe/text/keyevent, uiautomator) fails
the test: rule 00, no screen clicking. Guest input goes through a fake surface-ui inject() when a test enables it.

  python3 -B tests/host/real_gate_test.py
"""
import importlib.util
import json
import os
import re
import shutil
import tempfile
import unittest
import zlib

import numpy as np

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.environ['REAL_GATE_SURFACE_UI'] = os.path.join(REPO, 'tools', 'surface-ui.py')
spec = importlib.util.spec_from_file_location('real_gate', os.path.join(REPO, 'tools', 'real-gate.py'))
rg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rg)
sui = rg.sui

SW, SH = 360, 800
SURF = (0, 28, 360, 734)
UP0 = 5000.0
MONO_OFF = 1234.5  # uptime - CLOCK_MONOTONIC on the fake phone (time spent suspended)
TOP = '''  View Hierarchy:
    DecorView@1[NativeActivity]
      android.widget.LinearLayout{1 V.E...... ........ 0,0-360,800}
        android.widget.FrameLayout{2 V.E...... ........ 0,14-360,800 #1020002 android:id/content}
          android.widget.FrameLayout{3 G.E...... ........ 0,0-360,786}
            android.view.SurfaceView{4 V.E...... ........ 0,0-50,50}
          android.view.SurfaceView{5 V.E...... ........ 0,14-360,720}
'''


def write_png(path, img):
    h, w, _ = img.shape
    raw = b''.join(b'\x00' + img[y].tobytes() for y in range(h))

    def chunk(t, d):
        c = t + d
        return len(d).to_bytes(4, 'big') + c + (zlib.crc32(c) & 0xffffffff).to_bytes(4, 'big')
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', w.to_bytes(4, 'big') + h.to_bytes(4, 'big') + bytes([8, 2, 0, 0, 0]))
                + chunk(b'IDAT', zlib.compress(raw, 1)) + chunk(b'IEND', b''))


def screen(kind, seed=0):
    """Full fake screen (SW x SH) with the guest content inside SURF."""
    img = np.full((SH, SW, 3), 20, np.uint8)
    x0, y0, x1, y1 = SURF
    g = img[y0:y1, x0:x1]
    rng = np.random.default_rng(seed)
    if kind == 'blank':
        g[:] = 255
    elif kind in ('feed', 'menu', 'blob', 'photo', 'shifted', 'consent', 'tiles'):
        g[:] = 245
        for r in range(30 if kind == 'shifted' else 0, g.shape[0] - 60, 60):  # text-ish rows and grey boxes
            g[r + 10:r + 14, 20:300] = 40
            g[r + 22:r + 26, 20:200] = 90
            g[r + 32:r + 54, 20:340] = 60 + (r * 7) % 180
        if kind == 'photo':
            for r in range(0, g.shape[0] - 100, 150):
                g[r:r + 100, 10:350] = rng.integers(0, 255, (100, 340, 3), dtype=np.uint8)
        if kind == 'menu':
            g[500:640, 180:350] = 255
            g[500:502, 180:350] = 150
        if kind == 'blob':
            g[380:700, 60:360] = 30
            g[500:640, 180:350] = 255
        if kind == 'tiles':  # image placeholders: big flat grey rectangles
            g[150:350, 20:340] = 200
            g[420:600, 20:340] = 190
        if kind == 'consent':
            g[560:650, 40:320] = (79, 195, 247)
    elif kind.startswith('num'):  # speedtest-ish: dark page with a changing number block
        g[:] = 25
        k = int(kind[3:])
        g[200:260, 100:100 + 20 * (k % 10 + 1)] = 230
        g[300:310, 40:320] = 120
    return img


class App:
    def __init__(self, bundle, fps=60.0, shots=None, die_after_inputs=None, commit_failed=False, idle_gap=None,
                 no_frame=False, hitch_every=0, hitch_ms=0, iwc1=True, renamed_guest=False):
        self.bundle, self.fps, self.shots = bundle, fps, shots or {}
        self.die_after_inputs, self.commit_failed, self.idle_gap = die_after_inputs, commit_failed, idle_gap
        self.no_frame = no_frame
        self.hitch_every, self.hitch_ms, self.iwc1 = hitch_every, hitch_ms, iwc1
        self.renamed_guest = renamed_guest


class FakeTime:
    def __init__(self, ph):
        self.ph = ph

    def time(self):
        return self.ph.now

    def sleep(self, s):
        self.ph.sleep(s)


class FakePhone:
    """zeus as seen through tools/dev.sh. Every call costs 0.25 s of fake time."""

    POINTS = (480.0, 942.0)

    def __init__(self, tmp, apps, locked=False, degraded=False, foreign=None, api=True, input_api=True):
        self.tmp, self.apps = tmp, {a.bundle: a for a in apps}
        self.locked, self.degraded, self.api, self.input_api = locked, degraded, api, input_api
        self.injected = []
        self.now = 0.0
        self.guest = foreign[0] if foreign else None
        self.alive = bool(foreign)
        self.foreign = foreign  # (bundle, etime, cmd)
        self.inputs, self.ninputs = [], 0
        self.launch_t = self.exit_t = None
        self.runs = ['run-1-old.log']
        self.stops = 0
        self.calls = []
        self.shotno = {}
        self.screen_override = {}

    def sleep(self, s):
        self.now += max(0.0, s)

    def clock(self):
        return self.now

    def up(self):
        return UP0 + self.now

    # ------------------------------------------------------------------ dev.sh
    def dev(self, verb, *args, timeout=60, check=True):
        self.now += 0.25
        self.calls.append((verb,) + args)
        assert timeout and timeout <= 300, 'every device call needs a bounded timeout'
        if verb == 'configured-serial':
            return 'synthetic-device\n'
        if verb in ('verify-device', 'push'):
            return ''
        if verb == 'pull':
            return self.pull(args[0], args[1])
        assert verb == 'root', verb
        cmd = args[0]
        if re.search(r'\binput\b|uiautomator|keyevent', cmd):
            raise AssertionError('screen input sent to zeus (rule 00): %s' % cmd)
        return self.root(cmd) + '[exit 0]\n'

    def root(self, cmd):
        m = re.match(r'sh /data/local/tmp/ioswine/\.rgate/rg\.sh (\w+)\s*(.*)$', cmd)
        if m:
            return self.rg(m.group(1), m.group(2).split())
        if cmd.startswith('mkdir -p /data/local/tmp/ioswine/.rgate'):
            return ''
        if 'am broadcast' in cmd:
            if not self.api:
                return 'Broadcast completed: result=0\n'
            a = re.search(r'action\.(\w+)', cmd).group(1)
            if a == 'STATUS':
                return 'Broadcast completed: result=0, data="%s"\n' % self.status_line()
            if a == 'LAUNCH':
                b = re.search(r'--es bundle (\S+)', cmd).group(1)
                if b not in self.apps:
                    return 'Broadcast completed: result=2, data="launch refused bundle=%s.app: not staged"\n' % b
                if self.alive:
                    return 'Broadcast completed: result=2, data="launch refused: busy"\n'
                self.guest, self.alive, self.launch_t = b, True, self.up()
                self.inputs, self.ninputs = [], 0
                self.runs.append('run-%d-%s.log' % (len(self.runs) + 1, b))
                return 'Broadcast completed: result=0, data="launch started bundle=%s.app"\n' % b
            if a == 'INPUT':
                if not self.input_api:
                    return 'Broadcast completed: result=0\n'
                return 'Broadcast completed: result=0, data="%s"\n' % self.input(cmd)
            if a == 'STOP':
                self.kill()
                return 'Broadcast completed: result=0, data="stop requested"\n'
        if cmd.startswith('am start') or cmd.startswith('cmd statusbar'):
            return ''
        if 'pidof ioswine-loader' in cmd:
            app = self.apps.get(self.guest)
            return '4242\n' if self.check_alive() and not (app and app.renamed_guest) else ''
        if cmd == 'ls -t /data/local/tmp/ioswine/runs | head -n 1':
            return self.runs[-1] + '\n'
        if '--session-stop' in cmd:
            self.kill()
            return 'session stopped\n'
        if cmd.startswith('screencap'):
            return ''
        m = re.match(r'cat /data/local/tmp/ioswine/runs/(\S+)$', cmd)
        if m:
            return self.run_log()
        if '.dev-select.sh' in cmd:
            assert cmd.partition(';')[0].split()[-1] == 'synthetic-device'
            return 'selected=%s previous=x enforce=Enforcing\n' % cmd.split()[2]
        raise AssertionError('unexpected root command: %s' % cmd)

    def kill(self):
        if self.alive:
            self.stops += 1
            self.exit_t = self.up()
        self.alive = False

    def check_alive(self):
        app = self.apps.get(self.guest)
        if app and app.die_after_inputs is not None and self.ninputs >= app.die_after_inputs and self.alive:
            self.alive, self.exit_t = False, self.up()
            self.crashed = True
        return self.alive

    def status_line(self):
        app = self.apps.get(self.guest)
        shown = int(bool(self.alive and app and not app.no_frame and self.up() - (self.launch_t or 0) > 2))
        st = 'running' if self.alive else 'idle'
        if self.foreign and self.guest == self.foreign[0] and '/.zr/' in self.foreign[2]:
            st = 'idle'  # a headless runner is not the launcher's guest
        if self.degraded:
            return ('state=%s app=- bundle=- pid=0 renderer=gpu screen=1440 backend=CPU_Classic frames=0 scanoutFrame=0 '
                    'frameShown=%d fps=0.0 ui=launcher root=0 probed=1 apps=3 failure=-' % (st, shown))
        return ('state=%s app=%s bundle=- pid=%d renderer=gpu screen=1440 backend=GPU_Turnip_scanout frames=9 '
                'scanoutFrame=9 frameShown=%d fps=60.0 ui=viewer root=1 probed=1 apps=21 failure=- points=%gx%g '
                'sinceLaunchMs=%d' % (st, self.guest or '-', 4242 if self.alive else 0, shown, *self.POINTS, self.since_ms()))

    def since_ms(self):
        if not self.alive:
            return 0
        if self.foreign and self.guest == self.foreign[0]:
            mm, ss = self.foreign[1].split(':')[-2:]
            return (int(mm) * 60 + int(ss)) * 1000
        return int((self.up() - (self.launch_t or self.up())) * 1000)

    def rg(self, c, a):
        if c == 'probe':
            app = self.apps.get(self.guest)
            alive = self.check_alive()
            if alive and app and app.renamed_guest and (len(a) < 2 or a[1] != '4242'):
                alive = False  # pidof misses it; only the STATUS pid finds it
            return 'probe t=%.2f alive=%d pid=%d lines=10 frames=5 mono=%d\n' % (
                self.up(), int(alive), 4242 if alive else 0, (self.up() - MONO_OFF) * 1e9)
        if c == 'kg':
            return ('focus: mCurrentFocus=Window{1 u0 NotificationShade}\n  mKeyguardShowing=true\n' if self.locked else
                    'focus: mCurrentFocus=Window{2 u0 org.ioswine.surface/android.app.NativeActivity}\n'
                    '  isKeyguardShowing=false\n  mWakefulness=Awake\n')
        if c == 'top':
            return TOP if self.alive else ''
        if c == 'who':
            if not self.alive:
                return ''
            if self.foreign and self.guest == self.foreign[0]:
                return 'pid=4242 etime=%s cmd=%s %s.app/%s\n' % (self.foreign[1], self.foreign[2], self.guest, self.guest)
            return 'pid=4242 etime=00:05 cmd=/data/local/tmp/ioswine/.iwg.x/ro/ioswine-loader %s.app/x\n' % self.guest
        if c == 'runs':
            return '\n'.join(reversed(self.runs)) + '\n'
        if c == 'selected':
            return 'ab' * 32 + '\n'
        raise AssertionError('unexpected rg.sh command %s' % c)

    def input(self, cmd):
        """Surface INPUT broadcast: a finger in iOS points through the presenter's touch path."""
        op = re.search(r'--es op (\w+)', cmd).group(1)
        f = {k: float(v) for k, v in re.findall(r'--ef (\w+) (\S+)', cmd)}
        ms = int((re.search(r'--ei ms (\d+)', cmd) or [0, 0])[1] or (100 if op == 'tap' else 300))
        w, h = self.POINTS
        assert all(0 <= f[k] <= (w if k.startswith('x') else h) for k in f), ('outside the guest', f)
        self.injected.append((op, f, ms))
        if not self.alive:
            return 'input refused: no guest'
        t0 = self.up()
        self.ninputs += 1
        self.inputs.append((t0, t0 + ms / 1000.0 + 1.0))
        return 'input %s ok' % op

    def pull(self, remote, local):
        os.makedirs(os.path.dirname(local), exist_ok=True)
        if remote.endswith('/.shot.png'):
            app = self.apps.get(self.guest)
            name = os.path.basename(local)[:-4]
            kind = (app.shots.get(name) or (app.shots.get('doom*') if name.startswith('doom-') else None)
                    if app else None) or 'feed'
            if callable(kind):
                kind = kind(self)
            write_png(local, screen(kind, seed=len(self.calls)))
            return ''
        raise AssertionError('unexpected pull %s' % remote)

    def run_log(self):
        app = self.apps[self.guest]
        L = ['=== ioswine launch start=1 app=bundle-%s ===' % app.bundle.lower(), 'IWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4']
        end = self.exit_t or self.up()
        new_ts, iv = [], 1.0 / app.fps
        t = self.launch_t + 1.0
        k = 0
        for a, b in self.inputs:
            tt = max(a, t)
            while tt < b:
                if not (app.idle_gap and a + 0.1 <= tt < a + 0.1 + app.idle_gap):
                    new_ts.append(tt)
                k += 1
                tt += iv + (app.hitch_ms / 1000.0 if app.hitch_every and k % app.hitch_every == 0 else 0)
            t = b
        for i, x in enumerate(new_ts):
            L.append('[ca-prof] t_ms=%d frame=%d gap_ms=%.1f total_us=4000 fallback=0 declined=- out=new' % (x * 1000, i + 1, iv * 1000))
            if app.iwc1:  # scanout latch a few ms later, on CLOCK_MONOTONIC
                L.append('IWC1 complete generation=7 frame=%d released=%d latch_ns=%d present_fence=true' % (
                    i + 1, i, (x + 0.004 - MONO_OFF) * 1e9))
        s = self.launch_t
        while s + 1.0 <= end:
            n = sum(1 for x in new_ts if s <= x < s + 1.0)
            L.append('[ca-prof-sum] t_ms=%d win_ms=1000 fps=%.1f p50_ms=16.7 p95_ms=20 max_ms=30 frames=%d captures=%d declines=0 '
                     'cpu_fallback_frames=0 tick_p95_us=4000 tick_max_us=5000 wait_us=0 upload_bytes=0 main_us=%d main_pct=%.1f '
                     'raster_us=0 skips=-' % ((s + 1.0) * 1000, n, n, max(n, 1), n * 4000, n * 0.4))
            s += 1.0
        if app.commit_failed:
            L.append('[ioswine-metal] commit-failed stage=encode-error reason="Only one color attachment is supported."')
        if getattr(self, 'crashed', False):
            L += ['[lsk CRASH] sig=11 pc=0x1 lr=0x2', '=== ioswine launch exit=139 duration=9s ===']
        else:
            L.append('=== ioswine launch exit=143 duration=30s ===')
        return '\n'.join(L) + '\n'


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='real-gate-test-', dir='/tmp/opencode' if os.path.isdir('/tmp/opencode') else None)
        self.cfg = rg.load_config()
        self.out = os.path.join(self.tmp, 'out')
        self.saved = (rg.OUTROOT, sui.dev, sui.time)
        rg.OUTROOT = os.path.join(self.tmp, 'outroot')
        sui._bal_flag[:] = ['--allow-background-activity-starts']

    def tearDown(self):
        rg.OUTROOT, sui.dev, sui.time = self.saved
        shutil.rmtree(self.tmp, ignore_errors=True)
        rg._IMG_CACHE.clear()

    def session(self, ph, app, inject=False, **kw):
        sui.dev = ph.dev
        sui.time = FakeTime(ph)
        ph.input_api = inject
        return rg.run_session(app, 't', self.out, self.cfg, rg.Phone(sui, sleep=ph.sleep), sleep=ph.sleep, clock=ph.clock, **kw)

    def report(self, apps, meta=None):
        rg._IMG_CACHE.clear()
        rep = rg.build_report('t', self.out, self.cfg, (), dict(meta or {}, apps=apps))
        rg.write_report(rep, self.out)
        return rep

    def checks(self, rep, app):
        return {c['name']: c for c in rep['apps'][app]['checks']}

    def md(self):
        with open(os.path.join(self.out, 'report.md')) as f:
            return f.read()


class SessionTests(Base):
    def test_surface_run_observes_renamed_guest_through_final_step(self):
        # A working app can set its process name. The old pidof-only check in
        # surface-ui.run() sent STOP after the first wait despite a running guest.
        ph = FakePhone(self.tmp, [App('Messenger', renamed_guest=True)])
        sui.dev = ph.dev
        sui.time = FakeTime(ph)
        sui.run('Messenger', self.out, ['wait:25', 'wait:35', 'status'])
        with open(os.path.join(self.out, 'timeline.txt')) as f:
            timeline = f.read()
        self.assertIn('alive_before_stop=True stopped=True', timeline)
        self.assertGreaterEqual(ph.exit_t - ph.launch_t, 60)
        self.assertEqual(ph.stops, 1)

    def test_never_sends_screen_input(self):
        for inject in (False, True):
            for key in self.cfg['order']:
                ph = FakePhone(self.tmp, [App(self.cfg['apps'][k]['bundle']) for k in self.cfg['order']])
                sess = self.session(ph, key, inject=inject)  # FakePhone.dev raises on any input/uiautomator
                self.assertTrue(sess['launched_ok'], (key, sess.get('error')))
                self.assertLess(sess['duration_s'], rg.SESSION_BUDGET + 5, key)
                self.assertEqual(ph.stops, 1, key)
                self.assertFalse(ph.alive, key)

    def test_passive_reddit_is_partial_not_pass(self):
        ph = FakePhone(self.tmp, [App('RedditApp', shots={'feed': 'feed'})])
        sess = self.session(ph, 'reddit')  # APK without the INPUT broadcast
        self.assertIn('scroll', sess['skipped_labels'])
        self.assertIn('INPUT', sess['skip_reasons']['scroll'])
        rep = self.report(['reddit'])
        c = self.checks(rep, 'reddit')
        for n in ('launched', 'first_frame', 'feed_visible', 'no_crash', 'helpers_ok'):
            self.assertEqual(c[n]['status'], 'PASS', (n, c[n]))
        for n in ('scroll_fps', 'scroll_not_frozen', 'declines', 'scrolled_moved'):
            self.assertEqual(c[n]['status'], 'PENDING', (n, c[n]))
        self.assertEqual(rep['apps']['reddit']['status'], 'PARTIAL')
        self.assertTrue(rep['overall'].startswith('INCOMPLETE'))
        self.assertIn('PENDING', self.md())

    def test_injected_reddit_scroll_passes(self):
        ph = FakePhone(self.tmp, [App('RedditApp', shots={'feed': 'feed', 'scrolled': 'shifted'})])
        sess = self.session(ph, 'reddit', inject=True)
        self.assertEqual(len([m for m in sess['marks'] if m['label'] == 'scroll']), 5)
        rep = self.report(['reddit'])
        c = self.checks(rep, 'reddit')
        self.assertEqual(rep['apps']['reddit']['status'], 'PASS', {k: (v['status'], v['value'], v['detail']) for k, v in c.items()})
        self.assertGreaterEqual(c['scroll_fps']['value'], 30)
        self.assertEqual(rep['overall'], 'PASS')
        self.assertIn('| reddit | PASS |', self.md())

    def test_fractions_become_status_points_and_back_is_an_edge_swipe(self):
        ph = FakePhone(self.tmp, [App('RedditApp')])
        sess = self.session(ph, 'reddit', inject=True)
        self.assertEqual(sess['points'], [480.0, 942.0])
        op, f, ms = ph.injected[0]
        self.assertEqual((op, ms), ('swipe', 300))
        self.assertEqual(f, {'x': 240.0, 'y': round(0.72 * 942, 1), 'x2': 240.0, 'y2': round(0.30 * 942, 1)})
        ph = FakePhone(self.tmp, [App('Telegram')])
        self.session(ph, 'telegram', inject=True)
        self.assertEqual(ph.injected[0], ('tap', {'x': 240.0, 'y': round(0.19 * 942, 1)}, 100))
        back = ph.injected[-1]
        self.assertEqual(back[0], 'swipe')
        self.assertEqual((back[1]['x'], back[1]['x2'], back[1]['y'], back[1]['y2']), (4.0, 288.0, 471.0, 471.0))

    def test_text_and_key_stay_pending(self):
        self.cfg['apps']['typing'] = {
            'bundle': 'DuckDuckGo', 'account': False,
            'steps': [['wait', 2], ['inject', 'tap', 0.5, 0.1, 'addr'], ['inject', 'text', 'ioswine', 'search'],
                      ['inject', 'key', 'enter', 'search'], ['wait', 2], ['shot', 'results']],
            'checks': [['launched'], ['addr_tapped', 'content', {'shot': 'results', 'needs': ['addr']}],
                       ['results_visible', 'content', {'shot': 'results', 'needs': ['search']}]]}
        ph = FakePhone(self.tmp, [App('DuckDuckGo')])
        sess = self.session(ph, 'typing', inject=True)
        self.assertIn('search', sess['skipped_labels'])
        self.assertEqual([op for op, f, ms in ph.injected], ['tap'])
        c = self.checks(self.report(['typing']), 'typing')
        self.assertEqual(c['results_visible']['status'], 'PENDING')
        self.assertIn('not supported', c['results_visible']['detail'])
        self.assertEqual(c['addr_tapped']['status'], 'PASS')

    def test_slow_and_frozen_scroll_fails(self):
        ph = FakePhone(self.tmp, [App('RedditApp', fps=8, idle_gap=1.2)])
        self.session(ph, 'reddit', inject=True)
        c = self.checks(self.report(['reddit']), 'reddit')
        self.assertEqual(c['scroll_fps']['status'], 'FAIL')
        self.assertEqual(c['scroll_not_frozen']['status'], 'FAIL')
        self.assertTrue(any('[ca-prof-sum]' in e for e in c['scroll_fps']['evidence']))

    def test_blank_feed_fails(self):
        ph = FakePhone(self.tmp, [App('RedditApp', shots={'feed': 'blank'})])
        self.session(ph, 'reddit')
        rep = self.report(['reddit'])
        c = self.checks(rep, 'reddit')
        self.assertEqual(c['feed_visible']['status'], 'FAIL')
        self.assertIn('single colour', c['feed_visible']['detail'])
        self.assertTrue(c['feed_visible']['shots'][0].endswith('feed.png'))
        self.assertEqual(rep['apps']['reddit']['status'], 'FAIL')

    def test_no_frame_fails_first_frame(self):
        ph = FakePhone(self.tmp, [App('RedditApp', no_frame=True)])
        self.session(ph, 'reddit')
        c = self.checks(self.report(['reddit']), 'reddit')
        self.assertEqual(c['first_frame']['status'], 'FAIL')

    def test_crash_during_scroll_fails(self):
        ph = FakePhone(self.tmp, [App('RedditApp', die_after_inputs=2)])
        sess = self.session(ph, 'reddit', inject=True)
        self.assertTrue(sess.get('died_during') or not sess.get('alive_end'))
        c = self.checks(self.report(['reddit']), 'reddit')
        self.assertEqual(c['no_crash']['status'], 'FAIL')
        self.assertTrue(any('lsk CRASH' in e for e in c['no_crash']['evidence']))

    def test_screen_locked_blocks_without_launching(self):
        ph = FakePhone(self.tmp, [App('RedditApp')], locked=True)
        sess = self.session(ph, 'reddit')
        self.assertEqual(sess['blocked'], rg.LOCKED_MSG)
        self.assertIsNone(ph.guest)
        self.assertFalse(any('LAUNCH' in ' '.join(c) for c in ph.calls))
        rep = self.report(['reddit'])
        self.assertEqual(rep['overall'], 'BLOCKED: ' + rg.LOCKED_MSG)
        self.assertIn('SCREEN LOCKED', self.md())

    def test_missing_api_blocks(self):
        ph = FakePhone(self.tmp, [App('RedditApp')], api=False)
        sess = self.session(ph, 'reddit')
        self.assertIn('automation API missing', sess['blocked'])
        self.assertIsNone(ph.guest)

    def test_foreign_guest_is_not_touched(self):
        ph = FakePhone(self.tmp, [App('RedditApp')], foreign=('Telegram', '04:45', '/data/local/tmp/ioswine/.zr/ioswine-loader'))
        sess = self.session(ph, 'reddit')
        self.assertIn('another guest', sess['blocked'])
        self.assertTrue(ph.alive)
        self.assertEqual(ph.stops, 0)
        ph = FakePhone(self.tmp, [App('RedditApp')], foreign=('Telegram', '00:20', '/data/local/tmp/ioswine/.iwg.a/ro/ioswine-loader'))
        sess = self.session(ph, 'reddit')
        self.assertIn('another guest', sess['blocked'])

    def test_orphan_launcher_guest_is_session_stopped_first(self):
        ph = FakePhone(self.tmp, [App('RedditApp')],
                       foreign=('Telegram', '04:45', '/data/local/tmp/ioswine/.iwg.abc/ro/ioswine-loader /dev/null/ioswine-gated-v1'))
        sess = self.session(ph, 'reddit')
        self.assertTrue(sess['orphan_stopped']['stopped'])
        self.assertTrue(sess['launched_ok'], sess.get('error'))
        self.assertEqual(ph.stops, 2)

    def test_renamed_guest_is_alive_through_the_status_pid(self):
        ph = FakePhone(self.tmp, [App('Messenger', renamed_guest=True)])
        sess = self.session(ph, 'messenger')
        self.assertTrue(sess['launched_ok'], sess.get('error'))
        self.assertFalse(sess.get('died_during'))
        c = self.checks(self.report(['messenger']), 'messenger')
        self.assertEqual(c['alive_60s']['status'], 'PASS', c['alive_60s'])
        self.assertEqual(c['no_crash']['status'], 'PASS', c['no_crash'])

    def test_renamed_foreign_guest_seen_through_status(self):
        ph = FakePhone(self.tmp, [App('RedditApp'), App('Telegram', renamed_guest=True)],
                       foreign=('Telegram', '00:20', '-'))
        sess = self.session(ph, 'reddit')
        self.assertIn('another guest', sess['blocked'])
        self.assertEqual(ph.stops, 0)
        ph = FakePhone(self.tmp, [App('RedditApp'), App('Telegram', renamed_guest=True)],
                       foreign=('Telegram', '04:45', '-'))
        sess = self.session(ph, 'reddit')
        self.assertTrue(sess['orphan_stopped']['stopped'], sess)
        self.assertTrue(sess['launched_ok'])

    def test_degraded_launcher_is_reported(self):
        ph = FakePhone(self.tmp, [App('RedditApp')], degraded=True)
        self.session(ph, 'reddit')
        rep = self.report(['reddit'])
        flags = ' '.join(rep['launcher_flags'])
        self.assertIn('no root', flags)
        self.assertIn('no GPU candidate selected', flags)
        self.assertIn('only 3 apps staged', flags)
        self.assertIn('LAUNCHER DEGRADED', self.md())

    def test_refused_launch_fails_not_silently(self):
        ph = FakePhone(self.tmp, [App('Aidoku')])
        sess = self.session(ph, 'reddit')
        self.assertIn('launch', sess['error'])
        rep = self.report(['reddit'])
        self.assertEqual(rep['apps']['reddit']['status'], 'FAIL')
        self.assertTrue(all(c['status'] == 'FAIL' for c in rep['apps']['reddit']['checks']))

    def test_killed_session_stops_and_writes_evidence(self):
        ph = FakePhone(self.tmp, [App('RedditApp')])
        orig = ph.rg

        def rg_(c, a):
            if c == 'probe' and ph.alive and ph.now > 8:
                raise rg.SessionKilled('signal 15')
            return orig(c, a)
        ph.rg = rg_
        sess = self.session(ph, 'reddit')
        self.assertTrue(sess['killed'])
        self.assertEqual(ph.stops, 1)
        self.assertTrue(os.path.exists(os.path.join(self.out, 'reddit', 'session.json')))

    def test_ddg_dark_blob_and_menu_fps(self):
        ph = FakePhone(self.tmp, [App('DuckDuckGo', shots={'results': 'feed', 'menu': 'blob', 'menu2': 'blob'})])
        self.session(ph, 'duckduckgo', inject=True)
        c = self.checks(self.report(['duckduckgo']), 'duckduckgo')
        self.assertEqual(c['menu_opened']['status'], 'PASS')
        self.assertEqual(c['menu_no_dark_blob']['status'], 'FAIL', c['menu_no_dark_blob'])
        self.assertEqual(c['menu_fps']['status'], 'PASS', c['menu_fps'])
        ph = FakePhone(self.tmp, [App('DuckDuckGo', shots={'results': 'feed', 'menu': 'menu'})])
        self.session(ph, 'duckduckgo', inject=True)
        c = self.checks(self.report(['duckduckgo']), 'duckduckgo')
        self.assertEqual(c['menu_no_dark_blob']['status'], 'PASS', c['menu_no_dark_blob'])

    def test_dependent_checks_need_their_precondition(self):
        ph = FakePhone(self.tmp, [App('DuckDuckGo', shots={'results': 'feed', 'menu': 'feed'})])
        self.session(ph, 'duckduckgo', inject=True)
        c = self.checks(self.report(['duckduckgo']), 'duckduckgo')
        self.assertEqual(c['menu_opened']['status'], 'FAIL')
        self.assertEqual((c['menu_no_dark_blob']['status'], c['menu_no_dark_blob']['detail']), ('FAIL', 'requires menu_opened'))

    def test_youtube_thumbnails_within_20s_passive(self):
        late = {'t04': 'blank', 't08': 'blank', 't12': 'photo', 't16': 'photo', 't20': 'photo'}
        ph = FakePhone(self.tmp, [App('YouTube', shots=late)])
        self.session(ph, 'youtube')
        rep = self.report(['youtube'])
        c = self.checks(rep, 'youtube')
        self.assertEqual(c['thumbnails_within']['status'], 'PASS', c['thumbnails_within'])
        self.assertTrue(11 <= c['thumbnails_within']['value'] <= 15)
        self.assertEqual(rep['apps']['youtube']['status'], 'PASS')
        ph = FakePhone(self.tmp, [App('YouTube', shots={k: 'blank' for k in late})])
        self.session(ph, 'youtube')
        c = self.checks(self.report(['youtube']), 'youtube')
        self.assertEqual(c['thumbnails_within']['status'], 'FAIL')

    def test_chatgpt_commit_failed_is_passive(self):
        ph = FakePhone(self.tmp, [App('ChatGPT', commit_failed=True)])
        self.session(ph, 'chatgpt')
        c = self.checks(self.report(['chatgpt']), 'chatgpt')
        self.assertEqual(c['no_commit_failed']['status'], 'FAIL')
        self.assertEqual(c['conversation_list_visible']['status'], 'PENDING')

    def test_speedtest_consent_then_numbers_change(self):
        def go(ph):
            ph.shotno['n'] = ph.shotno.get('n', 0) + 1
            return 'num%d' % ph.shotno['n']
        shots = {'start': 'consent', 'pre-go': 'num0'}
        shots.update({'go%02d' % s: go for s in (8, 16, 24, 32, 40, 48)})
        ph = FakePhone(self.tmp, [App('SpeedTest', shots=shots)])
        sess = self.session(ph, 'speedtest', inject=True)
        self.assertIn('reject', [m['label'] for m in sess['marks']])
        c = self.checks(self.report(['speedtest']), 'speedtest')
        self.assertEqual(c['numbers_change']['status'], 'PASS', c['numbers_change'])

    def test_messenger_alive_60s(self):
        ph = FakePhone(self.tmp, [App('Messenger')])
        sess = self.session(ph, 'messenger')
        self.assertLess(sess['duration_s'], rg.SESSION_LIMIT)
        rep = self.report(['messenger'])
        c = self.checks(rep, 'messenger')
        self.assertEqual(c['alive_60s']['status'], 'PASS', c['alive_60s'])
        self.assertEqual(rep['apps']['messenger']['status'], 'PASS')

    def test_rect_from_view_hierarchy(self):
        self.assertEqual(rg.surface_from_top(TOP), ([0, 28, 360, 734], True))
        ph = FakePhone(self.tmp, [App('Aidoku')])
        sess = self.session(ph, 'aidoku')
        self.assertEqual(sess['rect'], [0, 28, 360, 734])

    def test_candidate_selected_and_restored_in_the_same_hold(self):
        calls = []
        ph = FakePhone(self.tmp, [App('Aidoku')])
        self.session(ph, 'aidoku', candidate='c' * 64,
                     select_fn=lambda p, d: (calls.append(('select', d)), (0, 'selected'))[1],
                     restore_fn=lambda: (calls.append(('restore',)), (0, 'restored'))[1])
        self.assertEqual(calls, [('select', 'c' * 64), ('restore',)])
        ph = FakePhone(self.tmp, [App('Aidoku')])
        sui.dev = ph.dev
        rc, out = rg.select_candidate(rg.Phone(sui), 'd' * 64)
        self.assertEqual(rc, 0, out)


class DoomTests(Base):
    def doom(self, app, key='reddit-doom', inject=True):
        ph = FakePhone(self.tmp, [app])
        sess = self.session(ph, key, inject=inject)
        rep = self.report([key])
        return ph, sess, rep, self.checks(rep, key)

    def test_smooth_doomscroll_passes_with_a_high_score(self):
        ph, sess, rep, c = self.doom(App('RedditApp'))
        self.assertGreaterEqual(sess['doom']['scrolled_s'], 120)
        self.assertLess(sess['duration_s'], rg.SESSION_BUDGET)
        self.assertGreater(sess['doom']['done'], 30)
        self.assertAlmostEqual(sess['mono_offset'], MONO_OFF, places=1)
        ops = {op for op, f, ms in ph.injected}
        self.assertEqual(ops, {'swipe', 'scroll'})
        for op, f, ms in ph.injected:  # vertical only, inside the guest, realistic fling durations
            self.assertEqual(f['x'], f['x2'])
            if op == 'swipe':
                self.assertTrue(110 <= ms <= 190, ms)
        st = {k: (v['status'], v['value']) for k, v in c.items()}
        self.assertEqual(rep['apps']['reddit-doom']['status'], 'PASS', st)
        d = rep['apps']['reddit-doom']['doom']
        self.assertEqual(d['source'], 'IWC1 scanout latch')
        self.assertGreaterEqual(d['fps_p50'], 55)
        self.assertLessEqual(d['p95_ms'], 33)
        self.assertGreaterEqual(d['score'], 90)
        self.assertEqual(c['doom_main_pct']['status'], 'INFO')
        md = self.md()
        self.assertIn('## Doomscroll scores', md)
        self.assertIn('| reddit-doom | **%d** |' % d['score'], md)

    def test_janky_doomscroll_fails_fps_and_p95(self):
        _, _, rep, c = self.doom(App('RedditApp', fps=30, hitch_every=5, hitch_ms=60))
        self.assertEqual(c['doom_fps']['status'], 'FAIL', c['doom_fps'])
        self.assertEqual(c['doom_p95']['status'], 'FAIL', c['doom_p95'])
        self.assertLess(rep['apps']['reddit-doom']['doom']['score'], 60)

    def test_ca_prof_fallback_without_iwc1(self):
        _, _, rep, c = self.doom(App('RedditApp', iwc1=False))
        self.assertEqual(rep['apps']['reddit-doom']['doom']['source'], '[ca-prof] out=new')
        self.assertEqual(c['doom_fps']['status'], 'PASS')

    def test_late_image_tiles_fail(self):
        _, _, rep, c = self.doom(App('RedditApp', shots={'doom*': 'tiles'}))
        self.assertEqual(c['doom_images']['status'], 'FAIL', c['doom_images'])
        self.assertTrue(c['doom_images']['shots'])
        _, _, rep, c = self.doom(App('RedditApp', shots={'doom*': 'photo'}))
        self.assertEqual(c['doom_images']['status'], 'PASS', c['doom_images'])

    def test_stuck_spinner_fails(self):
        _, _, rep, c = self.doom(App('RedditApp', shots={'doom*': 'blank'}))
        self.assertEqual(c['doom_no_stuck_spinner']['status'], 'FAIL', c['doom_no_stuck_spinner'])
        self.assertGreater(c['doom_no_stuck_spinner']['value'], 5)

    def test_crash_scores_zero(self):
        _, _, rep, c = self.doom(App('RedditApp', die_after_inputs=10))
        self.assertEqual(c['no_crash']['status'], 'FAIL')
        self.assertEqual(rep['apps']['reddit-doom']['doom']['score'], 0)

    def test_no_input_api_is_pending(self):
        _, _, rep, c = self.doom(App('RedditApp'), inject=False)
        for n in ('doom_duration', 'doom_fps', 'doom_p95', 'doom_images', 'doom_no_stuck_spinner'):
            self.assertEqual(c[n]['status'], 'PENDING', (n, c[n]))
        self.assertIsNone(rep['apps']['reddit-doom']['doom']['score'])
        self.assertIn('PENDING', self.md())

    def test_shorts_pager_and_telegram_history(self):
        ph, sess, rep, c = self.doom(App('YouTube'), key='youtube-shorts-doom')
        self.assertEqual(ph.injected[0][0], 'tap')  # the Shorts tab, then pager flings
        flings = [f for op, f, ms in ph.injected[1:]]
        self.assertTrue(all(f['y'] - f['y2'] >= 0.45 * 942 - 1 for f in flings))
        self.assertEqual(rep['apps']['youtube-shorts-doom']['status'], 'PASS', {k: v['status'] for k, v in c.items()})
        ph, sess, rep, c = self.doom(App('Telegram'), key='telegram-doom')
        gest = [f for op, f, ms in ph.injected[1:]]
        self.assertTrue(all(f['y2'] > f['y'] for f in gest))  # finger moves down: older messages
        self.assertTrue(all(max(f['y'], f['y2']) < 0.94 * 942 for f in gest))  # never near the send bar

    def test_doom_suite_lists_disabled_apps(self):
        class Args:
            label, candidate, set, lock_wait, total_budget = 'doomsuite', None, [], 600, 100000
            apps, suite = None, 'doom'
            lock, config = '/nonexistent', rg.CONFIG
        rg.OUTROOT = self.out
        seen = []

        def spawn(app, args, wait):
            seen.append(app)
            ph = FakePhone(self.tmp, [App(self.cfg['apps'][app]['bundle'])])
            sui.dev, sui.time = ph.dev, FakeTime(ph)
            ph.input_api = True
            rg.run_session(app, 'doomsuite', os.path.join(self.out, 'doomsuite'), self.cfg, rg.Phone(sui, ph.sleep),
                           sleep=ph.sleep, clock=ph.clock)
            return 0
        rep = rg.orchestrate(Args, self.cfg, spawn=spawn, cleanup=lambda a, b: 0)
        self.assertEqual(seen, ['reddit-doom', 'youtube-doom', 'youtube-shorts-doom', 'telegram-doom'])
        self.assertEqual(rep['apps']['instagram-doom']['status'], 'NOT_RUN')
        self.assertIn('not installed', rep['apps']['instagram-doom']['reason'])
        self.assertIn('typing', rep['apps']['duckduckgo-doom']['reason'])
        self.assertEqual(rep['overall'], 'INCOMPLETE')

    def test_placeholder_detector(self):
        for kind, want in (('feed', 0), ('photo', 0), ('tiles', 2), ('blank', 0)):
            p = os.path.join(self.tmp, kind + '.png')
            write_png(p, screen(kind))
            frac, n = rg.placeholder_tiles(rg.guest_view(p, list(SURF)))
            self.assertEqual(n, want, (kind, frac, n))


class LogicTests(Base):
    def test_window_stats(self):
        frames = [{'t': 10 + i / 60.0, 'out': 'new', 'declined': '-'} for i in range(60)]
        frames += [{'t': 12.5, 'out': 'declined', 'declined': 'x'}]
        sums = [{'t0': 10, 't': 11, 'fps': 60, 'frames': 60, 'declines': 0, 'line': 'a'},
                {'t0': 11, 't': 12.5, 'fps': 0, 'frames': 0, 'declines': 1, 'line': 'b'}]
        st = rg.window_stats(frames, sums, [(10, 11)])
        self.assertEqual(st['frame_fps_p50'], 60.0)
        self.assertLess(st['longest_no_frame_s'], 0.1)
        st = rg.window_stats(frames, sums, [(10, 12.6)])
        self.assertGreaterEqual(st['longest_no_frame_s'], 1.5)
        self.assertEqual(st['zero_sum_windows'], 1)

    def test_steps_are_passive_or_injected_and_read_only(self):
        with self.assertRaises(ValueError):
            rg.validate_steps([['tap', 0.5, 0.5, 'x']], False)  # screen input: rule 00
        with self.assertRaises(ValueError):
            rg.validate_steps([['inject', 'text', 'hello', 'x']], True)
        with self.assertRaises(ValueError):
            rg.validate_steps([['inject', 'tap', 0.5, 0.97, 'send']], True)
        with self.assertRaises(ValueError):
            rg.validate_steps([['inject', 'swipe', 0.9, 0.5, 0.1, 0.5, 300, 'x']], True)
        rg.validate_steps([['inject', 'text', 'hello', 'x']], False)
        for app in self.cfg['order']:
            rg.validate_steps(rg.expand(self.cfg['apps'][app]['steps']), self.cfg['apps'][app].get('account'))

    def test_metal_client_device_is_not_a_reinit(self):
        dev = 'IWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4'
        dyld = '[dyld] image base=0x1 end=0x2 slide=0x1 path=/System/Library/Extensions/IOSwineMetal.bundle/IOSwineMetal'
        sess = {'launched_ok': True}
        ok = rg._check('h', 'helpers_ok', {}, sess, [dev, dyld, dev], [], [], None, {}, True)
        self.assertEqual(ok['status'], 'PASS', ok)
        bad = rg._check('h', 'helpers_ok', {}, sess, [dev, dyld, dev, dev], [], [], None, {}, True)
        self.assertEqual((bad['status'], bad['value']), ('FAIL', 1))
        self.assertEqual(rg.status_flags({'renderer': 'gpu', 'backend': 'Idle', 'root': '1', 'apps': '19'}), [])

    def test_guest_picture_keeps_its_aspect(self):
        r = rg.fit_rect([0, 108, 1440, 2934], [393, 852])
        self.assertEqual(r, [68, 108, 1372, 2934])  # measured on zeus 092.4a screenshots
        self.assertEqual(rg.fit_rect(r, [393, 852]), r)

    def test_crash_patterns(self):
        for ln in ('[lsk CRASH] sig=11 pc=0x1', "*** Terminating app due to uncaught exception 'NSInvalidArgumentException'",
                   'Swift/Array.swift:418: Fatal error: Index out of range'):
            self.assertTrue(rg.RE_CRASH.search(ln), ln)
        self.assertFalse(rg.RE_CRASH.search('[Crashlytics] The signal SIGABRT has a non-Crashlytics handler ((null)).'))

    def test_threshold_overrides(self):
        th = rg.thresholds_for(self.cfg, 'reddit', ['reddit.scroll_fps_p50=20', '*.zero_fps_s=2'])
        self.assertEqual(th['scroll_fps_p50'], 20)
        self.assertEqual(th['zero_fps_s'], 2)
        self.assertEqual(rg.thresholds_for(self.cfg, 'duckduckgo')['anim_fps_p50'], 30)

    def test_keyguard_parsing(self):
        self.assertTrue(rg.keyguard_state('focus: mCurrentFocus=Window{x NotificationShade}\n')['locked'])
        self.assertFalse(rg.keyguard_state('focus: mCurrentFocus=Window{x org.ioswine.surface/A}\nisKeyguardShowing=false\n')['locked'])
        self.assertTrue(rg.keyguard_state('mKeyguardShowing=true')['locked'])
        self.assertTrue(rg.keyguard_state('mWakefulness=Asleep')['asleep'])
        self.assertEqual(rg.status_flags(None), ['automation API missing (STATUS unanswered)'])

    def test_orphan_names(self):
        self.assertTrue(rg.orphan_names('pid=1 etime=1-02:03:04 cmd=/x/.iwg.q/ro/ioswine-loader T Telegram.app/Telegram'))
        self.assertFalse(rg.orphan_names('pid=1 etime=00:30 cmd=/x/.iwg.q/ro/ioswine-loader'))
        self.assertFalse(rg.orphan_names('pid=1 etime=10:30 cmd=/data/local/tmp/ioswine/.zr/ioswine-loader'))

    def test_compare_flags_regressions(self):
        ph = FakePhone(self.tmp, [App('RedditApp')])
        self.session(ph, 'reddit', inject=True)
        a = self.report(['reddit'])
        b = json.loads(json.dumps(a))
        b['label'] = 'u'
        for c in b['apps']['reddit']['checks']:
            if c['name'] == 'scroll_fps':
                c['status'], c['value'] = 'FAIL', 12.0
        pa, pb = os.path.join(self.tmp, 'a.json'), os.path.join(self.tmp, 'b.json')
        with open(pa, 'w') as f:
            json.dump(a, f)
        with open(pb, 'w') as f:
            json.dump(b, f)
        text, regress = rg.compare(pa, pb)
        self.assertEqual(regress, 1)
        self.assertIn('REGRESSION', text)
        text, regress = rg.compare(pb, pa)
        self.assertEqual(regress, 0)
        self.assertIn('FIXED', text)

    def test_orchestrator_stops_after_lock_and_counts_lock_timeouts(self):
        class Args:
            label, candidate, set, lock_wait, total_budget = 'orch', None, [], 600, 100000
            apps = 'aidoku,reddit,youtube'
            lock, config = '/nonexistent', rg.CONFIG
        rg.OUTROOT = self.out
        seen = []

        def spawn(app, args, wait):
            seen.append(app)
            self.assertLessEqual(wait, 1800)
            if app == 'aidoku':
                return rg.FLOCK_CONFLICT
            ph = FakePhone(self.tmp, [App('RedditApp')], locked=True)
            sui.dev, sui.time = ph.dev, FakeTime(ph)
            rg.run_session(app, 'orch', os.path.join(self.out, 'orch'), self.cfg, rg.Phone(sui, ph.sleep),
                           sleep=ph.sleep, clock=ph.clock)
            return 0
        rep = rg.orchestrate(Args, self.cfg, spawn=spawn, cleanup=lambda a, b: 0)
        self.assertEqual(seen, ['aidoku', 'reddit'])
        self.assertEqual(rep['apps']['aidoku']['status'], 'NOT_RUN')
        self.assertIn('lock', rep['apps']['aidoku']['reason'])
        self.assertEqual(rep['apps']['reddit']['status'], 'BLOCKED')
        self.assertEqual(rep['apps']['youtube']['reason'], rg.LOCKED_MSG)
        self.assertTrue(rep['overall'].startswith('BLOCKED'))

    def test_png_fallback_decoder(self):
        img = screen('photo')
        p = os.path.join(self.tmp, 'x.png')
        write_png(p, img)
        with open(p, 'rb') as f:
            self.assertTrue(np.array_equal(rg._png_decode(f.read()), img))


if __name__ == '__main__':
    unittest.main(verbosity=1)
