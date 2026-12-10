"""Offline controls: real AAC through the sink, decoded fixture glyphs, archived PC shots. No guest."""
import argparse
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

import numpy as np

from generate import generate
from verify_native import REFERENCE, clock_number, contacts, player_number, raster, reference_chrome, transfer
from verify_pc_av import audio, clock_audio, snapshot_sources

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent/'AudioProbe/remoteio'))
import iswa_sink as wire
from iswa_sink_test import open_session, send_pcm


def reject(check, why):
    try:
        check()
    except ValueError as exc:
        assert why in str(exc), exc
    else:
        raise AssertionError('false pass: '+why)


def test_audio(out, clip):
    rate = 48000
    raw = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin', '-threads', '1', '-i', clip,
        '-map', '0:a:0', '-c:a', 'pcm_s16le', '-f', 's16le', '-'], timeout=15)
    mono = np.frombuffer(raw, '<i2'); assert len(mono) == 8*rate
    # Real PCM, unaligned start, normal stereo upmix, lower gain.
    stereo = np.repeat((mono//3)[:, None], 2, axis=1)
    startup = 2173
    addr = '@iswa-'+out.name
    pid = os.getpid()
    def sink(peer):
        return [sys.executable, '-Bu', wire.__file__, '--sock', addr, '--timeout', '6',
                '--sessions', '1', '--clock-windows', '--peer-pid', str(peer), '--wav', str(out/'audio.wav')]
    with subprocess.Popen(sink(pid), stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        first = proc.stdout.readline(); assert b'listening' in first
        with open_session(out, rate, 2, wire.FMT_S16LE) as sock:
            send_pcm(sock, bytes(startup*4) + stereo.astype('<i2').tobytes(), 4)
        rest, _ = proc.communicate(timeout=6); assert proc.returncode == 0, rest
        (out/'audio.log').write_bytes(first+rest)
    proof = audio(out, pid)
    assert len(proof['bursts']) == 4 and proof['frames'] == 8*rate+startup
    assert proof['bursts'][0]['min_fraction_440hz'] > .95
    reject(lambda: audio(out, pid+1), 'peer does not match')
    with subprocess.Popen(sink(pid+1), stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
        assert b'listening' in proc.stdout.readline()
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as peer:
            peer.connect('\0'+addr[1:]); assert not peer.recv(1)
        text, _ = proc.communicate(timeout=6)
        assert proc.returncode == 1 and b'unexpected ISWA peer' in text and b'accepted' not in text

    samples = mono.astype(np.float64)[:, None] / 32768
    t = np.arange(len(mono))/rate
    for wrong in (np.zeros_like(samples), .1*np.sin(2*np.pi*440*t)[:, None],
                  (.1*np.sin(2*np.pi*880*t)*(t%2 < .5))[:, None],
                  (.1*np.sin(2*np.pi*441*t)*(t%2 < .5))[:, None],
                  (.1*np.sin(2*np.pi*440*t)*(t%2 < 1.0))[:, None],
                  np.concatenate((samples[:2*rate], samples[3*rate:], samples[-rate:])),
                  np.column_stack((samples[:, 0], np.ones(len(mono))*.05)), samples[:6*rate]):
        reject(lambda: clock_audio(wrong, rate), 'no four')
    print('PCM: four 440 Hz / quiet cycles via authenticated live ISWA; wrong peer, silence, continuous/wrong tone, '
          'wrong duration/spacing, noisy other channel and incomplete clip rejected.')


def test_frames(clip, reference):
    # Feed only the decoded fixture rectangle to the glyph reader; never paste
    # a fixture frame onto an app screenshot or produce a mock presenter PNG.
    raw = subprocess.check_output(['ffmpeg', '-v', 'error', '-nostdin', '-threads', '1', '-i', clip,
        '-map', '0:v:0', '-vf', 'scale=360:203', '-pix_fmt', 'rgb24', '-threads', '1', '-f', 'rawvideo', '-'], timeout=15)
    frames = np.frombuffer(raw, np.uint8).reshape(96, 203, 360, 3)
    for i, frame in enumerate(frames):
        assert clock_number(frame) == (i, i%24 < 6)
    feed = reference.parent
    guest = (feed/'guest.log').read_text(errors='replace'); sources = snapshot_sources(guest)
    contacts(guest)
    http = (feed.parent/'http.log').read_text(); transfer(http, 45730)
    assert sources[57] == (0, 0, 0, '720x1600') and sources[58][0] == 2 and sources[58][1] > 0
    mask = reference_chrome(reference)
    for shot in sorted(feed.glob('clock-?.png')):
        assert subprocess.check_output(['magick','identify','-format','%[ioswine.present]',shot]) == b'1:57'
        reject(lambda: player_number(raster(shot, reference=True), mask), 'missing dark-blue clock field')
    assert (feed.parent/'audio.log').read_text().count('\n') == 1
    reject(lambda: audio(feed.parent, os.getpid()), 'no guest ISWA connection')
    print('Video: actual fixture digits 00..95 decoded; archived fetch/draw run, all three identical presenter '
          'IDs (1:57 before load) and black player pixels rejected. No guest playback asserted.')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__); p.add_argument('evidence_build', type=Path); args = p.parse_args()
    build = HERE.parents[2]/'build'; build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as temp:
        out = Path(temp); clip = out/'clock.mp4'; generate(clip)
        test_audio(out, clip)
        test_frames(clip, args.evidence_build/REFERENCE)
