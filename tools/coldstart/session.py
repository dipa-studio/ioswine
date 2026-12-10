#!/usr/bin/env python3
"""Cold-start session driver for zeus. No screen input (protocol rule 00): apps are
launched with the Surface automation API LAUNCH broadcast and stopped with the
Surface session helper (--session-stop), the same paths as the Launch/Stop buttons.
Run under the phone lock, inside one <= 280 s hold (tools/coldstart/phone-session.sh):
  python3 tools/coldstart/session.py OUT BUNDLE[,BUNDLE...] [--secs N] [--shots 3000] [--deadline EPOCH]
BUNDLE is the staged .app name (Aidoku.app, RedditApp.app, ...). Logged-in apps are
only observed: screenshots, run logs and per-thread CPU.
"""
import argparse, os, re, subprocess, sys, time
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ENV = dict(os.environ, DEV_PREFER_TAILSCALE='1')
RDIR = '/data/local/tmp/ioswine/.cs'


def dev(*a, timeout=120):
    r = subprocess.run(['bash', str(REPO / 'tools/dev.sh'), *a], capture_output=True, text=True, env=ENV,
                       cwd=REPO, timeout=timeout)
    return r.stdout + r.stderr


def cs(*a, timeout=120):
    return dev('root', 'sh /data/local/tmp/ioswine/.cs.sh ' + ' '.join(a), timeout=timeout)


def guest_running():
    return any(re.fullmatch(r'\d+( \d+)*', l.strip()) for l in cs('guest').splitlines())


def run_one(bundle, out, secs, shots):
    out.mkdir(parents=True, exist_ok=True)
    if guest_running():
        print('guest still running; abort', flush=True)
        return False
    remote = f'{RDIR}/{out.name}'
    try:
        cs('launch', bundle, remote, str(secs), *[str(s) for s in shots], timeout=secs + 60)
    except subprocess.TimeoutExpired:
        print('launch sampling timed out; stopping', flush=True)
    stopped = 'stopped' in cs('stop', timeout=40)
    latest = cs('latest').strip().split()[0]
    dev('pull', f'/data/local/tmp/ioswine/runs/{latest}', str(out / latest))
    for f in ['tap.txt', 'offsets.txt', 'cpu.txt', 'status.txt'] + [f'shot-{s}.png' for s in shots]:
        dev('pull', f'{remote}/{f}', str(out / f))
    end = next((l for l in (out / 'status.txt').read_text(errors='replace').splitlines() if l.startswith('end ')), '') \
        if (out / 'status.txt').exists() else ''
    print(f'{bundle}: stopped={stopped} log={latest} {end[:200]}', flush=True)
    if 'state=running' not in end:
        raise LaunchBroken(f'{bundle} did not reach a running guest: {end[:300]}')
    return stopped


class LaunchBroken(Exception):
    pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('bundles')
    ap.add_argument('--secs', type=int, default=10)
    ap.add_argument('--shots', default='')
    ap.add_argument('--reps', type=int, default=1)
    ap.add_argument('--deadline', type=float, default=0, help='epoch s; start no app after deadline-45')
    a = ap.parse_args()
    shots = [int(s) for s in a.shots.split(',') if s]
    out = Path(a.out)
    dev('push', str(REPO / 'tools/coldstart/cs.sh'), '.cs.sh')
    cs('timing-on')
    try:
        for rep in range(a.reps):
            for bundle in a.bundles.split(','):
                if a.deadline and time.time() > a.deadline - (a.secs + 35):
                    print('deadline: skipping', bundle, flush=True)
                    continue
                slug = re.sub(r'[^A-Za-z0-9]', '', bundle.removesuffix('.app')).lower()
                try:
                    ok = run_one(bundle, out / f'{slug}-{rep}', a.secs, shots)
                except LaunchBroken as e:
                    # Never leave a candidate the user could launch into a failure:
                    # stop here; the hold's teardown restores the base at once.
                    print('BROKEN CANDIDATE:', e, flush=True)
                    cs('stop', timeout=40)
                    return 3
                except Exception as e:  # never leave a guest running
                    print('ERROR', bundle, rep, repr(e), flush=True)
                    ok = False
                    cs('stop', timeout=40)
                if not ok:
                    print('FAILED', bundle, rep, flush=True)
                time.sleep(1)
    finally:
        cs('timing-off')
    return 0


if __name__ == '__main__':
    sys.exit(main())
