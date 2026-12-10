"""Enter Browsing in an already running PC private-host session, checking the real screen before each tap."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import time

from pixels import dice, offset, read, reference


def matches(view, ref):
    return dice(view.ink[:270], ref.ink[:270]) > .83


def prepare(stage, run, pid, evidence):
    if (not re.fullmatch('[0-9a-f]{16}', run) or stage.name != 'scroll-'+run or stage.resolve() != stage or
            stat.S_IMODE(stage.stat().st_mode) != 0o700 or stage.stat().st_uid != os.geteuid() or
            (stage/'owner').read_text().strip() not in (f'{run} private 60', f'{run} private 600')):
        raise ValueError('not the owned private test stage')
    fifo = stage/'hostpresent.ctl'
    log = (stage/'present.log').read_text().splitlines()
    with (stage/'guest.log').open(errors='replace') as guest:
        ready = any(line.startswith(f'IWSCROLL/{run}/ready/{pid}/private/') for line in guest)
    if (not log or not log[0].startswith(f'[hostpresent] listening on @ioswine-scroll-{run} ctl={fifo} ') or
            log.count(f'[classic-scroll] accepted single guest pid={pid}') != 1 or not ready or (stage/'granted-once').exists()):
        raise ValueError('missing the isolated guest/peer or the run is already armed')
    home = evidence/'071-yattee/presenter/home.png'
    settings = evidence/'071-yattee/after-release/settings.png'
    if (hashlib.sha256(home.read_bytes()).hexdigest() != 'dc5b341139af3c061277f8f7dca85ffe71a143d7108932f7177c20553ee3f243' or
            hashlib.sha256(settings.read_bytes()).hexdigest() != '302a60f4a798d31a8a87b1e06a3441ace05016285f34cade429dbb6586240c86'):
        raise ValueError('unexpected Home/Settings reference')
    home, settings = read(home), read(settings)
    browsing = reference(evidence/'071-yattee/pc-after/shot-2.png')
    # These taps were recorded at this exact hostpresent window geometry.
    if not re.search(r'client HELLO \d+x\d+ stride=\d+ -> INFO 1440x3200 scale=[\d.]+ session=1$', '\n'.join(log), re.M):
        raise ValueError('unmeasured presenter geometry')
    out = stage/'setup'
    out.mkdir(mode=0o700)
    path = out/'current.png'
    fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    try:
        if not stat.S_ISFIFO(os.fstat(fd).st_mode):
            raise ValueError('not a control FIFO')
        sent = set()
        deadline = time.monotonic()+40
        while time.monotonic() < deadline:
            os.kill(pid, 0)
            path.unlink(missing_ok=True)
            os.write(fd, f'shot {path}\n'.encode())
            until = min(deadline, time.monotonic()+3)
            while not path.exists() and time.monotonic() < until:
                time.sleep(.02)
            if not path.exists():
                raise ValueError('no app-owned frame')
            view = read(path)
            if view.session != 1:
                raise ValueError('reconnected during setup')
            if matches(view, browsing) and abs(offset(browsing, view)) <= 1:
                path.rename(out/'browsing.png')
                print(f'Browsing confirmed on private frame {view.session}:{view.frame}; setup taps={len(sent)}')
                return
            if matches(view, settings) and 'settings' not in sent:
                sent.add('settings')
                path.rename(out/'settings.png')
                os.write(fd, b'tap 1228 572\n')
            elif matches(view, home) and not sent:
                sent.add('home')
                path.rename(out/'home.png')
                os.write(fd, b'tap 164 124\n')
            time.sleep(.3)
        raise ValueError('did not reach confirmed Browsing before deadline')
    finally:
        os.close(fd)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('run')
    p.add_argument('pid', type=int)
    p.add_argument('evidence', type=Path, help='ioswine/build with preserved 071 captures')
    a = p.parse_args()
    try:
        if a.pid <= 1:
            raise ValueError('missing guest PID')
        prepare(Path('/data/local/tmp/ioswine') / ('scroll-'+a.run), a.run, a.pid, a.evidence)
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'SETUP STOP: {exc}')
