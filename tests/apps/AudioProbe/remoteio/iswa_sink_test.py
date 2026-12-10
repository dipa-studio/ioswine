"""Offline ISWA controls. Run with the generated VideoProbe clock.mp4 as argv[1]."""

from contextlib import contextmanager
import math
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import wave

import iswa_sink as wire


@contextmanager
def sink(directory, *args, stream=False):
    # A short, unique abstract socket also works in deep Linux worktrees.
    log_path = directory / "audio.log"
    cmd = [sys.executable, "-B", str(Path(wire.__file__).resolve()), "--sock", "@iswa-" + directory.name,
           "--timeout", "3", "--wav", "audio.wav", *args]
    if stream:
        cmd.append("--stream")
    with log_path.open("w") as log, subprocess.Popen(cmd, cwd=directory, stdout=subprocess.PIPE,
                                                     stderr=log, text=True) as proc:
        try:
            assert "listening" in proc.stdout.readline()
            yield proc
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait(timeout=5)


def open_session(directory, rate, ch, fmt, stream=False):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM if stream else socket.SOCK_SEQPACKET)
    sock.settimeout(3)
    sock.connect("\0iswa-" + directory.name)
    sock.sendall(wire.pack_msg(wire.MSG_OPEN, 1, struct.pack("<7I", rate, ch, fmt, 0, 0, 1, 0)))
    assert wire.recv_msg(sock, stream)[2:5] == (wire.MSG_READY, 0, 1)
    return sock


def send_pcm(sock, raw, frame_size, stream=False):
    frames = 0
    stride = 512 * frame_size
    for seq, pos in enumerate(range(0, len(raw), stride), 2):
        chunk = raw[pos:pos + stride]
        count = len(chunk) // frame_size
        frames += count
        sock.sendall(wire.pack_msg(wire.MSG_PCM, seq, struct.pack("<IIQ", count, 0, 0) + chunk, 1))
        msg = wire.recv_msg(sock, stream)
        assert msg[2:5] == (wire.MSG_ACK, 0, seq)
        assert struct.unpack_from("<QQ", msg[-1], 20) == (frames, frames)


def wav_frames(path):
    with wave.open(str(path), "rb") as wav:
        return wav.getparams()[:4]


