"""Host-only checks for tests/apps/SpeedTest/replay.py (no device access)."""
import importlib.util, subprocess, unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location('replay', Path(__file__).with_name('replay.py'))
replay = importlib.util.module_from_spec(spec)
spec.loader.exec_module(replay)
SHA = 'a' * 64


def sh_n(script, *args):
    return subprocess.run(['sh', '-n', '-s', '--', *args], input=script, text=True, capture_output=True)


class Replay(unittest.TestCase):
    def test_scripts_parse(self):
        for mode in ('offline', 'live'):
            for render in replay.RENDERS:
                prep, run = replay.scripts(mode, render, 'denied', SHA)
                for s in (prep, run):
                    r = sh_n(s)
                    self.assertEqual(r.returncode, 0, f'{mode}/{render}: {r.stderr}')
                    self.assertNotIn('@', s.replace('@3', '').replace('$@', ''), f'{mode}/{render} placeholder')
                self.assertIn(f'render={render}', run)

    def test_env_blocks(self):
        gpu = dict(l.split('=', 1) for l in replay.render_env('gpu', 'denied'))
        cpu = dict(l.split('=', 1) for l in replay.render_env('cpu', 'prompt'))
        self.assertEqual(gpu['IOSWINE_CA_LAYERS'], '1'); self.assertEqual(gpu['IOSWINE_CA_LAYER_OUTPUT'], 'readback')
        self.assertEqual(gpu['IOSWINE_SNAPSHOT'], '0')
        for k, v in dict(IOSWINE_SNAPSHOT='1', IOSWINE_SNAPSHOT_MS='100', IOSWINE_SNAPSHOT_SCALE='2',
                         IOSWINE_CA_LAYERS='0', IOSWINE_CARENDER='0').items():
            self.assertEqual(cpu[k], v)
        self.assertNotIn('IOSWINE_METAL_PLUGIN', cpu)
        for env in (gpu, cpu):
            for k in ('JavaScriptCoreUseJIT', 'JSC_useJIT', 'GIGACAGE_ENABLED'):
                self.assertEqual(env[k], '0')
        self.assertEqual(gpu['IOSWINE_ATT_DEFAULT'], 'denied'); self.assertEqual(cpu['IOSWINE_ATT_DEFAULT'], 'prompt')
        for render in replay.RENDERS:
            lines = replay.render_env(render, 'denied')
            self.assertEqual(len(lines), len({l.split('=')[0] for l in lines}), 'duplicate keys')

    def test_live_broker(self):
        prep, run = replay.scripts('live', 'gpu', 'denied', SHA)
        self.assertIn(SHA, run); self.assertIn('"$stage/broker"', run); self.assertIn('rm -f "$bin"', run)
        live, offline = prep.split('if [ -n "$g" ]; then echo IOSWINE_DSC=', 1)[1].split('else', 1)
        self.assertIn('IOSWINE_DNSSD_UDS=1', live)
        self.assertNotIn('IOSWINE_DNSSD_UDS=1', offline)
        self.assertIn('IOSWINE_NO_DNSSD=1', offline)
        self.assertIn('chown 2000:2000 var/run', run)
        self.assertIn('IOSWINE_VULKAN_HAL="$base/turnip-ad07xx-080.so" $as2000 ./helper', run)
        self.assertIn('fbind /dev/socket/dnsproxyd dev/socket/dnsproxyd', run)
        self.assertNotIn('--rbind /dev dev', run)
        _, offline_gpu = replay.scripts('offline', 'gpu', 'denied', '')
        self.assertIn('IOSWINE_VULKAN_HAL="$base/turnip-ad07xx-080.so" $as2000 ./helper', offline_gpu)
        self.assertIn(': "${base:=/data/local/tmp/ioswine}"', offline_gpu)
        with self.assertRaises(ValueError): replay.scripts('live', 'gpu', 'denied', 'x')

    def test_shot_paths(self):
        _, cpu = replay.scripts('live', 'cpu', 'denied', SHA)
        self.assertIn('shot $1', cpu); self.assertIn('step-$n.png', cpu)
        for ok in ('step-01.png', 'step-12.ppm'): self.assertTrue(replay.SHOT.fullmatch(ok))
        for bad in ('step-1.png', 'step-01.jpg', '../step-01.png', 'frame-1.ppm'): self.assertFalse(replay.SHOT.fullmatch(bad))

    def test_actions(self):
        self.assertEqual(replay.parse(['tap:720,2900', 'wait:4', 'shot']), ['tap 720 2900', 'wait 4', 'shot'])
        for bad in ('tap:1,2;rm', 'tap:-1,2', 'wait:x', 'shot ', 'wait:1000', "tap:1,2'", ''):
            with self.assertRaises(SystemExit, msg=bad): replay.parse([bad])
        for d in (replay.DEFAULT_LIVE, replay.DEFAULT_OFFLINE): replay.parse(d)

    def test_config_fail_closed(self):
        self.assertEqual(replay.config(['live'], {})[:4], ('live', 'gpu', 'denied', '1'))
        self.assertEqual(replay.config(['offline'], {'RENDER': 'cpu', 'ATT': 'prompt'})[:4],
                         ('offline', 'cpu', 'prompt', '0'))
        for argv, env in ((['bogus'], {}), (['live'], {'RENDER': 'vulkan'}), (['live'], {'RENDER': ''}),
                          (['live'], {'ATT': 'yes'}), (['live'], {'TRUST': '2'}), (['live', 'tap:x'], {})):
            with self.assertRaises(SystemExit, msg=(argv, env)): replay.config(argv, env)
        with self.assertRaises(ValueError): replay.render_env('cpu', 'denied; rm')

    def test_parse_guest_log(self):
        sample = (
            '[snapshot] nav top=SpeedTest.IntroViewController prev=(none)\n'
            '[snapshot] nav top=SpeedTest.OnboardingViewController prev=SpeedTest.IntroViewController\n'
            '[ca-layers] declined reason=presentation-animation layer=Lottie.CoreAnimationLayer\n'
            '[ca-layers] declined reason=presentation-animation layer=Lottie.CoreAnimationLayer\n'
            '[lsk] unimplemented: _getrusage (caller: 0x18f0ac15c)\n'
            'Failed to resolve host www.speedtest.net: [8]\n'
            'SpeedTest: Ping 12.4 ms Download 245.6 Mbps Upload 88.1 Mbps\n'
        )
        s = replay.parse_guest_log(sample)
        self.assertEqual(len(s['crashes']), 0)
        self.assertEqual(s['ca_declines'], {'presentation-animation:Lottie.CoreAnimationLayer': 2})
        self.assertEqual(s['unimpl'], ['_getrusage'])
        self.assertEqual(s['dns_failures'], 1)
        self.assertEqual(s['nav_screens'], ['SpeedTest.IntroViewController', 'SpeedTest.OnboardingViewController'])
        self.assertEqual(len(s['speedtest_metrics']), 1)
        report = replay.format_oracle_summary(s)
        self.assertIn('crashes=0', report)
        self.assertIn('ca_declines=2', report)
        self.assertIn('metric: SpeedTest: Ping 12.4 ms', report)


if __name__ == '__main__':
    unittest.main()
