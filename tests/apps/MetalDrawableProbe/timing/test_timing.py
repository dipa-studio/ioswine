"""Host-only checks, including a wire-format trace parsed by a real trace_processor."""
import os
from pathlib import Path
import subprocess
import json
import tempfile
import unittest

from analyze import NS, evaluate, evidence, private_trace_layer, trace_rows
from blur import verify
import record

P = 16_666_667
START = 10*NS
GEN = '0123456789abcdef'
META = dict(run='host081', layer='ioswine-metal-'+GEN+'#7', pid=121, sf_pid=75, display_id=0,
            start_boot_ns=START, scope='physical', size='1080x2400', seconds=60)


# Perfetto TracePacket field numbers: clock_snapshot=6, process_tree=2,
# ftrace_events=1, frame_timeline_event=76. The five FrameTimeline submessages
# below use the AOSP proto (linked in README). This exercises parser joins,
# clocks, is_buffer args, ftrace PID attribution and SQL on the wire format.
def varint(n):
    out = bytearray()
    while n >= 128:
        out.append((n & 127) | 128)
        n >>= 7
    out.append(n)
    return bytes(out)


def field(key, value):
    if isinstance(value, int):
        return varint(8*key) + varint(value)
    if isinstance(value, str):
        value = value.encode()
    return varint(8*key+2) + varint(len(value)) + value


def synth_trace(*, display_id=0, display_fields=None, surface_fields=None, trace_config=None, extra_packets=()):
    packets = []
    if display_fields is None:
        display_fields = [(4, 1), (5, 1), (7, 1), (8, 1)]
    if surface_fields is None:
        surface_fields = [(6, 1), (7, 1), (9, 1), (10, 1), (11, 1)]

    def packet(ts, k, v):
        packets.append((ts, field(1, field(8, ts) + field(58, 6) + field(10, 1) + field(k, v))))

    def slice_(start, duration, kind, cookie, args):
        packet(start, 76, field(kind, field(1, cookie) + b''.join(field(k, v) for k, v in args)))
        packet(start+duration, 76, field(5, field(1, cookie)))

    if trace_config is not None:
        packet(NS, 33, trace_config)
    for ts, k, v in extra_packets:
        packet(ts, k, v)
    packet(NS, 6, field(1, field(1, 6)+field(2, NS)) + field(1, field(1, 3)+field(2, NS)) + field(2, 6))
    pid, sf = META['pid'], META['sf_pid']
    packet(NS, 2, field(1, field(1, pid)+field(3, 'org.ioswine.surface')) +
           field(1, field(1, sf)+field(3, '/system/bin/surfaceflinger')))
    for i in range(3640):
        t = START + (i-20)*P
        seq, token, display = i+1, 2*i+1, 2*i+2
        st = [(2, token), (3, display), (4, pid), (5, META['layer'])]
        dt = [(2, display), (3, sf)]
        slice_(t-10_000_000, 8_000_000, 3, 8*i+1, st)
        slice_(t-9_000_000, 4_000_000, 4, 8*i+2, st + surface_fields)
        slice_(t-4_000_000, 3_900_000, 1, 8*i+3, dt)
        slice_(t-3_000_000, 3_000_000, 2, 8*i+4, dt + display_fields)
        # Another layer shares the same frame tokens and owner, as in real traces.
        if i % 60 == 0:
            other = st[:-1] + [(5, 'unrelated#9')]
            slice_(t-9_000_000, 4_000_000, 4, 8*i+5, other + [(6, 1), (9, 1), (10, 1), (11, 1)])
        name = f'B|{pid}|IWBUF/{GEN}/{seq+17}/{token}/{display_id}/1080/2400/1088/{P}'
        def print_event(ts, text):
            return field(2, field(1, ts)+field(2, pid)+field(3, field(1, 0)+field(2, text)))
        packet(t-6_000_000, 1, field(1, 0)+print_event(t-6_000_000, name)+print_event(t-5_999_999, 'E'))
    return b''.join(p for _, p in sorted(packets))


class TimelineTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR'))
        trace = Path(cls.tmp.name, 'host-fixture.pftrace')
        trace.write_bytes(synth_trace())
        cls.rows = trace_rows(os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell'), trace, META)
        cls.receipts = {i:i for i in range(1, 3641)}
        cls.gpu = {(GEN,i+17):(i,i) for i in cls.receipts}
        cls.hwc = [(START+i*NS, P) for i in range(-1, 62)]

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_eval(self, rows=None, meta=META, hwc=None, gpu=None):
        return evaluate(meta, rows or self.rows, self.receipts, self.gpu if gpu is None else gpu,
                        self.hwc if hwc is None else hwc)[0]

    def test_real_parser(self):
        r = self.run_eval()
        self.assertEqual((r['result'], r['distinct'], r['missed_refreshes']), ('PASS physical timing', 3600, 0))
        self.assertAlmostEqual(r['p95_ms'], 16.666667)

    def test_live_layer_owner_and_spelling(self):
        tool = os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')
        trace = Path(self.tmp.name, 'host-fixture.pftrace')
        meta = dict(META, scope='private-virtual', display_id=7, layer='TX - '+META['layer'])
        self.assertEqual(private_trace_layer(tool,trace,meta), META['layer'])
        selector = 'ioswine-metal-' + GEN
        self.assertEqual(private_trace_layer(tool,trace,dict(meta,layer=selector)), META['layer'])
        for invalid in (dict(meta,pid=111),dict(meta,layer=META['layer']+'0'),dict(meta,display_id=0),META):
            with self.assertRaises(ValueError):
                private_trace_layer(tool,trace,invalid)

    def test_private_generation_without_list(self):
        # Actual SurfaceFrame proto packets (not SQL mocks). Same-generation
        # lookalikes and another PID's valid suffix must not become candidates.
        tool = os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')
        base = 'ioswine-metal-'+GEN
        meta = dict(META, scope='private-virtual', display_id=62, layer=base)
        path = Path(self.tmp.name, 'private-names.pftrace')
        def write(names):
            packets = []
            for i,(pid,name) in enumerate(names,1):
                surface = b''.join(field(k,v) for k,v in [(1,i),(2,i),(3,2*i),(4,pid),(5,name),(6,1),(9,1),(10,1),(11,1)])
                for ts, event in [(10*i,field(4,surface)),(10*i+1,field(5,field(1,i)))]:
                    packets.append(field(1,field(8,ts)+field(76,event)))
            path.write_bytes(b''.join(packets))
        others = [(121,'mirror '+base+'#8'),(121,base+'0#1'),(121,base+'#8/mirror'),(121,base+'#8x'),
                  (121,base+'#'),(121,'tx - '+base+'#8'),(111,'TX - '+base+'#777')]
        write(others)
        with self.assertRaisesRegex(ValueError, 'found 0'): private_trace_layer(tool,path,meta)
        for exact in (base,base+'#89','TX - '+base,'TX - '+base+'#89'):
            write(others+[(121,exact),(121,exact)])
            self.assertEqual(private_trace_layer(tool,path,meta),exact)
        for rival in (base+'#90','TX - '+base+'#89',base):
            write(others+[(121,base+'#89'),(121,rival)])
            with self.assertRaisesRegex(ValueError, 'found 2'): private_trace_layer(tool,path,meta)

    def test_cli(self):
        d = Path(self.tmp.name)
        (d/'record.json').write_text(json.dumps(META))
        (d/'frames.pftrace').hardlink_to(d/'host-fixture.pftrace')
        (d/'guard.txt').write_text(f'sf {META["sf_pid"]}\nuptime {START/NS-2:.2f}\n' +
                                  '\n'.join(f'hwc {t/NS} {p}' for t,p in self.hwc) + '\ncomplete\n')
        (d/'guest.log').write_text('IWCLASSIC/host081/toolbar/solarium-off/snapshot-off/carender-off\n' +
            ''.join(f'IWSCENE/host081/{n}/{n}\n' for n in self.receipts))
        g = d/'helper.log'
        g.write_text('IWM1 device: Turnip Adreno (TM) 730 | Vulkan 1.3\n' +
                     'IWM2 AHB negotiated: guest=330 RGBA8 1080x2400 stride=1088 buffers=2\n' +
                     f'IWC1 complete generation={int(GEN,16)} frame=120 released=119 latch_ns=123 present_fence=false\n' +
                     ''.join(f'IWGPU/host081/{GEN}/{n+17}/{n}/{n}\n' for n in self.receipts))
        command = ['python3', Path(__file__).with_name('analyze.py'), d, '--gpu', g, '--guest', d/'guest.log',
                   '--trace-processor', os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')]
        r = subprocess.run(command, text=True, capture_output=True, timeout=40)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(json.loads(r.stdout)['distinct'], 3600)
        # Actual layer-name filtering (another layer carries the same tokens).
        (d/'record.json').write_text(json.dumps(dict(META, layer='ioswine-metal-1111111111111111#7')))
        r = subprocess.run(command, text=True, capture_output=True, timeout=40)
        self.assertEqual(r.returncode, 2, r.stderr)

        # Replay the same full 60-second interval on an owned virtual display.
        # Its fixture observed the content generation before recording and at
        # stop; a prior blank session must not change any counts in this window.
        private = d/'private-session'
        private.mkdir()
        (private/'frames.pftrace').write_bytes(synth_trace(display_id=7))
        (private/'record.json').write_text(json.dumps(dict(META, scope='private-virtual', display_id=7)))
        (private/'guard.txt').write_text(f'sf {META["sf_pid"]}\nuptime {START/NS-2:.2f}\ncomplete\n')
        (d/'display.log').write_text('private timing ready run=host081 display=7 stack=7 owner=121 guest=330 mode=40 '
            'size=1080x2400 requested_hz=60.000 mode_hz=60.000 boot_ns=1000000000\n'
            f'private timing bound generation={GEN} boot_ns=1500000000\n'
            f'private timing stopped display=7 owner=121 acquisitions=3640 generation={GEN} boot_ns={START+61*NS}\n')
        live = 'direct Android Vulkan HAL vk0: /test/turnip.so\n' + g.read_text()
        session = live[:live.index('IWC1 complete')]
        blank = ('IWM1 listening: /test/iwm.sock\n' + session +
                 'AHB submitted frame=1 draws=0 cpu_readback=false acquire_fd=true\n'
                 'IWM2 layer frame=1 draws=0 output=1 pixel_readback=false vibrant=0 scene_commands=ee6c1c16400c35ca\n'
                 'IWC1 complete generation=15 frame=1 released=0 latch_ns=100 present_fence=true\n'
                 'IWC1 complete generation=15 frame=0 released=1 latch_ns=120 present_fence=true\n')
        g.write_text(blank + live)
        command[2] = private
        command.append('--observed-private-layer')
        r = subprocess.run(command, text=True, capture_output=True, timeout=40)
        self.assertEqual(r.returncode, 2, r.stderr)
        result = json.loads(r.stdout)
        self.assertEqual((result['result'], result['distinct'], result['missed_refreshes']), ('PRIVATE VIRTUAL DIAGNOSTIC', 3600, 0))
        # A re-offer between measured receipts invalidates the run even if a
        # caller supplies an otherwise perfectly paced trace for the old layer.
        cut = live.index(f'IWGPU/host081/{GEN}/1817/')
        g.write_text(blank + live[:cut] + session + live[cut:])
        r = subprocess.run(command, text=True, capture_output=True, timeout=40)
        self.assertEqual(r.returncode, 2)
        self.assertIn('AHB renegotiation', r.stderr)
        self.assertFalse(r.stdout.strip())

    def change(self, kind, **fields):
        rows = self.rows.copy()
        index = next(i for i,r in enumerate(rows) if r['kind'] == kind and int(r['ts']) > START + 3*NS)
        rows[index] = dict(rows[index], **fields)
        return rows

    def test_invalid_or_partial(self):
        for rows in (self.change('surface', detail='No'), self.change('surface', expected_dur='[NULL]'),
                     self.change('display', present='Unknown Present'), self.change('display', dur='-1'),
                     self.change('surface', display_token='0'), self.change('mark', dur='-1'),
                     self.change('surface', token='1234567'), self.change('display', expected_dur='-1'),
                     [r for r in self.rows if int(r['ts']) <= START+30*NS],
                     [r for r in self.rows if r['kind'] != 'boot'],
                     [dict(r, detail='0') if r['kind']=='boot' else r for r in self.rows],
                     self.rows + [dict(self.rows[0], kind='loss', detail='bytes_overwritten', dur='10')]):
            with self.subTest(), self.assertRaises(ValueError):
                self.run_eval(rows)

    def test_identity(self):
        sample = next(r for r in self.rows if r['kind']=='mark' and int(r['ts'])>START+NS)
        for key, val in ((1, '0123456789abcdee'), (2, '0'), (3, '5'), (4, '2'), (5, '2'), (7, '72'), (8, '8333333')):
            parts = sample['detail'].split('/')
            parts[key] = val
            rows = [dict(r, detail='/'.join(parts)) if r is sample else r for r in self.rows]
            with self.subTest(key=key), self.assertRaises(ValueError):
                self.run_eval(rows)
        for stale in (self.rows+[sample], [r for r in self.rows if r is not sample]):
            with self.assertRaises(ValueError):
                self.run_eval(stale)
        with self.assertRaises(ValueError): self.run_eval(hwc=[(START, 8333333), (START+60*NS, 8333333)])
        with self.assertRaises(ValueError): self.run_eval(gpu={})
        for seq_content in [(100,100), (102,102), (101,100)]:
            wrong = dict(self.gpu)
            wrong[GEN,101+17] = seq_content
            with self.assertRaises(ValueError): self.run_eval(gpu=wrong)
        with self.assertRaises(ValueError): self.run_eval(meta=dict(META, seconds=600))

    def test_drops_are_not_presents(self):
        rows = [dict(r, present='Dropped Frame') if r['kind']=='surface' and int(r['token'])%100==1 else r
                for r in self.rows]
        out = self.run_eval(rows)
        self.assertIn('FAIL', out['result'])
        self.assertEqual((out['missed_refreshes'],out['dropped_submissions']), (72,72))
        for freq, expected in ((200, 'FAIL'), (240, 'PASS')):
            rr = [dict(r, present='Dropped Frame') if r['kind']=='surface' and int(r['token']) % freq == 1 else r
                  for r in self.rows]
            self.assertTrue(self.run_eval(rr)['result'].startswith(expected))

    def test_p95(self):
        rr = []
        for r in self.rows:
            if r['kind'] == 'display' and int(r['display_token']) % 20 == 0:
                r = dict(r, dur=int(r['dur']) + 1_800_000)
            rr.append(r)
        self.assertGreater(self.run_eval(rr)['p95_ms'], 18)
        self.assertTrue(self.run_eval(rr)['result'].startswith('FAIL'))

    def test_full_soak_window(self):
        # Rescale interval count, not time units: ten real 60-second periods
        # and distinct IWC1/app/display IDs. The short real proto was parsed above.
        rows = [dict(r,dur=int(r['dur'])+540*NS) if r['kind']=='bounds' else r
                for r in self.rows if r['kind'] in ('bounds','boot','clock_offset')]
        inner = [r for r in self.rows if r['kind'] in ('surface','display','mark')]
        for minute in range(10):
            offset = 3600*minute
            for r in inner:
                k = r['kind']
                if k == 'mark':
                    parts = r['detail'].split('/')
                    seq = int(parts[2])-17
                    parts[2],parts[3] = str(seq+17+offset),str(int(parts[3])+2*offset)
                    changes = {'detail':'/'.join(parts)}
                else:
                    seq = (int(r['display_token'])//2)
                    changes = {'display_token':int(r['display_token'])+2*offset,
                               'token':int(r['token'])+2*offset if k=='surface' else 0,
                               'expected_ts':int(r['expected_ts'])+offset*P}
                if (minute > 0 and seq <= 20) or (minute < 9 and seq > 3620):
                    continue
                rows.append(dict(r, ts=int(r['ts'])+offset*P, **changes))
        guest = {i:i for i in range(1,36041)}
        gpu = {(GEN,i+17):(i,i) for i in guest}
        hwc = [(START+i*NS,P) for i in range(-1,602)]
        result,_ = evaluate(dict(META,seconds=600), rows, guest, gpu, hwc)
        self.assertEqual((result['result'],result['distinct']),('PASS physical timing',36000))

    def test_virtual(self):
        rows = [dict(r, detail=r['detail'].replace('/0/1080/', '/3/1080/')) if r['kind']=='mark' else r for r in self.rows]
        out = self.run_eval(rows, meta=dict(META, scope='private-virtual', display_id=3), hwc=[])
        self.assertEqual(out['result'], 'PRIVATE VIRTUAL DIAGNOSTIC')
        self.assertIn('surface_frame_cadence', out)
        self.assertIn('virtual_display_diagnostics', out)
        # Real trace loss counters MUST still fail closed on private-virtual.
        for stat in ('traced_buf_bytes_overwritten', 'traced_buf_chunks_overwritten', 'traced_buf_chunks_discarded',
                     'ftrace_cpu_overrun_delta', 'ftrace_cpu_dropped_events_delta', 'frame_timeline_unpaired_end_event',
                     'traced_buf_trace_writer_packet_loss'):
            with self.subTest(stat=stat), self.assertRaises(ValueError):
                self.run_eval(rows + [dict(rows[0], kind='loss', detail=stat, dur='1')],
                              meta=dict(META, scope='private-virtual', display_id=3), hwc=[])

    def test_record_config_and_ring_buffer_loss(self):
        cfg = record.trace_config('org.ioswine.surface', 60)
        self.assertIn('fill_policy: RING_BUFFER', cfg)
        self.assertIn('write_into_file: true', cfg)
        self.assertIn('file_write_period_ms: 1000', cfg)
        self.assertIn('flush_period_ms: 5000', cfg)
        self.assertNotIn('DISCARD', cfg)
        for seconds, kb in ((60, 8192), (600, 65536)):
            private = record.trace_config('iwclassic.test', seconds, 'private-virtual')
            self.assertIn(f'size_kb: {kb} fill_policy: RING_BUFFER', private)
            self.assertIn('android.surfaceflinger.frametimeline', private)
            self.assertNotIn('write_into_file', private)
            self.assertNotIn('file_write_period_ms', private)
        tool = os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')
        # Valid Perfetto v56 TraceConfig: RING_BUFFER (4=1) + write_into_file (8=1) + file_write_period_ms (9=1000) + flush_period_ms (13=5000).
        good_cfg = (field(1, field(1, 8192) + field(4, 1)) + field(3, 72000) +
                    field(8, 1) + field(9, 1000) + field(10, 134217728) + field(13, 5000))
        good_path = Path(self.tmp.name, 'good-cfg.pftrace')
        good_path.write_bytes(synth_trace(trace_config=good_cfg))
        good_rows = trace_rows(tool, good_path, META)
        self.assertEqual([r for r in good_rows if r['kind'] == 'loss'], [])
        self.assertEqual(self.run_eval(good_rows)['result'], 'PASS physical timing')
        # Pre-fix DISCARD + no-flush TraceConfig MUST fail closed on physical traces.
        bad_cfg = field(1, field(1, 8192) + field(4, 2)) + field(3, 72000) + field(8, 1) + field(9, 1000) + field(10, 134217728)
        bad_path = Path(self.tmp.name, 'bad-cfg.pftrace')
        bad_path.write_bytes(synth_trace(trace_config=bad_cfg))
        bad_rows = trace_rows(tool, bad_path, META)
        bad_names = {r['detail'] for r in bad_rows if r['kind'] == 'loss'}
        self.assertTrue({'config_write_into_file_discard', 'config_write_into_file_no_flush'} <= bad_names)
        with self.assertRaisesRegex(ValueError, 'trace loss/parser error'):
            self.run_eval(bad_rows)
        # Actual RING_BUFFER overwrite (BufferStats.bytes_overwritten/chunks_overwritten) and unpaired FrameEnd
        # MUST fail closed on BOTH physical and private-virtual.
        overrun_stats = field(1, field(12, 8388608) + field(3, 4096) + field(4, 1))
        overrun_path = Path(self.tmp.name, 'overrun.pftrace')
        overrun_path.write_bytes(synth_trace(trace_config=good_cfg, extra_packets=[(NS + 1, 35, overrun_stats)]))
        overrun_rows = trace_rows(tool, overrun_path, META)
        self.assertTrue(any(r['kind'] == 'loss' and r['detail'] in ('traced_buf_bytes_overwritten', 'traced_buf_chunks_overwritten')
                            for r in overrun_rows))
        with self.assertRaisesRegex(ValueError, 'trace loss/parser error'):
            self.run_eval(overrun_rows)
        v_overrun = [dict(r, detail=r['detail'].replace('/0/1080/', '/3/1080/')) if r['kind'] == 'mark' else r for r in overrun_rows]
        with self.assertRaisesRegex(ValueError, 'trace loss/parser error'):
            self.run_eval(v_overrun, meta=dict(META, scope='private-virtual', display_id=3), hwc=[])
        unpaired_path = Path(self.tmp.name, 'unpaired.pftrace')
        unpaired_path.write_bytes(synth_trace(trace_config=good_cfg, extra_packets=[(NS + 2, 76, field(5, field(1, 9999999)))]))
        unpaired_rows = trace_rows(tool, unpaired_path, META)
        self.assertTrue(any(r['kind'] == 'loss' and r['detail'] == 'frame_timeline_unpaired_end_event' for r in unpaired_rows))
        with self.assertRaisesRegex(ValueError, 'trace loss/parser error'):
            self.run_eval(unpaired_rows)

    def test_virtual_unspecified_present_and_physical_strict(self):
        # Reproduce the exact Android 16 virtual display ActualDisplayFrameStart wire fields:
        # present_type=0 (PRESENT_UNSPECIFIED), jank_type=264 (Display HAL | Unknown Jank),
        # prediction_type=1 (Valid Prediction), jank_severity_type=0 (Unknown).
        tool = os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')
        good_cfg = (field(1, field(1, 8192) + field(4, 1)) + field(3, 72000) +
                    field(8, 1) + field(9, 1000) + field(10, 134217728) + field(13, 5000))
        vmeta = dict(META, scope='private-virtual', display_id=68)
        vpath = Path(self.tmp.name, 'virtual-unspec.pftrace')
        vpath.write_bytes(synth_trace(
            display_id=68,
            display_fields=[(4, 0), (5, 0), (6, 0), (7, 264), (8, 1), (9, 0)],
            surface_fields=[(6, 3), (7, 1), (8, 0), (9, 4), (10, 1), (11, 1), (12, 3)],
            trace_config=good_cfg,
        ))
        vrows = trace_rows(tool, vpath, vmeta)
        losses = {r['detail']: int(r['dur']) for r in vrows if r['kind'] == 'loss'}
        self.assertEqual(losses, {'frame_timeline_event_parser_errors': 3640})
        unspec = sum(int(r['dur']) for r in vrows if r['kind'] == 'sf_unspecified_display')
        self.assertEqual(unspec, 3640)
        # Physical scope MUST fail closed on this trace (both for parser errors AND for Unspecified Present).
        phys_rows = [dict(r, detail=r['detail'].replace('/68/1080/', '/0/1080/')) if r['kind'] == 'mark' else r for r in vrows]
        with self.assertRaisesRegex(ValueError, 'frame_timeline_event_parser_errors'):
            self.run_eval(phys_rows, meta=META)
        with self.assertRaisesRegex(ValueError, 'unknown present'):
            self.run_eval([r for r in phys_rows if r['kind'] != 'loss'], meta=META)
        # Private-virtual accepts exact 1:1 accounting and reports honest diagnostics + exit-2 classification.
        out = self.run_eval(vrows, meta=vmeta, hwc=[])
        self.assertEqual((out['result'], out['distinct']), ('PRIVATE VIRTUAL DIAGNOSTIC', 3600))
        diag = out['virtual_display_diagnostics']
        self.assertEqual(diag['joined_unspecified_present'], 3640)
        self.assertEqual(diag['sf_unspecified_display_frames'], 3640)
        self.assertEqual(diag['frame_timeline_event_parser_errors'], 3640)
        self.assertEqual(diag['untagged_submissions'], 0)
        self.assertEqual(diag['trace_config_warnings'], {})
        # Even ONE extra parser error breaks 1:1 accounting and MUST fail closed on private-virtual.
        extra_err = [dict(r, dur='3641') if r['kind'] == 'loss' and r['detail'] == 'frame_timeline_event_parser_errors' else r
                     for r in vrows]
        with self.assertRaisesRegex(ValueError, 'frame_timeline_event_parser_errors'):
            self.run_eval(extra_err, meta=vmeta, hwc=[])
        # SurfaceFrame with Unspecified Present MUST fail closed even on private-virtual.
        bad_surf = [dict(r, present='Unspecified Present') if r['kind'] == 'surface' and int(r['token']) == 401 else r
                    for r in vrows]
        with self.assertRaisesRegex(ValueError, 'unknown present'):
            self.run_eval(bad_surf, meta=vmeta, hwc=[])
        # Single untagged submission gap (receiver skipped tagging one frame, both IWGPU and IWSCENE intact):
        # private-virtual accepts & records untagged_submissions=1 (never counts it as presented),
        # while physical STILL fails closed.
        drop_tok = 401
        gap_vrows = [r for r in vrows if not (r['kind'] == 'mark' and int(r['detail'].split('/')[3]) == drop_tok)
                     and not (r['kind'] == 'surface' and int(r['token']) == drop_tok)]
        g_out = self.run_eval(gap_vrows, meta=vmeta, hwc=[])
        self.assertEqual((g_out['result'], g_out['distinct'], g_out['virtual_display_diagnostics']['untagged_submissions']),
                         ('PRIVATE VIRTUAL DIAGNOSTIC', 3599, 1))
        # Missing receipt across that untagged gap MUST fail closed on private-virtual too.
        missing_gpu = {k: v for k, v in self.gpu.items() if k != (GEN, 201 + 17)}
        with self.assertRaises(ValueError):
            self.run_eval(gap_vrows, meta=vmeta, hwc=[], gpu=missing_gpu)
        gap_prows = [r for r in self.rows if not (r['kind'] == 'mark' and int(r['detail'].split('/')[3]) == drop_tok)
                     and not (r['kind'] == 'surface' and int(r['token']) == drop_tok)]
        with self.assertRaises(ValueError):
            self.run_eval(gap_prows, meta=META)

    def test_boottime_monotonic_suspend_delta(self):
        tool = os.environ.get('TRACE_PROCESSOR', 'trace_processor_shell')
        # Case 1: BOOTTIME and MONOTONIC advance in lockstep (no kernel suspend).
        nosuspend_packets = [
            (START + 30 * NS, 6, field(1, field(1, 6) + field(2, START + 30 * NS)) +
                                 field(1, field(1, 3) + field(2, START + 30 * NS)) + field(2, 6)),
            (START + 60 * NS, 6, field(1, field(1, 6) + field(2, START + 60 * NS)) +
                                 field(1, field(1, 3) + field(2, START + 60 * NS)) + field(2, 6)),
        ]
        p_ok = Path(self.tmp.name, 'clock-nosuspend.pftrace')
        p_ok.write_bytes(synth_trace(display_id=3, extra_packets=nosuspend_packets))
        vmeta = dict(META, scope='private-virtual', display_id=3)
        ok_rows = trace_rows(tool, p_ok, vmeta)
        ok_out = self.run_eval(ok_rows, meta=vmeta, hwc=[])
        self.assertEqual(ok_out['clock_snapshots'], 3)
        self.assertAlmostEqual(ok_out['boottime_minus_monotonic_delta_ms'], 0.0)
        self.assertAlmostEqual(ok_out['boottime_minus_monotonic_max_step_ms'], 0.0)

        # Case 2: Kernel deep-sleep suspend of +1250 ms between snapshots (BOOTTIME
        # advances while MONOTONIC stays frozen during suspend).
        suspend_ns = 1_250_000_000
        suspend_packets = [
            (START + 30 * NS, 6, field(1, field(1, 6) + field(2, START + 30 * NS)) +
                                 field(1, field(1, 3) + field(2, START + 30 * NS - suspend_ns)) + field(2, 6)),
            (START + 60 * NS, 6, field(1, field(1, 6) + field(2, START + 60 * NS)) +
                                 field(1, field(1, 3) + field(2, START + 60 * NS - suspend_ns)) + field(2, 6)),
        ]
        p_sus = Path(self.tmp.name, 'clock-suspend.pftrace')
        p_sus.write_bytes(synth_trace(display_id=3, extra_packets=suspend_packets))
        sus_rows = trace_rows(tool, p_sus, vmeta)
        sus_out = self.run_eval(sus_rows, meta=vmeta, hwc=[])
        self.assertEqual(sus_out['clock_snapshots'], 3)
        self.assertAlmostEqual(sus_out['boottime_minus_monotonic_delta_ms'], 1250.0)
        self.assertAlmostEqual(sus_out['boottime_minus_monotonic_max_step_ms'], 1250.0)

    def test_gpu_off(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d, 'helper.log')
            path.write_text('IWM1 device: llvmpipe Vulkan 1.3\nIWGPU/host081/1/1\n')
            with self.assertRaises(ValueError): evidence(path, 'host081', 'IWGPU')
            path.write_text('IWCLASSIC/host081/toolbar/solarium-off/snapshot-off/carender-off\n[snapshot] frame 3\nIWSCENE/host081/1/1\n')
            with self.assertRaises(ValueError): evidence(path, 'host081', 'IWSCENE')


class PixelTest(unittest.TestCase):
    """ImageMagick generates controls independently of both guest and analyzer.
    Never use these as app, Android, Vulkan, or physical-display evidence."""

    def screens(self, directory, seq, fault=''):
        size, w, h = '512x1024', 512, 1024
        draw = []
        shift = (8 if fault == 'wrong-content' else seq % 64) * 2
        for i in range(-2, 9):
            x = i*64 + shift
            draw += ['-fill', '#0a33f5' if i % 2 else '#f5330a', '-draw', f'rectangle {x},0 {x+63},{h}']
        cmd = ['magick', '-size', size, 'xc:black', *draw]
        if fault == 'global': cmd += ['-blur', '0x7']
        cmd += ['(', '+clone']
        if fault not in ('tint', 'opaque'):
            cmd += ['-virtual-pixel', 'edge', '-blur', '128x42.6667' if fault != 'weak' else '0x7']
        if fault != 'no-saturation':
            # Reference implementation: ImageMagick gaussian + color matrix;
            # does not call the capture oracle or run the Vulkan shader.
            cmd += ['-color-matrix', '1.62992 -0.57216 -0.05776 -0.17008 1.22784 -0.05776 -0.17008 -0.57216 1.74224']
        if fault == 'stale': cmd += ['-roll', '+29+0']
        cmd += ['-fill', 'white', '-colorize', '100%' if fault=='opaque' else '35%',
                '-crop', f'{w}x102+0+461', '+repage', ')', '-geometry', '+0+461', '-composite',
                '-fill', 'white', '-draw', 'rectangle 225,473 287,544', '-fill', 'black']
        if fault != 'no-text':
            for rect in ('246,486 249,518', '246,486 265,491', '246,501 263,505', '246,514 265,518'):
                cmd += ['-draw', 'rectangle '+rect]
        if fault == 'soft-text':
            cmd += ['(', '+clone', '-crop', '62x71+225+473', '+repage', '-blur', '0x4', ')',
                    '-geometry', '+225+473', '-composite']
        code = (2 << 18) | (seq << 2) | 1
        for bit in range(20):
            x = round((.1+bit*.04)*w)
            cmd += ['-fill', 'black' if code & (1 << (19-bit)) else 'white',
                    '-draw', f'rectangle {x},737 {x+20},783']
        out = directory / f'fixture-{seq}-{fault}.png'
        subprocess.run(cmd + ['-depth', '8', str(out)], check=True, capture_output=True, timeout=20)
        return out

    def test_independent_scope_controls(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            seqs = (8, 22, 38)
            receipts = {seq: seq for seq in seqs}
            gpu = {(GEN,seq+17):(seq,seq) for seq in seqs}
            good = [self.screens(directory, seq) for seq in seqs]
            self.assertEqual(verify(good, None, receipts, gpu), list(seqs))
            for kind in ('global', 'tint', 'opaque', 'stale', 'no-text', 'soft-text', 'wrong-content', 'weak', 'no-saturation'):
                with self.subTest(kind=kind), self.assertRaises(ValueError):
                    verify([*good[:2],self.screens(directory, seqs[-1], kind)], None, receipts, gpu)
            for screens in ([good[0],good[0],good[2]], list(reversed(good))):
                with self.assertRaises(ValueError): verify(screens, None, receipts, gpu)
            with self.assertRaises(ValueError): verify(good, None, receipts, {})


if __name__ == '__main__':
    unittest.main()