def test_clock(directory, clip):
    rate = 48000
    pcm = subprocess.check_output(["ffmpeg", "-nostdin", "-v", "error", "-i", clip,
                                   "-map", "0:a:0", "-c:a", "pcm_f32le", "-f", "f32le", "-"])
    assert len(pcm) == 8 * rate * 4
    with sink(directory, "--clock-windows") as proc:
        with open_session(directory, rate, 1, wire.FMT_F32LE) as sock:
            assert "accepted session=1" in proc.stdout.readline()
            assert "open rate=48000 ch=1 fmt=f32le" in proc.stdout.readline()
            assert not (directory / "audio.wav").exists()
            # First packet and a valid one-packet WAV while the peer is still open.
            send_pcm(sock, pcm[:2048], 4)
            assert "first_pcm seq=2 frames=512 bytes=2048" in proc.stdout.readline()
            assert wav_frames(directory / "audio.wav") == (1, 2, rate, 512)
            with wave.open(str(directory / "audio.wav"), "rb") as wav:
                original = struct.unpack_from("<512f", pcm)
                written = struct.unpack("<512h", wav.readframes(512))
                assert all(abs(v - sample / 32767) < 1 / 32767 for v, sample in zip(original, written))
            # Continue this session using unacked writes and a STATUS barrier.
            raw = pcm[2048:] + bytes(5 * rate * 4)
            windows = []
            window_bytes = rate // 4 * 4  # 250 ms, mono F32
            for seq, pos in enumerate(range(0, len(raw), 8192), 3):
                chunk = raw[pos:pos + 8192]
                sock.sendall(wire.pack_msg(wire.MSG_PCM, seq, struct.pack("<IIQ", len(chunk) // 4, 0, 0) + chunk))
                full_windows = min((2048 + pos + len(chunk)) // window_bytes, 48)
                while len(windows) < full_windows:
                    line = proc.stdout.readline()
                    assert "iswa_sink: window " in line, line
                    fields = dict(item.split("=") for item in line.split()[2:])
                    assert int(fields["start_frame"]) == len(windows) * (rate // 4)
                    windows.append({key: float(value) for key, value in fields.items()})
            sock.sendall(wire.pack_msg(wire.MSG_STATUS, seq + 1, b""))
            ack = wire.recv_msg(sock, False)
            assert struct.unpack_from("<QQ", ack[-1], 20) == (13 * rate, 13 * rate)
            assert wav_frames(directory / "audio.wav") == (1, 2, rate, 12 * rate)
            assert len(windows) == 48
            for i in range(0, 32, 8):
                assert .08 < windows[i]["rms"] < .096 and windows[i]["power_fraction_440hz"] > .95
                assert windows[i + 4]["peak"] < .001
            print("clock.mp4 offline, 48 kHz mono: burst RMS", [w["rms"] for w in windows[:32:8]],
                  "quiet peaks", [w["peak"] for w in windows[4:32:8]])
            assert "capture limit" in proc.stdout.readline()
            assert proc.poll() is None
            # No CLOSE; EOF also terminates the report and keeps the prefix valid.
        assert proc.wait(timeout=5) == 0
        assert "end=eof received_frames=624000 captured_frames=576000" in proc.stdout.read()


def test_controls(directory):
    rate = 8000
    samples = [round(4096 * math.sin(2 * math.pi * 880 * i / rate)) for i in range(rate // 4)]
    stereo = struct.pack("<4000h", *(v for sample in samples for v in (sample, sample)))
    with sink(directory, "--clock-windows", "--sessions", "2", stream=True) as proc:
        with open_session(directory, rate, 2, wire.FMT_S16LE, stream=True) as sock:
            send_pcm(sock, stereo, 4, stream=True)
            sock.sendall(wire.pack_msg(wire.MSG_CLOSE, 6, b""))
            assert wire.recv_msg(sock, True)[2] == wire.MSG_ACK
        with open_session(directory, rate, 2, wire.FMT_S16LE, stream=True) as sock:
            send_pcm(sock, bytes(len(stereo)), 4, stream=True)
            assert wav_frames(directory / "audio-2.wav") == (2, 2, rate, 2000)
        assert proc.wait(timeout=5) == 0
        out = proc.stdout.read()
        assert "end=close received_frames=2000" in out and "accepted session=2" in out
        assert "rms=0.088" in out and out.count("power_fraction_440hz=0.0000") == 2
        assert "rms=0.000000 peak=0.000000" in out and "PASS" not in out
    with sink(directory, "--clock-windows") as proc:
        with open_session(directory, rate, 2, wire.FMT_S16LE):
            pass
        assert proc.wait(timeout=5) != 0
        out = proc.stdout.read()
        assert "end=eof received_frames=0" in out and "first_pcm" not in out
    with sink(directory, "--expect-freq", "880", "--min-frames", "2000") as proc:
        with open_session(directory, rate, 2, wire.FMT_S16LE) as sock:
            send_pcm(sock, stereo, 4)
        assert proc.wait(timeout=5) == 0 and "PASS total_frames=2000" in proc.stdout.read()
    with sink(directory, "--clock-windows") as proc:
        with open_session(directory, rate, 2, wire.FMT_S16LE) as sock:
            # Header advertises two stereo S16 frames; only one is present.
            sock.sendall(wire.pack_msg(wire.MSG_PCM, 2, struct.pack("<IIQ", 2, 0, 0) + bytes(4)))
        assert proc.wait(timeout=5) != 0 and "first_pcm" not in proc.stdout.read()
        assert "bad PCM frames=2 bytes=4" in (directory / "audio.log").read_text()


if __name__ == "__main__":
    build = Path("build").resolve()
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as temp:
        test_clock(Path(temp), sys.argv[1])
        test_controls(Path(temp))
    print("ISWA live capture: AAC bursts/quiet, open-only, EOF/CLOSE, cap, off-tone and legacy probe OK")
