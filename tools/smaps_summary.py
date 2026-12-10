#!/usr/bin/env python3
"""Summarize Linux smaps by backing at the ioswine guest cache's address range.

Input is a captured /proc/PID/smaps, with an optional smaps_rollup from the
same PID. Output is TSV (KiB). Anonymous is a subset of RSS: a COW page can
still be listed under a dyld_shared_cache file. SwapPss is proportional swap
usage, not physical bytes allocated by zram.
"""
import argparse
from collections import Counter, defaultdict
from pathlib import Path
import re


FIELDS = ('Rss', 'Pss', 'Shared_Clean', 'Shared_Dirty', 'Private_Clean',
          'Private_Dirty', 'Anonymous', 'Swap', 'SwapPss')
HEADER = re.compile(r'^([0-9a-f]+)-([0-9a-f]+) (\S+) \S+ \S+ \d+\s*(.*)$')


def category(addr, name):
    # 23G90's secondary header/original views have kernel-chosen addresses;
    # the live DSC is fixed between the shared region base and the loader's
    # application/plugin address space.
    in_cache = 0x180000000 <= addr < 0x180000000 + 0x142544000
    if 'dyld_shared_cache_arm64e' in name:
        if not in_cache:
            return 'DSC original view'
        if '.dylddata' in name:
            return 'DSC data'
        return 'DSC text, linkedit, other'
    if not name or name.startswith(('[anon:', '[heap]', '[stack')):
        if in_cache:
            return 'DSC anonymous replacement'
        return 'anonymous / stack / heap'
    if any(s in name for s in ('/dev/kgsl', 'dmabuf', 'memfd:', '/dev/ashmem', '[anon_shmem:')):
        return 'GPU / shared buffer'
    if '.app/' in name or name.endswith(('/WebKitHelper', '/usr/libexec/trustd')):
        return 'guest executable / bundle files'
    return 'other file / special'


def summarize(lines):
    rows = defaultdict(Counter)
    key = None
    for line in lines:
        header = HEADER.match(line)
        if header:
            lo, _, _, name = header.groups()
            key = category(int(lo, 16), name.strip())
        elif key:
            field, _, value = line.partition(':')
            if field in FIELDS:
                rows[key][field] += int(value.split()[0])
    return rows


def report(smaps, rollup=None):
    with smaps.open() as f:
        rows = summarize(f)
    if not rows:
        raise ValueError(f'no mappings in {smaps}')
    total = sum(rows.values(), Counter())
    if rollup:
        with rollup.open() as f:
            roll = sum(summarize(f).values(), Counter())
        if not roll:
            raise ValueError(f'no rollup in {rollup}')
        rows['kernel rollup (separate read)'] = roll
    print('\t'.join(('category (KiB)', *FIELDS)))
    for name in (*sorted(rows), 'smaps total'):
        row = total if name == 'smaps total' else rows[name]
        print('\t'.join((name, *(str(row[k]) for k in FIELDS))))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('smaps', type=Path)
    parser.add_argument('rollup', type=Path, nargs='?')
    args = parser.parse_args()
    report(args.smaps, args.rollup)
