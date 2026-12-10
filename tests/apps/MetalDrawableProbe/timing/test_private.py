"""Binding checks, including identities from the accepted @3 classic visual run."""
from importlib.util import module_from_spec, spec_from_file_location
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from analyze import receipt_evidence, scanout_samples

SPEC = spec_from_file_location('private_zeus', Path(__file__).with_name('private-zeus.py'))
runner = module_from_spec(SPEC)
SPEC.loader.exec_module(runner)

RUN, GEN, SIZE = 'HUog7QVq', '7ed2d632ef64a65f', '1080x2400'
DISPLAY = ('private timing ready run=HUog7QVq display=45 stack=45 owner=2712 guest=16403 mode=50 '
           'size=1080x2400 requested_hz=60.000 mode_hz=60.000 boot_ns=1234567890\n'
           f'private timing bound generation={GEN} boot_ns=1250000000\n')
DEVICE = 'direct Android Vulkan HAL vk0: /test/turnip.so\nIWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.4.363\n'
HELPER = (DEVICE + f'IWM2 AHB negotiated: guest=16403 RGBA8 {SIZE} stride=1088 buffers=2\n'
          f'IWC1 complete generation={int(GEN,16)} frame=1 released=0 latch_ns=108652517197040 present_fence=true\n'
          f'IWGPU/{RUN}/{GEN}/2/1/1\nIWGPU/{RUN}/{GEN}/3/2/2\n')
HELPER_TWO = HELPER.replace('buffers=2', 'buffers=3 credits=2')


