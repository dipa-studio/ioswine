"""Require both private ImageReader motion and fixture PCM from the granted guest PID."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

import numpy as np

from verify_native import require, verify
from verify_pc_av import clock_audio


def native_audio(out, sock, pid, uid):
    log = (out/'audio.log').read_text()
    require(log.splitlines()[:1] == ['listening '+sock] and 'rejected peer' not in log and
            'invalid ISWA session' not in log, 'wrong private ISWA endpoint or rejected session')
    peers = re.findall(r'^peer session=(\d+) pid=(\d+) uid=(\d+)$',log,re.M)
    require(0 < len(peers) <= 4 and all(tuple(map(int, row)) == (i,pid,uid) for i,row in enumerate(peers,1)),
            'missing or wrong ISWA peer PID/UID')
    errors = []
    for session in range(1,len(peers)+1):
        opened = re.findall(rf'^open session={session} rate=(\d+) channels=(\d+) format=(\d+)$',log,re.M)
        if not opened: continue
        require(len(opened)==1, 'duplicate ISWA OPEN')
        rate, channels, fmt = map(int,opened[0]); path = out/f'audio-{session}.pcm'
        require(8000<=rate<=192000 and 1<=channels<=8 and fmt in (1,2), 'wrong ISWA format')
        dtype = np.dtype('<i2' if fmt==1 else '<f4'); size = path.stat().st_size
        stride = channels*dtype.itemsize
        require(size<=min(12*1024*1024,12*rate*stride) and size%stride==0, 'wrong ISWA PCM length')
        if size < rate*stride*7:
            errors.append(f'session {session}: short PCM'); continue
        raw = path.read_bytes(); samples = np.frombuffer(raw,dtype).reshape(-1,channels).astype(np.float64)
        if fmt==1: samples /= 32768
        require(np.isfinite(samples).all(), 'non-finite ISWA samples')
        try:
            bursts = clock_audio(samples,rate)
        except ValueError as exc:
            errors.append(f'session {session}: {exc}'); continue
        return dict(session=session, peer_pid=pid, peer_uid=uid, pcm=path.name, format='s16le' if fmt==1 else 'f32le',
                    rate=rate, channels=channels, frames=len(samples), sha256=hashlib.sha256(raw).hexdigest(),bursts=bursts)
    raise ValueError('; '.join(errors) or 'no ISWA OPEN/PCM')


def verify_av(out, run, reference):
    result = verify(out,run,reference,'av')
    sock = f'/data/local/tmp/ioswine/tabbar-yattee-{run}/clock.iswa'
    result['audio'] = native_audio(out,sock,result['guest'],2000)
    result['mode'] = 'private-av'
    return result


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('out',type=Path); p.add_argument('run'); p.add_argument('reference',type=Path)
    a = p.parse_args()
    try:
        print(json.dumps(verify_av(a.out,a.run,a.reference),indent=2))
    except (OSError,ValueError,subprocess.SubprocessError) as e:
        sys.exit(f'PRIVATE A/V STOP: {e}')
