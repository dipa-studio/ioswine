"""Report helper-side IWC1 queue waits; these are host intervals, not present times."""

import re
import sys
from pathlib import Path
from statistics import median


def summarize(log):
    identity = re.findall(r'^IWM1 device: (.+)$', log, re.M)
    negotiated = re.findall(r'^IWM2 AHB negotiated: guest=\d+ RGBA8 \d+x\d+ stride=\d+ buffers=([23])$', log, re.M)
    generations = set(re.findall(r'^IWC1 complete generation=(\d+) ', log, re.M))
    windows = [line for line in log.splitlines() if line.startswith('AHB_QUEUE ')]
    if not windows or len(identity) != 1 or len(generations) != 1 or len(negotiated) != 1:
        raise ValueError('need a queue profile, device identity and one confirmed IWC1 generation')
    credits = int(negotiated[0])-1
    rows = []
    extent = None
    for line in windows:
        m = re.fullmatch(r'AHB_QUEUE generation=(\d+) size=(\d+x\d+) renderer="(.*?)" reason=(?:window|drain|close) '
                         r'count=(\d+) units=us fields=frame,prev,path,read,entry,credit,record_submit,send,gpu_wait,interval,gap '
                         r'rows=(\S+) mean_credit_record_send_gpu=\d+,\d+,\d+,\d+(?: mean_interval_gap=\d+,\d+)?', line)
        if not m or m[1] not in generations or m[3] != identity[0] or extent not in (None, m[2]):
            raise ValueError('invalid queue window or mismatched renderer, extent or generation')
        extent = m[2]
        batch = m[5].split(';')
        if not 1 <= len(batch) == int(m[4]) <= 64:
            raise ValueError('invalid queue window length')
        for row in batch:
            frame, prev, path, read, entry, credit, record, send, gpu, interval, gap = row.split(',')
            if int(frame) != len(rows)+1 or int(prev) != max(0, int(frame)-credits) or path != 'M' or read != '0':
                raise ValueError('missing, reordered or non-display-only Metal frame')
            if (not rows) != (interval == gap == '-'):
                raise ValueError('missing interval or caller gap')
            rows.append([int(v) if v != '-' else None for v in (entry, credit, record, send, gpu, interval, gap)])
    # Frame 1 never waits for an earlier COMPLETE. A forcibly stopped helper may
    # not write its last partial window. Only summarize the IDs actually present.
    if len(rows) < 2:
        raise ValueError('need at least two successful submissions')
    print(f'Helper queue generation={next(iter(generations))} {extent}, credits={credits}, submitted IDs 2..{len(rows)} '
          '(first excluded; host ms, not displayed FPS)')
    for i, label in enumerate(('previous COMPLETE wait', 'record/submit/export', 'FRAME + native handle send',
                               'current Vulkan fence wait', 'entry-to-entry', 'previous GPU done to next entry'), 1):
        values = sorted(row[i] for row in rows[1:])
        p95 = values[(95*len(values)+99)//100-1]
        print(f'  {label}: mean={sum(values)/len(values)/1000:.3f} p50={median(values)/1000:.3f} p95={p95/1000:.3f}')


if __name__ == '__main__':
    try:
        summarize(Path(sys.argv[1]).read_text())
    except (IndexError, OSError, ValueError) as exc:
        sys.exit(f'AHB queue profile: {exc}')
