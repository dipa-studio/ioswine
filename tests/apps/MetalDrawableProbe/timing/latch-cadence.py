"""Report sampled helper frame-ID progress per compositor latch interval (not panel FPS)."""
import argparse
import csv
import re
import sys
from collections import defaultdict
from pathlib import Path

COMPLETE = re.compile(r'IWC1 complete generation=(\d+) frame=(\d+) released=(\d+) '
                      r'latch_ns=(-?\d+) present_fence=(?:true|false)')
QUEUE = re.compile(r'AHB_QUEUE generation=(\d+) .* count=(\d+) units=us fields=(\S+) rows=(\S+) mean_.*')
FIELDS = 'frame,prev,path,read,entry,credit,record_submit,send,gpu_wait,interval,gap'


def report(lines, queue_csv=None):
    samples = defaultdict(dict)
    writer = csv.writer(queue_csv) if queue_csv else None
    if writer:
        writer.writerow(['generation', *FIELDS.split(',')])
    for line in lines:
        line = line.rstrip('\n')
        if line.startswith('IWC1 complete '):
            match = COMPLETE.fullmatch(line)
            if not match:
                raise ValueError(f'incomplete latch record: {line}')
            generation, frame, released, latch = map(int, match.groups())
            if not frame:  # DRAIN detaches the layer; never count a frame for it.
                continue
            if not generation or released >= frame or latch <= 0 or frame in samples[generation]:
                raise ValueError(f'invalid or duplicate completion: {line}')
            samples[generation][frame] = latch
        elif writer and line.startswith('AHB_QUEUE '):
            match = QUEUE.fullmatch(line)
            if not match or match[3] != FIELDS:
                raise ValueError('incomplete or unknown AHB_QUEUE window')
            rows = match[4].split(';')
            if len(rows) != int(match[2]) or not 1 <= len(rows) <= 64:
                raise ValueError('invalid AHB_QUEUE row count')
            for row in rows:
                fields = row.split(',')
                if len(fields) != len(FIELDS.split(',')):
                    raise ValueError('invalid AHB_QUEUE row')
                writer.writerow([match[1], *fields])
    if not samples:
        raise ValueError('no ordinary IWC1 latch samples')
    print('generation,from_frame,to_frame,elapsed_ms,ms_per_frame_id,frame_ids_per_second')
    for generation, frames in samples.items():
        # Two credits allow callbacks to be received out of submission order.
        ordered = sorted(frames.items())
        for (first, start), (last, end) in zip(ordered, ordered[1:]):
            if end <= start:
                raise ValueError(f'non-increasing latch time in generation {generation}: {first}..{last}')
            ms = (end - start) / 1e6
            delta = last - first
            print(f'{generation},{first},{last},{ms:.3f},{ms/delta:.3f},{1000*delta/ms:.2f}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--queue-csv', type=argparse.FileType('x'), help='write available AHB_QUEUE rows (times in us)')
    args = parser.parse_args()
    try:
        with args.log.open(errors='replace') as source:
            report(source, args.queue_csv)
    except (OSError, ValueError) as exc:
        sys.exit(f'INCONCLUSIVE: {exc}')