class PrivateRunTest(unittest.TestCase):
    def test_resolve_credits(self):
        self.assertEqual(runner.resolve_credits(None, {}), 1)
        self.assertEqual(runner.resolve_credits(1, {}), 1)
        self.assertEqual(runner.resolve_credits(2, {}), 2)
        self.assertEqual(runner.resolve_credits(None, {'IOSWINE_SCANOUT_CREDITS': '1'}), 1)
        self.assertEqual(runner.resolve_credits(None, {'SURFACE_SCANOUT_TWO_CREDITS': '0'}), 1)
        self.assertEqual(runner.resolve_credits(None, {'IOSWINE_SCANOUT_CREDITS': '2', 'SURFACE_SCANOUT_TWO_CREDITS': '1'}), 2)
        self.assertEqual(runner.resolve_credits(2, {'IOSWINE_SCANOUT_CREDITS': '2', 'SURFACE_SCANOUT_TWO_CREDITS': '1'}), 2)
        for cli, env in (
            (None, {'IOSWINE_SCANOUT_CREDITS': '2'}),
            (None, {'SURFACE_SCANOUT_TWO_CREDITS': '1'}),
            (None, {'IOSWINE_SCANOUT_CREDITS': '2', 'SURFACE_SCANOUT_TWO_CREDITS': '0'}),
            (None, {'IOSWINE_SCANOUT_CREDITS': '1', 'SURFACE_SCANOUT_TWO_CREDITS': '1'}),
            (2, {'IOSWINE_SCANOUT_CREDITS': '1'}),
            (2, {'SURFACE_SCANOUT_TWO_CREDITS': '0'}),
            (1, {'IOSWINE_SCANOUT_CREDITS': '2'}),
            (1, {'SURFACE_SCANOUT_TWO_CREDITS': '1'}),
            (None, {'IOSWINE_SCANOUT_CREDITS': '3'}),
            (None, {'SURFACE_SCANOUT_TWO_CREDITS': 'yes'}),
        ):
            with self.subTest(cli=cli, env=env), self.assertRaises(ValueError):
                runner.resolve_credits(cli, env)

    def test_stable_after_warmup(self):
        m = runner.warmup(DISPLAY, HELPER, RUN, SIZE)
        self.assertEqual((m['generation'],m['display_id'],m['pid'],m['guest_pid'],m['stride_px'],m['credits'],m['buffers']),
                         (GEN,45,2712,16403,1088,1,2))
        self.assertIsNone(runner.warmup(DISPLAY, HELPER[:HELPER.rindex('IWGPU')], RUN, SIZE))
        self.assertIsNone(runner.warmup('', HELPER, RUN, SIZE))
        self.assertIsNone(runner.warmup(DISPLAY.split('private timing bound')[0], HELPER, RUN, SIZE))
        # Before first IWC1 completion is logged (possible during 2-credit startup), keep waiting.
        no_complete = '\n'.join(l for l in HELPER_TWO.splitlines() if not l.startswith('IWC1 complete')) + '\n'
        self.assertIsNone(runner.warmup(DISPLAY, no_complete, RUN, SIZE, credits=2))
        m2 = runner.warmup(DISPLAY, HELPER_TWO, RUN, SIZE, credits=2)
        self.assertEqual((m2['credits'], m2['buffers']), (2, 3))
        self.assertEqual(runner.warmup(DISPLAY, HELPER.replace('buffers=2', 'buffers=3'), RUN, SIZE, credits=2), m2)

    def test_no_wrong_or_ambiguous_owner(self):
        for change in ('run=other','display=0','stack=0','owner=16403','mode=0','mode_hz=120.000','size=1440x3200'):
            field = change.split('=')[0]+'='
            line = '\n'.join(' '.join(change if s.startswith(field) else s for s in row.split()) for row in DISPLAY.splitlines())
            with self.subTest(change=change), self.assertRaises(ValueError):
                runner.warmup(line, HELPER, RUN, SIZE)
        for log in (HELPER.replace('guest=16403','guest=2712'), HELPER.replace('stride=1088','stride=1'),
                    HELPER.replace(RUN,'other'), HELPER.replace('/3/2/2','/2/1/1'),
                    HELPER.replace(GEN, '1234567890abcdef',1), HELPER.replace(str(int(GEN,16)),'2'), HELPER*2,
                    HELPER+'IWC1 complete generation=1 frame=2 released=1 latch_ns=3 present_fence=true\n',
                    HELPER.replace('Turnip Adreno (TM) 730', 'llvmpipe CPU'),
                    HELPER.replace('buffers=2','buffers=3 credits=1'),
                    HELPER_TWO):
            with self.assertRaises(ValueError):
                runner.warmup(DISPLAY, log, RUN, SIZE, credits=1)
        for log in (HELPER, 'IWC1 two credits declined, reconnecting for one credit\n' + HELPER_TWO):
            with self.assertRaises(ValueError):
                runner.warmup(DISPLAY, log, RUN, SIZE, credits=2)

    def test_1440_drained_startup_and_revoke(self):
        # Ordering and identities from iwct-08e76750edc9. The original guest
        # had no content witness at all until IWC1 frame 2 of its second session.
        run, size, gen = '08e76750edc9', '1440x3200', '917c383322aec163'
        display = DISPLAY.replace(SIZE, size).replace(RUN, run).replace(GEN, gen).replace('16403', '28576')
        previous = '10061709876357181165'
        offer = DEVICE + 'IWM2 AHB negotiated: guest=28576 RGBA8 1440x3200 stride=1472 buffers=3\n'
        submitted = 'AHB submitted frame=1 draws=0 cpu_readback=false acquire_fd=true\n'
        layer = 'IWM2 layer frame=1 draws=0 output=1 pixel_readback=false vibrant=0 scene_commands=ee6c1c16400c35ca\n'
        first = f'IWC1 complete generation={previous} frame=1 released=0 latch_ns=164788020316824 present_fence=true\n'
        drain = f'IWC1 complete generation={previous} frame=0 released=1 latch_ns=164788028617918 present_fence=true\n'
        blank = 'IWM1 listening: /test/iwm.sock\n' + offer + submitted + layer + first + drain
        live = (offer + submitted + layer.replace('frame=1', 'frame=2') + f'IWGPU/{run}/{gen}/2/1/1\n' +
                first.replace(previous, str(int(gen, 16))) + f'IWGPU/{run}/{gen}/3/2/2\n')
        raw = blank + live
        def bind(text): return runner.warmup(display, text, run, size, credits=2)
        self.assertIsNone(bind(blank))
        self.assertIsNone(bind(raw[:raw.rindex('IWGPU')]))
        meta = bind(raw)
        self.assertEqual((meta['generation'], meta['first_content'], meta['stride_px'], meta['credits']), (gen, 1, 1472, 2))
        self.assertEqual(runner.private_helper_session(raw, gen), live)
        for data in (raw.replace(drain, ''), raw.replace(drain, drain.replace('released=1', 'released=7')),
                     raw.replace(first+drain, drain+first), raw.replace(layer, layer.replace('draws=0','draws=1'), 1),
                     raw.replace(previous, str(int(gen, 16))), raw.replace(drain, drain.replace(previous, '19')),
                     raw.replace(drain, f'IWGPU/{run}/{gen}/2/1/1\n'+drain), raw.replace('28576', '28575', 1),
                     raw + offer, raw + drain.replace(previous, str(int(gen, 16)))):
            with self.subTest(data=data), self.assertRaises(ValueError):
                bind(data)
        # The physical/ordinary analyzer still sees *all* hardware sessions and offers.
        with self.assertRaises(ValueError): receipt_evidence(raw, run, 'IWGPU')
        with self.assertRaises(ValueError): scanout_samples(raw, {'layer': 'ioswine-metal-'+gen, 'size': size})

    def test_log_prefix_keeps_only_complete_original_lines(self):
        with patch.object(runner, 'root_script', return_value=HELPER+'IWGPU/partial\n[exit 0]\n'):
            self.assertEqual(runner.log_prefix('/run/helper.log', 16384), HELPER)

    def test_receiver_must_cover_the_whole_fixed_window(self):
        meta = dict(run=RUN, scope='private-virtual', size=SIZE, display_id=45, pid=2712, layer='ioswine-metal-'+GEN,
                    start_boot_ns=2_000_000_000, seconds=60)
        stop = f'private timing stopped display=45 owner=2712 acquisitions=234 generation={GEN} boot_ns=62000000001\n'
        log = DISPLAY + stop
        self.assertEqual(runner.private_window(log, meta)['generation'], GEN)
        for invalid in (DISPLAY, log.replace('1250000000', '2000000001'), log.replace('62000000001', '61999999999'),
                        DISPLAY+stop.replace(GEN, '1234567890abcdef'), log.replace('run='+RUN, 'run=another')):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                runner.private_window(invalid, meta)

    def test_stage_propagates_two_credits_env(self):
        calls = []
        def fake_run(cmd, **kwargs):
            calls.append((cmd, kwargs.get('env')))
        with tempfile.TemporaryDirectory() as tmp, \
                patch.object(runner.subprocess, 'run', fake_run), \
                patch.object(Path, 'is_file', return_value=True):
            runner.stage(Path(tmp), 'iwct-' + RUN, credits=1)
            runner.stage(Path(tmp), 'iwct-' + RUN, credits=2)
        build_calls = [env for cmd, env in calls if any('build-private.sh' in str(c) for c in cmd)]
        self.assertEqual([env['SURFACE_SCANOUT_TWO_CREDITS'] for env in build_calls], ['0', '1'])

    def test_cpu_only_partial_wakelock_in_classic_display(self):
        src = Path(__file__).with_name('ClassicTimingDisplay.java').read_text()
        self.assertIn('PowerManager.PARTIAL_WAKE_LOCK', src)
        self.assertIn('wakeLock.acquire(', src)
        self.assertIn('wakeLock.release()', src)
        self.assertIn('finally', src)
        for forbidden in ('ACQUIRE_CAUSES_WAKEUP', 'SCREEN_DIM_WAKE_LOCK',
                          'SCREEN_BRIGHT_WAKE_LOCK', 'FULL_WAKE_LOCK', 'ON_AFTER_RELEASE'):
            self.assertNotIn(forbidden, src)

    def test_host_recording_handoff(self):
        # Exercise the real orchestration around a short device/run stand-in.
        # No root, adb, Android screen, tracing or wall-clock wait.
        for credits, helper_log, revoked in ((1, HELPER, False), (2, HELPER_TWO, False), (2, HELPER_TWO, True)):
            with self.subTest(credits=credits, revoked=revoked):
                stopped = False
                commands = []
                class Child:
                    def __init__(self, recorder): self.recorder = recorder
                    def poll(self): return 0 if self.recorder or stopped else None
                    @property
                    def returncode(self): return self.poll()
                def launch(cmd, stdout, **kwargs):
                    commands.append(cmd)
                    if cmd[0] == runner.DEV:
                        stdout.write('[exit 0]\n')
                        return Child(False)
                    cmd[2].mkdir()
                    (cmd[2]/'record.json').write_text(json.dumps(dict(run=RUN, size=SIZE, start_boot_ns=2_000_000_000, seconds=600,
                        layer='ioswine-metal-'+GEN, pid=2712, display_id=45, scope='private-virtual')))
                    return Child(True)
                def read(script, **kwargs):
                    if 'helper.log' in script: return helper_log+'\n[exit 0]\n'
                    if 'display.log' in script: return DISPLAY+'\n[exit 0]\n'
                    self.assertIn('/proc/2712/cmdline', script)
                    self.assertIn('iwclassic.'+RUN, script)
                    self.assertNotIn('--list', script)
                    return '[exit 0]\n'
                def device(op, remote, local=None, **kwargs):
                    nonlocal stopped
                    if op == 'root':
                        self.assertIn('timing.stop', remote)
                        stopped = True
                    else:
                        self.assertEqual(op, 'pull')
                        stop_gen = '0000000000000009' if revoked else GEN
                        Path(local).write_text(DISPLAY + 'private timing stopped display=45 owner=2712 acquisitions=3 '
                                               f'generation={stop_gen} boot_ns=603000000000\n')
                with tempfile.TemporaryDirectory() as tmp, patch.object(runner.subprocess,'Popen',launch), \
                        patch.object(runner,'root_script',read), patch.object(runner,'dev',device):
                    if revoked:
                        with self.assertRaisesRegex(ValueError, 'bound generation'):
                            runner.collect(Path(tmp),'iwct-'+RUN,RUN,SIZE,600,credits=credits)
                        continue
                    runner.collect(Path(tmp),'iwct-'+RUN,RUN,SIZE,600,credits=credits)
                    binding = json.loads((Path(tmp)/'binding.json').read_text())
                self.assertEqual((binding['credits'], binding['buffers']), (credits, credits + 1))
                self.assertEqual(len(commands),2)
                self.assertIn(f'env IOSWINE_SCANOUT_CREDITS={credits} sh ./probe-device.sh classic-timing', commands[0][2])
                cli = commands[1]
                for option, value in [('--scope','private-virtual'),('--seconds','600'),('--pid','2712'),('--display-id','45'),
                                      ('--package','iwclassic.'+RUN),('--layer','ioswine-metal-'+GEN),('--run',RUN),('--size',SIZE)]:
                    self.assertEqual(cli[cli.index(option)+1],value)


if __name__ == '__main__':
    unittest.main()
