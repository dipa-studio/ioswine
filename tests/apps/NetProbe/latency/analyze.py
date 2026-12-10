"""Summarize bounded TCP echoes. Incomplete ABBA results retain counts but cannot pass."""
import argparse
import json
import math
from pathlib import Path

LEGS = ('1-native', '2-guest', '3-guest', '4-native')


def read_leg(path, build, expected, preflight=False):
    fields = [line.split()[1:] for line in path.read_text(errors='replace').splitlines() if line.startswith('IWRT ')]
    if not fields or len(fields[0]) != 8 or fields[0][:2] != ['begin', build]:
        raise ValueError('missing or wrong client identity')
    header = fields[0][2:]
    if header[-3:] != ['16', '256', '10000000'] or (expected and header != expected):
        raise ValueError('address/port/run tag/workload mismatch')
    if len(fields) < 3 or fields[-2][:1] != ['end'] or len(fields[-2]) != 5 or fields[-1][:1] != ['process'] or len(fields[-1]) != 2:
        raise ValueError('missing completion record')
    _, status, warmed, count, error = fields[-2]
    samples = []
    for row in fields[1:-2]:
        if len(row) != 3 or row[:2] != ['sample', str(len(samples))] or int(row[2]) < 0:
            raise ValueError('invalid, missing or duplicate sequence')
        samples.append(int(row[2]))
    if int(count) != len(samples) or len(samples) > 256 or not 0 <= int(warmed) <= 16:
        raise ValueError('invalid completed counts')
    rc = int(fields[-1][1])
    ok = status == 'ok' and error == '0' and rc == 0 and (int(warmed), len(samples)) == ((1, 0) if preflight else (16, 256))
    return header, samples, dict(status=status, process_rc=rc, errno=int(error), warmups=int(warmed),
                                 completed=len(samples), timeouts=int(status == 'timeout' or rc == 124), valid=ok)


def distribution(values):
    s = sorted(values)
    if not s:
        return {'count': 0}
    return {'count': len(s), **{f'p{q}_ms': s[math.ceil(q*len(s)/100)-1]/1e6 for q in (50,95,99)},
            'max_ms': s[-1]/1e6, 'over_100ms': sum(n >= 100_000_000 for n in s)}


def summarize(folder, host_control=False):
    arms = {'native': [], 'guest': []}
    legs = {}
    header = None
    passed = True
    for name in ('preflight', *LEGS):
        arm = 'guest' if name.endswith('guest') else 'native'
        build = 'host-elf' if host_control else ('guest-macho' if arm == 'guest' else 'android-elf')
        path = folder / (name+'.log')
        try:
            header, samples, leg = read_leg(path, build, header, name=='preflight')
        except (OSError, ValueError) as e:
            lines = path.read_text(errors='replace').splitlines() if path.exists() else []
            leg = {'valid': False, 'reason': str(e), 'timeouts': int('IWRT process 124' in lines)}
            samples = []
        if name != 'preflight':
            arms[arm].extend(samples)
            leg.update(distribution(samples))
        legs[name] = leg
        passed &= leg['valid']
    stats = {arm: distribution(s) for arm,s in arms.items()}
    for arm in arms:
        stats[arm]['timeouts'] = sum(legs[name]['timeouts'] for name in LEGS if name.endswith(arm))
    out = {'scope': 'host-control' if host_control else 'same-phone-tcp-echo', 'order': 'ABBA',
           'endpoint_and_run': header[:3] if header else None, 'bytes': 16, 'target_period_ms': 10, 'stats': stats, 'legs': legs,
           'complete': passed}
    if passed:
        added = {f'p{q}_ms': stats['guest'][f'p{q}_ms'] - stats['native'][f'p{q}_ms'] for q in (50,95)}
        out['added'] = added
        out['within_3ms_at_p50_and_p95'] = max(added.values()) <= 3
        threshold = sorted(arms['native'])[(len(arms['native'])-1)//2] + 100_000_000
        out['at_least_100ms_above_native_p50'] = {k:sum(v >= threshold for v in s) for k,s in arms.items()}
        out['observed_target_met'] = out['within_3ms_at_p50_and_p95'] and out['at_least_100ms_above_native_p50']['guest'] == 0
    return out


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    args = parser.parse_args()
    report = summarize(args.folder)
    print(json.dumps(report, indent=2))
    raise SystemExit(0 if report['complete'] else 1)
