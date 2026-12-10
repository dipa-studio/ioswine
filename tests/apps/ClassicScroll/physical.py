"""Join an authenticated Yattee motion window to real CA scene, hardware and FrameTimeline receipts."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

from verify import workload
from analyze import evaluate, evidence, helper_scanout, layer_generation, recorder_guards, require, trace_rows


def source_content(path, run):
    # The *actual CA producer*, not this controller, must identify the painted
    # content. The existing toolbar-specific header would be false for Yattee.
    ids = {}
    with path.open(errors='replace') as log:
        for line in log:
            if line.startswith('IWSCENE/'):
                words = line.rstrip().split('/')
                require(len(words) == 4 and words[1] == run, 'mixed or malformed scene receipts')
                seq, content = map(int, words[2:])
                require(0 < seq < 2**64 and 0 < content < 2**64 and seq not in ids, 'duplicate or invalid scene')
                ids[seq] = content
    require(ids, 'no source-side content identities from the real app scene producer')
    return ids


def join_content(actual, gpu):
    # A list can return to the *same* painted position on a subsequent stroke.
    # Raw scene fingerprints need not increase. Match both raw identities first.
    # The shared numbered-pattern evaluator uses strictly increasing content
    # revisions. Keep adjacent duplicate content on the SAME revision so it is
    # still rejected, and retain the raw identities for the replay check below.
    versions = {}
    last, revision = None, 0
    for seq, key in sorted(actual.items()):
        if key != last:
            revision += 1
        versions[seq] = revision
        last = key
    joined = {}
    for frame, (seq, raw) in gpu.items():
        require(actual.get(seq) == raw, 'GPU content does not match its original app scene')
        joined[frame] = seq, versions[seq]
    return versions, joined


def physical(recording, guest, helper, tool):
    meta = json.loads((recording / 'record.json').read_text())
    motion = workload(guest, meta['run'], 'physical', meta['seconds'], recording)
    pids = re.findall(r'^IWM2 AHB negotiated: guest=(\d+) ', helper.read_text(errors='replace'), re.M)
    require(pids == [str(motion['guest_pid'])], 'AHB was not negotiated by this Yattee guest')
    stride, samples, _credits = helper_scanout(helper, meta)
    generation = layer_generation(meta['layer'])
    gpu = evidence(helper, meta['run'], 'IWGPU')
    require(any((generation, n) in gpu for n in samples), 'IWC1 completion is not for a rendered frame')
    actual = source_content(guest, meta['run'])
    revisions, frames = join_content(actual, gpu)
    hwc = recorder_guards((recording / 'guard.txt').read_text().splitlines(), meta)
    rows = trace_rows(tool, recording / 'frames.pftrace', meta)
    timing, presented = evaluate(meta, rows, revisions, frames, hwc)
    require(stride in timing.get('stride_px', [stride]), 'presenter/backend stride mismatch')
    # Detect short loops of stale content even if a different frame ID and a
    # different *previous* picture were submitted each time. A 110 pt/s list
    # at 3x/4x density must show more than a handful of positions per 30 frames.
    keys = [actual[seq] for seq in presented]
    require(all(a != b for a, b in zip(keys, keys[1:])), 'held displayed content across submitted frames')
    for i in range(0, len(keys)-29, 30):
        require(len(set(keys[i:i+30])) >= 12, 'short cycle of repeated displayed contents')
    return {'workload': motion, 'timing': timing}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('recording', type=Path, help='physical record.py output')
    p.add_argument('--guest', required=True, type=Path)
    p.add_argument('--gpu', required=True, type=Path)
    p.add_argument('--trace-processor', default='trace_processor_shell')
    a = p.parse_args()
    result = physical(a.recording, a.guest, a.gpu, a.trace_processor)
    print(json.dumps(result, indent=2))
    return 0 if result['timing']['result'] == 'PASS physical timing' else 1


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, IndexError, TypeError, subprocess.SubprocessError) as exc:
        print(f'INCONCLUSIVE: {exc}', file=sys.stderr)
        sys.exit(2)
