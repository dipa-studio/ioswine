"""Check retained PC Yattee presenter frames and the same guest's ISWA recording."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import wave

import numpy as np

from verify_native import GL, LOAD, contacts, player_number, reference_chrome, require, transfer


def clock_audio(samples, rate):
    # 50 ms ~= 22 periods. Try an unknown startup offset in whole bins; skip
    # one bin at either edge of each transition (AAC/rate conversion/timing).
    width = round(rate / 20)
    bins = samples[:len(samples)//width*width].reshape(-1, width, samples.shape[1])
    power = (bins*bins).mean(axis=1)
    peaks = np.abs(bins).max(axis=1)
    loud = (power > .005**2).all(axis=1)
    quiet = (peaks < .001).all(axis=1)
    # Measure purity over the whole 400 ms interior (176 periods), not
    # independently in short bins which would also admit a nearby 441 Hz tone.
    wave440 = np.exp(2j*np.pi*440*np.arange(8*width)/rate)[:, None]
    for offset in range(len(bins) - 158):
        bursts = []
        for i in range(4):
            start = offset + 40*i
            on, off = slice(start+1, start+9), slice(start+11, start+39)
            if not (loud[on].all() and quiet[off].all()):
                break
            tone = bins[on].reshape(8*width, -1)
            fraction = 2*np.abs((tone*wave440).mean(axis=0))**2 / power[on].mean(axis=0)
            if fraction.min() <= .90:
                break
            bursts.append(dict(tone_frames=[on.start*width, on.stop*width],
                               min_rms=float(np.sqrt(power[on].min())),
                               min_fraction_440hz=float(fraction.min()),
                               quiet_frames=[off.start*width, off.stop*width],
                               quiet_peak=float(peaks[off].max())))
        if len(bursts) == 4:
            return bursts
    raise ValueError(f'no four 0.5 s 440 Hz / 1.5 s quiet cycles; {len(bins)} bins, '
                     f'{loud.sum()} above level, {quiet.sum()} quiet')


def audio(out, pid):
    log = (out/'audio.log').read_text()
    errors = []
    for idx, part in enumerate(re.split(r'^iswa_sink: accepted session=\d+\n', log, flags=re.M)[1:], 1):
        require(f'iswa_sink: peer session={idx} pid={pid}\niswa_sink: accepted session={idx}\n' in log,
                'ISWA peer does not match the Yattee guest PID')
        fmt = re.search(r'^iswa_sink: open rate=(\d+) ch=(\d+) fmt=(s16le|f32le) ', part, re.M)
        if not fmt or 'iswa_sink: first_pcm ' not in part:
            errors.append(f'session {idx}: no OPEN/first_pcm'); continue
        path = out/('audio.wav' if idx == 1 else f'audio-{idx}.wav')
        with wave.open(str(path), 'rb') as wav:
            channels, size, rate, frames = wav.getparams()[:4]
            require(8000 <= rate <= 192000 and 1 <= channels <= 8 and
                    (rate, channels) == tuple(map(int, fmt.groups()[:2])) and
                    size == 2 and 0 < frames <= rate*12, 'WAV disagrees with ISWA format or capture limit')
            raw = wav.readframes(frames)
        require(len(raw) == frames*channels*size, 'incomplete WAV')
        samples = np.frombuffer(raw, '<i2').reshape(-1, channels).astype(np.float64) / 32768
        try:
            windows = clock_audio(samples, rate)
        except ValueError as exc:
            errors.append(f'session {idx}: {exc}'); continue
        return dict(session=idx, peer_pid=pid, wav=path.name, rate=rate, channels=channels,
                    frames=frames, sha256=hashlib.sha256(path.read_bytes()).hexdigest(), bursts=windows)
    raise ValueError('; '.join(errors) or 'no guest ISWA connection/PCM')


def snapshot_sources(guest):
    # One uninterrupted ISWS session and no failed sends are required. The
    # snapshot log counts from 1 AFTER sending, hostpresent IDs start at 0.
    frames = {}
    load = draws = presents = chroma = 0
    fixture = loaded = y = False
    for line in guest.splitlines():
        if '[Yattee] loadfile -- ' in line:
            load += 1; fixture = LOAD in line
            draws = presents = chroma = 0; loaded = y = False
        elif '[Yattee] RECEIVED  event: file-loaded' in line:
            loaded = fixture
        elif '[Yattee] RECEIVED  event: end-file' in line:
            loaded = False
        elif line == GL+'glTexSubImage2D(0, 0, 640, 360)':
            y = True
        elif line == GL+'glTexSubImage2D(0, 0, 320, 180)':
            chroma += 1
        elif line == GL+'glDrawArrays(0x4, 0x6)' and loaded and y and chroma >= 2:
            draws += 1
            y = False; chroma = 0
        elif line.startswith(GL+'drawable-present ') and draws:
            presents += 1
        elif match := re.match(r'^\[snapshot\] frame (\d+) (\d+x\d+) windows=(\d+) rc=(-?\d+) ', line):
            count, geometry, windows, rc = match.groups()
            require(int(count) == len(frames)+1 and int(windows) > 0 and rc == '0',
                    'cannot associate a missing/failed snapshot send with its presenter ID')
            frames[len(frames)] = (load if loaded else 0, draws, presents, geometry)
    return frames


def picture(out, guest, reference):
    sources = snapshot_sources(guest)
    log = (out/'present.log').read_text()
    require(re.findall(r'^\[hostpresent\] client HELLO .*$', log, re.M) == [
        '[hostpresent] client HELLO 360x800 stride=1440 -> INFO 1440x3200 scale=4.00 session=1'],
        'wrong PC viewport, reconnect, or no presenter HELLO')
    shots = re.findall(r'^\[hostpresent\] shot wrote 360x800 -> (.+/capture-\d+\.png) session=1 frame_id=(\d+)$',
                       log, re.M)
    readings = []; last = 'no post-draw presenter frame'; seen = set()
    for recorded, number in shots:
        frame = int(number)
        if frame in seen: continue  # Multiple requests can see the same last frame.
        seen.add(frame)
        load, draws, presents, geometry = sources.get(frame, (0, 0, 0, ''))
        if not (load and draws and presents and geometry == '360x800'): continue
        path = out/Path(recorded).name
        raw = subprocess.check_output(['magick', '-regard-warnings', '-limit', 'width', '360', '-limit', 'height', '800',
            'png:'+str(path), '-format', '%w %h %[ioswine.present]\n', '-write', 'info:-', '-depth', '8', 'rgb:-'], timeout=5)
        header, _, pixels = raw.partition(b'\n')
        require(header == f'360 800 1:{frame}'.encode() and len(pixels) == 360*800*3,
                'presenter shot tag or size disagrees with log')
        try:
            digit, band = player_number(np.frombuffer(pixels, np.uint8).reshape(800, 360, 3), reference)
        except ValueError as exc:
            last = f'{path.name} frame {frame}: {exc}'; continue
        current = dict(image=path.name, frame=frame, load=load, draws=draws, presents=presents,
                       digits=f'{digit:02}', band=band, sha256=hashlib.sha256(path.read_bytes()).hexdigest())
        for prior in readings:
            if (prior['load'] == load and prior['frame'] < frame and prior['draws'] < draws and
                    prior['presents'] < presents and prior['digits'] < current['digits'] and prior['band'] != band):
                return [prior, current]
        readings.append(current)
    raise ValueError(f'no advancing in-player digits; shot IDs={sorted(seen)}, matched={readings}; {last}')


def verify(out, reference):
    pid, host_ns, private_ns = (out/'binding').read_text().split()
    require(int(pid) > 1 and host_ns != private_ns and all(re.fullmatch(r'net:\[\d+\]', ns)
            for ns in (host_ns, private_ns)), 'wrong guest or network binding')
    guest = (out/'guest.log').read_text(errors='replace')
    contacts(guest)
    transfer((out/'http.log').read_text(), (out/'clock.mp4').stat().st_size)
    require(LOAD in guest and GL+'gles-client: connected IWG1' in guest, 'no real mpv load/GLES connection')
    result = dict(guest=int(pid), network=private_ns); errors = []
    for key, check, args in [('frames', picture, (out, guest, reference_chrome(reference))),
                             ('audio', audio, (out, int(pid)))]:
        try:
            result[key] = check(*args)
        except (ValueError, OSError, subprocess.SubprocessError, wave.Error) as exc:
            errors.append(f'{key}: {exc}')
        else:
            print(f'{key}: verified', file=sys.stderr)
    require(not errors, '; '.join(errors))
    return result


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('out', type=Path); p.add_argument('reference', type=Path)
    a = p.parse_args()
    try:
        print(json.dumps(verify(a.out, a.reference), indent=2))
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(f'YATTEE PC A/V STOP: {exc}')
