"""Synthetic Yattee receipts joined through the real Perfetto wire/SQL parser; no device."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from private_timing import analyze
from analyze import evaluate, trace_rows
from test_scroll import RUN, ROOT, START, trace
from verify import NS
import test_timing as shared

SIZE = '1080x2400'


class PrivateYatteeTiming(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(dir=ROOT/'build')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.out = Path(cls.temp.name)
        cls.rec = cls.out/'recording'
        cls.rec.mkdir()
        cls.meta = dict(shared.META, run=RUN, scope='private-virtual', start_boot_ns=START+5*NS,
                        layer='ioswine-metal-'+shared.GEN, display_id=10, package='iwscroll.'+RUN)
        with patch.object(shared, 'START', START+5*NS):
            (cls.rec/'frames.pftrace').write_bytes(shared.synth_trace(display_id=10))
        (cls.rec/'guard.txt').write_text('sf 75\nuptime 103\ncomplete\n')
        (cls.out/'artifacts.sha256').write_text('eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af  /data/local/tmp/ioswine/Yattee.app/Yattee\n'
                                               '83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35  /data/local/tmp/ioswine/Yattee.app/Info.plist\n')
        with (cls.out/'staged-host.sha256').open('w') as host, (cls.out/'artifacts.sha256').open('a') as remote:
            for i, name in enumerate(('kernel.dylib','helper','loader'),1):
                print(f'{i:064x}  /build/{name}',file=host)
                print(f'{i:064x}  {name}',file=remote)
        (cls.out/'browsing.json').write_text(json.dumps(dict(run=RUN, image='browsing.png', display=10, stack=12,
                  guest_pid=101, list_offset_at_180x400=0, ahb=SIZE, iwc1_generation=str(int(shared.GEN,16)))))
        (cls.out/'control.log').write_text('[classic-scroll] accepted single guest pid=101\n[hostpresent] client HELLO 1080x2400\n')
        cls.ready = (f'Yattee private timing ready run={RUN} display=10 stack=12 owner=121 guest=101 mode=2 '
                     f'viewport={SIZE} display_height=2408 boot_ns={START-NS}\n')
        cls.stop = f'Yattee private timing stopped display=10 owner=121 boot_ns={START+82*NS}\n'

    def fixtures(self, defect=''):
        meta = dict(self.meta)
        if defect == 'physical': meta.update(scope='physical', display_id=0)
        if defect == 'wrong recorder PID': meta['pid'] += 1
        (self.rec/'record.json').write_text(json.dumps(meta))
        (self.out/'display.log').write_text(self.ready + ('' if defect == 'missing owner stop' else self.stop))
        guest = list(trace(60, scope='private'))
        guest[1] = guest[1].replace('720/1600','1080/2400')
        gpu = ['IWM1 device: Turnip Adreno 730 Vulkan 1.4',
               'IWM2 AHB negotiated: guest='+('102' if defect == 'wrong guest PID' else '101')+f' RGBA8 {SIZE} stride=1088 '+
               ('buffers=2' if defect == 'one credit' else 'buffers=3 credits=2'),
               f'IWC1 complete generation={int(shared.GEN,16)} frame=18 released=0 latch_ns=1 present_fence=false']
        for i in range(1,3641):
            key = 1234567 + (1 if defect == 'frozen' else i%2 if defect == 'short replay' else ((i-1)//2*73)%127)
            if not (defect == 'missing guest identity' and i == 1500): guest.append(f'IWSCENE/{RUN}/{i}/{key}')
            if not (defect == 'missing GPU identity' and i == 1500):
                gpu.append(f'IWGPU/{RUN}/{shared.GEN}/{i+17}/{i}/{key + int(defect == "wrong hash" and i == 1500)}')
        (self.out/'guest.log').write_text('\n'.join(guest)+'\n')
        (self.out/'helper.log').write_text('\n'.join(gpu)+'\n')

    def measure(self):
        return analyze(self.out,RUN,os.getenv('TRACE_PROCESSOR','trace_processor_shell'))['timing']

    def test_composed_row_changes(self):
        self.fixtures()
        r = self.measure()
        self.assertEqual((r['result'],r['distinct'],r['fps'],r['held_row_presentations_in_window'], r['credits']),
                         ('PRIVATE VIRTUAL DIAGNOSTIC',1800,30,1800,2))

    def test_foreign_stale_or_incomplete(self):
        for defect in ('physical','wrong recorder PID','missing owner stop','wrong guest PID','one credit',
                       'frozen','short replay','missing guest identity','missing GPU identity','wrong hash'):
            with self.subTest(defect=defect), self.assertRaises(ValueError):
                self.fixtures(defect)
                self.measure()

    def test_return_after_dropped_or_untagged_submission_is_a_hold(self):
        # A -> B -> A, with B received and rendered but not composed. On a
        # display this is A -> A. Exercise real parsed marker and SF rows.
        meta = dict(self.meta, layer=shared.META['layer'])
        rows = trace_rows(os.getenv('TRACE_PROCESSOR','trace_processor_shell'), self.rec/'frames.pftrace', meta)
        keys = {i: i for i in range(1,3641)}
        keys[1501] = keys[1499]
        gpu = {(shared.GEN,i+17):(i,key) for i,key in keys.items()}
        token = str(2*(1500-1)+1)
        for omit in ('dropped','untagged'):
            frames = []
            for r in rows:
                if r['kind']=='surface' and r['token']==token:
                    if omit=='untagged': continue
                    r=dict(r,present='Dropped Frame')
                if omit=='untagged' and r['kind']=='mark' and r['detail'].split('/')[2]==str(1500+17): continue
                frames.append(r)
            report, shown = evaluate(meta, frames, keys, gpu, [], private_row_content=True)
            self.assertNotIn(1500,shown)
            self.assertNotIn(1501,shown)
            self.assertEqual((report['distinct'], report['held_row_presentations_in_window']),(3598,1))


if __name__ == '__main__':
    unittest.main(verbosity=2)
