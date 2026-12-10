"""Offline controls for the four zeus acceptance gates (no device access)."""
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

probe = runpy.run_path(str(Path(__file__).with_name('run-zeus.py')))
LOG = '''[webkit] spawned WebContent pid=101
[webkit] relay rx bootstrap from pid=100 to pid=101
[webkit] relay rx process-finished-launching from pid=101 to pid=100
[webkit] spawned Networking pid=102
[webkit] relay rx bootstrap from pid=100 to pid=102
[webkit] relay rx process-finished-launching from pid=102 to pid=100
WebViewProbe: didFinish
WebViewProbe: eval result=WK_READY_42:rgb(245, 158, 11) err=(null)
WebViewProbe: rules compile=ok err=(null)
WebViewProbe: rules lookup=ok err=(null)
WebViewProbe: extras result=Fill out this field|none err=(null)
WebViewProbe: ui-localized result=Cancel
WebViewProbe: webextension loaded=0 err=Missing manifest.
'''


class Gates(unittest.TestCase):
    def test_return_identity(self):
        for log in (LOG.replace('spawned Networking', 'spawned WebContent'),
                    LOG.replace('from pid=102 to pid=100', 'from pid=102 to pid=999'),
                    LOG.replace('bootstrap from', 'unrelated message from')):
            self.assertFalse(probe['bootstrap'](log.splitlines())[0])

    def test_independent_results(self):
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            log = out/'guest.log'
            log.write_text(LOG)
            verify = probe['verify']
            self.assertFalse(verify(out)['gates']['paint'])
            frame = out/'host-frame.png'
            draw = ['magick', '-size', '200x400', 'xc:#16a34a', '-fill', '#f59e0b',
                    '-draw', 'rectangle 20,60 180,180', '-fill', '#2563eb']
            subprocess.run(draw + ['-draw', 'rectangle 50,240 150,320', frame], check=True)
            self.assertTrue(verify(out)['passed'])
            subprocess.run(['magick', frame, '-alpha', 'set', '-channel', 'A', '-evaluate',
                            'set', '0', '+channel', 'PNG32:' + str(out/'transparent.png')], check=True)
            self.assertFalse(probe['paint'](out/'transparent.png')[0])
            log.write_text(LOG.replace('err=(null)', 'err=failed').replace('didFinish\n', 'didFinish?\n'))
            self.assertEqual(verify(out)['gates'], dict(bootstrap_returns=True, didFinish=False,
                                                        javascript=False, paint=True, content_rules=False,
                                                        localized_strings=False, no_crash=True))
            # Same palette and pixel counts; blue tile is in the wrong place.
            subprocess.run(draw + ['-draw', 'rectangle 50,320 150,399', frame], check=True)
            self.assertFalse(verify(out)['gates']['paint'])

    def test_interleaved_trace(self):
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            (out/'guest.log').write_text(LOG.replace('WebViewProbe: didFinish\n',
                                                     '[webkit] relay rx CoreIPC#3643 from pid=WebViewProbe: didFinish\n'))
            self.assertTrue(probe['verify'](out)['gates']['didFinish'])

    def test_extras(self):
        gates = probe['extra_gates']
        self.assertTrue(all(gates(LOG.splitlines()).values()))
        for broken in (LOG.replace('lookup=ok', 'lookup=fail'),
                       LOG.replace('field|none', 'field|block'),
                       LOG.replace('result=Cancel', 'result=(null)'),
                       LOG.replace('WebViewProbe: webextension', 'gone'),
                       LOG + '[lsk CRASH] sig=0x000000000000000b pc=0x00000001834f68cc\n'):
            self.assertFalse(all(gates(broken.splitlines()).values()), broken[-120:])
        missing = LOG.replace('Fill out this field', 'localized string not found').splitlines()
        self.assertTrue(gates(missing)['localized_strings'])
        self.assertFalse(gates(missing, real_text=True)['localized_strings'])
        self.assertTrue(gates(LOG.splitlines(), real_text=True)['localized_strings'])

    def test_live_internet(self):
        live = LOG.split('WebViewProbe: didFinish')[0] + (
            'WebViewProbe: response status=200\nWebViewProbe: didFinish\n'
            'WebViewProbe: live result=Example Domain|https://example.com|complete err=(null)\n')
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            (out/'guest.log').write_text(live)
            verify = probe['verify']
            frame = out/'host-frame.png'
            subprocess.run(['magick', '-size', '200x400', 'xc:#eeeeee', '-fill', '#000000',
                            '-draw', 'rectangle 20,60 180,72', '-draw', 'rectangle 20,90 160,96', frame], check=True)
            self.assertTrue(verify(out, 'https://example.com')['passed'])
            self.assertFalse(verify(out)['passed'])  # offline gate stays strict
            subprocess.run(['magick', '-size', '200x400', 'xc:#ffffff', frame], check=True)
            self.assertFalse(verify(out, 'https://example.com')['gates']['paint'])
            (out/'guest.log').write_text(live.replace('status=200', 'status=404').replace('Example', 'Other'))
            gates = verify(out, 'https://example.com')['gates']
            self.assertFalse(gates['http_ok'] or gates['document'])

    def test_captcha_pages(self):
        captcha = LOG.split('WebViewProbe: didFinish')[0] + (
            'WebViewProbe: didFinish\n'
            'WebViewProbe: captcha result=WK_CAPTCHA|frame=ok|px=245,158,11 err=(null)\n')
        served = ('WebViewProbe: served site=0 /\nWebViewProbe: served site=1 /api.js\n'
                  'WebViewProbe: served site=1 /frame\nWebViewProbe: response status=200\n')
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            verify = probe['verify']
            subprocess.run(['magick', '-size', '200x400', 'xc:#16a34a', '-fill', '#f59e0b',
                            '-draw', 'rectangle 20,60 180,180', '-fill', '#2563eb',
                            '-draw', 'rectangle 50,240 150,320', out/'host-frame.png'], check=True)
            (out/'guest.log').write_text(captcha)
            self.assertTrue(verify(out, page='captcha')['passed'])
            self.assertFalse(verify(out, page='local')['passed'])  # nothing crossed the Networking helper
            (out/'guest.log').write_text(served + captcha)
            self.assertTrue(verify(out, page='local')['passed'])
            for broken in ('frame=ok', 'frame=wait'), ('px=245,158,11', 'px=0,0,0'), ('site=1 /frame', 'site=0 /frame'):
                (out/'guest.log').write_text((served + captcha).replace(*broken))
                self.assertFalse(verify(out, page='local')['passed'], broken)
            (out/'guest.log').write_text(captcha + '[webkit] GPU process requested (never spawned)\n')
            self.assertEqual(verify(out, page='captcha')['gpu_requests'], 1)
        stage = Path(__file__).with_name('stage-zeus.sh').read_text()
        self.assertIn('captcha) test "$(readlink /proc/self/ns/net)" != "$2"', stage)

    def test_webcore_bundle_staged(self):
        # WebCore::copyLocalizedString dereferences CFBundleGetBundleWithIdentifier("com.apple.WebCore").
        plist = probe['WEBCORE_PLIST']
        self.assertEqual(plist['CFBundleIdentifier'], 'com.apple.WebCore')
        self.assertEqual(plist['CFBundleExecutable'], 'WebCore')
        source = Path(__file__).with_name('run-zeus.py').read_text()
        self.assertIn("'root/System/Library/PrivateFrameworks/WebCore.framework/Info.plist'", source)
        stage = Path(__file__).with_name('stage-zeus.sh').read_text()
        self.assertIn('/System/Library/PrivateFrameworks /usr', stage)

    def test_cleanup(self):
        # Helpers ignore SIGTERM (xpc_main) and may still be writing under HOME.
        stage = Path(__file__).with_name('stage-zeus.sh').read_text()
        self.assertIn('setsid ./loader', stage)
        self.assertIn('kill -KILL -- "-$gp"', stage)
        self.assertIn('IOSWINE_DNSSD_UDS=1', stage)
        self.assertIn('IOSWINE_NO_DNSSD=1', stage)
        source = Path(__file__).with_name('run-zeus.py').read_text()
        self.assertIn('su 2000 rm -rf -- {name}', source)


if __name__ == '__main__':
    unittest.main()
