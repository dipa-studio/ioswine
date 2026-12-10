"""Record or re-analyze real Yattee Browsing motion on its owned virtual display."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from verify import NS, workload
from analyze import (evaluate, evidence, helper_scanout, layer_generation, private_trace_layer,
                     recorder_guards, require, trace_rows)
from physical import source_content


def binding(display_log, browsing, run, size, start_ns=None):
    matches = re.findall(r'^Yattee private timing ready run=([0-9a-f]{16}) display=(\d+) stack=(\d+) '
                         r'owner=(\d+) guest=(\d+) mode=(\d+) viewport=(\d+x\d+) display_height=(\d+) '
                         r'boot_ns=(\d+)$', display_log, re.M)
    require(len(matches) == 1, 'missing or repeated private receiver')
    identity, display, stack, owner, guest, mode, viewport, height, boot = matches[0]
    require(identity == run == browsing['run'] and viewport == size and
            size in ('1080x2400', '1440x3200') and int(height) == int(size.split('x')[1])+8 and
            min(int(display), int(stack), int(mode), int(boot)) > 0 and min(int(guest), int(owner)) > 1 and owner != guest,
            'wrong private display, mode, owner or guest')
    require((int(guest), int(display), int(stack), size) ==
            (browsing['guest_pid'], browsing['display'], browsing['stack'], browsing['ahb']) and
            browsing['image'] == 'browsing.png' and abs(browsing['list_offset_at_180x400']) <= 2,
            'confirmed Browsing was not on this guest/display at the top')
    require(start_ns is None or int(boot) < start_ns, 'recorder predates private display')
    generation = int(browsing['iwc1_generation'])
    require(0 < generation < 2**64, 'missing Browsing IWC1 generation')
    return dict(run=run, scope='private-virtual', pid=int(owner), display_id=int(display),
                package='iwscroll.'+run, size=size, layer=f'ioswine-metal-{generation:016x}')


def analyze(out, run, tool):
    recording = out/'recording'
    meta = json.loads((recording/'record.json').read_text())
    display = (out/'display.log').read_text()
    browsing = json.loads((out/'browsing.json').read_text())
    bound = binding(display, browsing, run, meta['size'], meta['start_boot_ns'])
    require(all(meta[k] == v for k, v in bound.items()), 'wrong recording scope, owner, display, run, generation or size')
    stopped = re.findall(r'^Yattee private timing stopped display=(\d+) owner=(\d+) boot_ns=(\d+)$', display, re.M)
    t0, seconds = meta['start_boot_ns'], meta['seconds']
    t1 = t0 + seconds*NS
    require(len(stopped) == 1 and tuple(map(int, stopped[0][:2])) == (meta['display_id'], meta['pid']) and
            int(stopped[0][2]) >= t1, 'missing final private receiver/mode check')
    artifacts = (out/'artifacts.sha256').read_text().splitlines()
    for digest, file in [('eed01f9d9c3bacac8861681cccfd701f589fe81dcc4bf3565731683afdf387af','Yattee'),
                         ('83023ec712cd4cac4f544cdaf063f87403508ac3e44828bc44a4a98a1d0fca35','Info.plist')]:
        require(artifacts.count(f'{digest}  /data/local/tmp/ioswine/Yattee.app/{file}') == 1, 'wrong staged Yattee release')
    inputs = (out/'staged-host.sha256').read_text().splitlines()
    require(len(inputs) == 3, 'missing host runtime digests')
    for line, name in zip(inputs, ('kernel.dylib', 'helper', 'loader')):
        digest = line.split(' ', 1)[0]
        require(re.fullmatch('[0-9a-f]{64}', digest) and artifacts.count(f'{digest}  {name}') == 1,
                f'staged {name} differs from host build')
    guest, helper = out/'guest.log', out/'helper.log'
    motion = workload(guest, run, 'private', seconds)
    pid = motion['guest_pid']
    require(pid == browsing['guest_pid'] and motion['isws_canvas'] == meta['size'] and
            motion['motion_start_boot_ns'] < t0 < t1 < motion['up_boot_ns'], 'guest/PID or motion window mismatch')
    peer = (out/'control.log').read_text(errors='replace')
    require(re.findall(r'^\[classic-scroll\] accepted single guest pid=(\d+)$', peer, re.M) == [str(pid)] and
            peer.count('[hostpresent] client HELLO ') == 1, 'missing or replaced authenticated ISWS peer')
    require(not re.search(r'\[(?:snapshot|carender)\] frame |output=readback|ClassicToolbarProbe|^IWCLASSIC/',
                          guest.read_text(errors='replace'), re.M), 'fallback or toolbar in Yattee guest')
    text = helper.read_text(errors='replace')
    require(re.findall(r'^IWM2 AHB negotiated: guest=(\d+) ', text, re.M) == [str(pid)] and
            'IWC1 two credits declined' not in text, 'wrong guest or scanout downgrade')
    stride, samples, credits = helper_scanout(helper, meta)
    actual, gpu = source_content(guest, run), evidence(helper, run, 'IWGPU')
    generation = layer_generation(meta['layer'])
    require(credits == 2 and any((generation, f) in gpu for f in samples), 'no two-credit completed row scene')
    # The gesture may expire while the last (post-window) submit is awaiting
    # ACK. evaluate requires BOTH receipts for every measured/guard frame.
    require(all(seq not in actual or actual[seq] == key for seq, key in gpu.values()),
            'independent GPU/guest row hashes differ')
    guards = recorder_guards((recording/'guard.txt').read_text().splitlines(), meta)
    require(not guards, 'physical HWC guards in private recording')
    trace = recording/'frames.pftrace'
    meta['layer'] = private_trace_layer(tool, trace, meta)
    timing, shown = evaluate(meta, trace_rows(tool, trace, meta), actual, gpu, guards, private_row_content=True)
    keys = list(shown.values())
    require(timing['result'] == 'PRIVATE VIRTUAL DIAGNOSTIC' and timing['distinct'] == len(keys) and
            timing.get('stride_px') == [stride], 'missing changed display frames or inconsistent stride')
    require(len(set(keys)) >= 12 and all(len(set(keys[i:i+30])) >= 12 for i in range(0,len(keys)-29,30)),
            'frozen or short repeating cycle of displayed rows')
    timing.update(credits=credits, buffers=credits+1, viewport=bound['size'], gutter_px=8)
    return dict(workload=motion, timing=timing)


def record(args, run):
    from gpu_visual import Device, controller, references
    device = Device(args.repo, args.out, run, timed=True)
    browsing = controller(device, args.out, run, references(args.references), args.scale, timing_setup=True)[-1]
    size = f'{360*args.scale}x{800*args.scale}'
    bound = binding(device.log('display.log'), browsing, run, size)
    pid = browsing['guest_pid']
    device.shell(f"sh gpu-device.sh {run} check-receiver {bound['pid']}")
    device.shell(f'sh stage.sh grant {run} private {args.seconds} {pid}')
    device.shell(f'sh gpu-device.sh {run} wait-hit')
    cmd = [sys.executable, args.repo/'tests/apps/MetalDrawableProbe/timing/record.py', args.out/'recording',
           '--seconds', str(args.seconds)]
    for k, v in bound.items():
        cmd.extend(['--'+k.replace('_','-'), str(v)])
    subprocess.run(cmd, check=True, timeout=args.seconds+125)
    device.shell(f'sh gpu-device.sh {run} wait-end')
    device.shell('touch timing.stop')
    device.shell(f'sh gpu-device.sh {run} wait-finished')
    for name in ('display.log', 'guest.log', 'helper.log', 'control.log', 'artifacts.sha256'):
        device.pull(name, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=['record','analyze'])
    parser.add_argument('out', type=Path, help='scroll-<16 hex> evidence directory from run-gpu-zeus.sh timing')
    parser.add_argument('--repo', type=Path)
    parser.add_argument('--references', type=Path)
    parser.add_argument('--scale', type=int, choices=[3,4])
    parser.add_argument('--seconds', type=int, choices=[60,600])
    parser.add_argument('--trace-processor', default=os.getenv('TRACE_PROCESSOR','trace_processor_shell'))
    args = parser.parse_args()
    name = re.fullmatch(r'scroll-([0-9a-f]{16})', args.out.name)
    require(name, 'not a private Yattee run directory')
    if args.action == 'record':
        require(all((args.repo,args.references,args.scale,args.seconds)), 'missing private setup arguments')
        record(args, name[1])
    result = analyze(args.out, name[1], args.trace_processor)
    report = json.dumps(result, indent=2)+'\n'
    if args.action == 'record':
        (args.out/'private-timing.json').write_text(report)
    print(report, end='')


if __name__ == '__main__':
    try:
        main()
    except (OSError,ValueError,TypeError,KeyError,IndexError,subprocess.SubprocessError) as exc:
        sys.exit(f'INCONCLUSIVE private Yattee: {exc}')
