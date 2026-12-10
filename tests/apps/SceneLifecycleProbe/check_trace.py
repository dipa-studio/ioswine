#!/usr/bin/env python3
"""Check the guest callbacks from the focus/Home/cold trial in README.md."""

import argparse
from collections import Counter
from pathlib import Path


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_trace(path):
    rows, counts = [], Counter()
    pid = None
    with path.open('rb') as log:
        for line in log:
            _, marker, suffix = line.partition(b'SceneLifecycleProbe: ')
            if not marker:
                continue
            fields = dict(token.split('=', 1) for token in suffix.decode('ascii').split())
            current = int(fields['pid'])
            require(current > 0 and pid in (None, current), f'{path}: expected one guest PID')
            pid = current
            if 'event' in fields:
                counts[fields['event']] += 1
                require(int(fields['seq']) == len(rows) + 1 and int(fields['count']) == counts[fields['event']],
                        f'{path}: discontinuous sequence/count at {fields}')
                rows.append(fields)
            else:
                index = int(fields['resultFor']) - 1
                require(0 <= index < len(rows) and 'result' not in rows[index], f'{path}: unmatched result {fields}')
                rows[index]['result'] = fields
    require(counts['processStart'] == 1 and rows[0]['event'] == 'processStart', f'{path}: missing/duplicate start')
    for row in rows:
        if row['op'] not in ('none', 'edit-memory'):
            require('result' in row, f"{path}: unfinished {row['event']} (seq={row['seq']})")
    return pid, rows


def lifecycle(rows):
    return [row['event'] for row in rows if row['event'] not in
            ('tap', 'stateRestorationActivityForScene', 'restoreInteractionState')]


def checkpoint(rows, event, expected, page):
    record, = [row for row in rows if row['event'] == event]
    result = record['result']
    require((result['outcome'], result['page']) == (expected, page), f'{event}: got {result}')


def check(warm, cold):
    first_pid, rows = read_trace(warm)
    taps = [i for i, row in enumerate(rows) if row['event'] == 'tap']
    require([rows[i]['page'] for i in taps] == ['B', 'C', 'A'], 'expected three real taps: B, C, A')
    require(all(rows[i]['activation'] == '0' for i in taps), 'a tap reported a scene other than foreground-active')
    first, second, third = taps
    boot = ['processStart', 'appDidFinishLaunching', 'willConnect', 'sceneWillEnterForeground', 'sceneDidBecomeActive']
    require(lifecycle(rows[:first]) == boot, f'fresh launch: {lifecycle(rows[:first])}')
    checkpoint(rows[:first], 'willConnect', 'file-missing', 'A')

    focus = lifecycle(rows[first + 1:second])
    require(focus in ([], ['sceneWillResignActive', 'sceneDidBecomeActive']), f'focus-only interval: {focus}')
    print(f'PID {first_pid}, focus-only interval: {focus}; no background callback')
    home = rows[second + 1:third]
    require(lifecycle(home) == ['sceneWillResignActive', 'sceneDidEnterBackground', 'sceneWillEnterForeground',
                                'sceneDidBecomeActive'], f'Home/return interval: {lifecycle(home)}')
    require(all(row['page'] == 'C' for row in home), 'page changed across Home/return')
    checkpoint(home, 'sceneDidEnterBackground', 'file-written', 'C')
    require('sceneDidEnterBackground' not in lifecycle(rows[third + 1:]), 'another save after the unsaved tap')
    print(f'PID {first_pid}, Home saved C; warm return kept C; last foreground tap changed memory to A')

    new_pid, reopened = read_trace(cold)
    require(new_pid != first_pid, 'cold log has the original guest PID')
    require(lifecycle(reopened) == boot and all(row['event'] != 'tap' for row in reopened),
            f'cold launch (capture through first active frame): {lifecycle(reopened)}')
    checkpoint(reopened, 'willConnect', 'file-restored', 'C')
    active = next(row for row in reopened if row['event'] == 'sceneDidBecomeActive')
    require(active['page'] == 'C', 'cold launch did not retain C at activation')
    restored = [row['result']['activity'] for row in reopened if row['event'] in ('willConnect', 'restoreInteractionState')]
    print(f'PID {new_pid}, cold launch restored file C. UIKit activity values delivered: {restored}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('warm', type=Path, help='fresh start through the three taps in the original PID')
    parser.add_argument('cold', type=Path, help='second launch in the same private home')
    args = parser.parse_args()
    try:
        check(args.warm, args.cold)
    except (ValueError, KeyError, OSError) as error:
        parser.exit(1, f'FAIL: {error}\n')
