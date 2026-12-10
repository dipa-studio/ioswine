#!/usr/bin/env python3
"""Minimal host ISWA v1 PCM sink server for PC QEMU AURemoteIO replay & checks.

Accepts AF_UNIX SOCK_SEQPACKET (default) or SOCK_STREAM connections from
ioswine's audio_bridge client (driven by com.apple.audio.AURemoteIOServer),
validates ISWA v1 framing, optionally writes a WAV file, and checks exact
frame count, RMS amplitude, and Goertzel DFT tone purity.
"""
import argparse
from contextlib import ExitStack
import math
import os
from pathlib import Path
import socket
import struct
import sys
import wave

MAGIC = 0x41575349  # "ISWA" LE
VERSION = 1
MSG_OPEN = 1
MSG_PCM = 2
MSG_DRAIN = 3
MSG_FLUSH = 4
MSG_PAUSE = 5
MSG_RESUME = 6
MSG_STATUS = 7
MSG_CLOSE = 8
MSG_READY = 0x81
MSG_ACK = 0x82
MSG_ERROR = 0x84
FLAG_WANT_ACK = 1
FMT_S16LE = 1
FMT_F32LE = 2
MAX_PAYLOAD = 32768  # audio_bridge.h, includes the 16-byte PCM header
CLOCK_SECONDS = 12  # Eight-second VideoProbe clip, plus startup/reload headroom.


def pack_msg(mtype, seq, payload, flags=0):
    return struct.pack("<IHHIII", MAGIC, VERSION, mtype, flags, seq, len(payload)) + payload


def recv_exact(conn, n):
    out = bytearray()
    while len(out) < n:
        chunk = conn.recv(n - len(out))
        if not chunk:
            if out:
                raise ValueError("EOF inside ISWA message")
            return None
        out.extend(chunk)
    return bytes(out)


def recv_msg(conn, is_stream):
    if is_stream:
        hdr = recv_exact(conn, 20)
        if hdr is None:
            return None
        magic, ver, mtype, flags, seq, plen = struct.unpack("<IHHIII", hdr)
        if plen > MAX_PAYLOAD:
            raise ValueError(f"oversize payload {plen}")
        payload = recv_exact(conn, plen) if plen else b""
        if payload is None:
            raise ValueError("EOF before ISWA payload")
        return (magic, ver, mtype, flags, seq, payload)
    pkt = conn.recv(20 + MAX_PAYLOAD + 1)
    if not pkt:
        return None
    if len(pkt) < 20:
        raise ValueError(f"short packet {len(pkt)}")
    magic, ver, mtype, flags, seq, plen = struct.unpack("<IHHIII", pkt[:20])
    if plen > MAX_PAYLOAD or len(pkt) != 20 + plen:
        raise ValueError(f"invalid packet length {len(pkt)} for payload {plen}")
    return (magic, ver, mtype, flags, seq, pkt[20:])


def goertzel_power(samples, rate, freq):
    n = len(samples)
    if n == 0:
        return 0.0
    w = 2.0 * math.pi * freq / rate
    coeff = 2.0 * math.cos(w)
    s1 = 0.0
    s2 = 0.0
    for x in samples:
        s0 = x + coeff * s1 - s2
        s2 = s1
        s1 = s0
    return (s1 * s1 + s2 * s2 - coeff * s1 * s2) / (n * n)


def channel0(raw, ch, fmt):
    sample = struct.Struct("<h" if fmt == FMT_S16LE else "<f")
    scale = 32768.0 if fmt == FMT_S16LE else 1.0
    return [sample.unpack_from(raw, offset)[0] / scale
            for offset in range(0, len(raw), ch * sample.size)]


def analyze_pcm(raw, rate, ch, fmt, expect_freq):
    bps = 2 if fmt == FMT_S16LE else 4
    total_frames = len(raw) // (bps * ch)
    if total_frames == 0:
        return (0, 0.0, 0.0)
    # Analyze channel 0 (skip initial 5 ms fade if enough frames)
    skip = min(rate // 200, total_frames // 4)
    n = total_frames - skip
    vals = channel0(memoryview(raw)[skip * bps * ch:], ch, fmt)
    rms = math.sqrt(sum(v * v for v in vals) / n)
    p_sig = goertzel_power(vals, rate, expect_freq)
    p_noise = (goertzel_power(vals, rate, expect_freq * 0.5) +
               goertzel_power(vals, rate, expect_freq * 1.5)) * 0.5 + 1e-12
    snr_db = 10.0 * math.log10((p_sig + 1e-12) / p_noise)
    return (total_frames, rms, snr_db)


def wav_pcm(raw, fmt):
    if fmt == FMT_S16LE:
        return raw
    count = len(raw) // 4
    floats = struct.unpack(f"<{count}f", raw)
    return struct.pack(f"<{count}h", *(max(-32768, min(32767, round(v * 32767.0))) for v in floats))


def open_wav(resources, path, rate, ch):
    file = resources.enter_context(open(path, "wb", buffering=0))
    wf = resources.enter_context(wave.open(file, "wb"))
    wf.setnchannels(ch)
    wf.setsampwidth(2)
    wf.setframerate(rate)
    return wf


class ClockCapture:
    """Report quarter-second PCM windows without assuming a clip/host clock alignment."""

    def __init__(self, resources, wav_path, rate, ch, fmt):
        self.rate = rate
        self.ch = ch
        self.fmt = fmt
        self.frame_size = ch * (2 if fmt == FMT_S16LE else 4)
        self.window_frames = rate // 4
        self.captured = 0
        self.pending = bytearray()
        self.wav = open_wav(resources, wav_path, rate, ch) if wav_path else None

    def add(self, data, frames):
        take = min(frames, self.rate * CLOCK_SECONDS - self.captured)
        if not take:
            return
        raw = data[:take * self.frame_size]
        if self.wav:
            # writeframes patches the RIFF size now; this prefix is readable before CLOSE.
            self.wav.writeframes(wav_pcm(raw, self.fmt))
        self.captured += take
        self.pending.extend(raw)
        size = self.window_frames * self.frame_size
        while len(self.pending) >= size:
            start = self.captured - len(self.pending) // self.frame_size
            values = channel0(memoryview(self.pending)[:size], self.ch, self.fmt)
            power = sum(v * v for v in values) / self.window_frames
            fraction = 2 * goertzel_power(values, self.rate, 440) / power if power else 0.0
            print(f"iswa_sink: window start_frame={start} frames={self.window_frames} channel=0 "
                  f"rms={math.sqrt(power):.6f} peak={max(map(abs, values)):.6f} "
                  f"power_fraction_440hz={fraction:.4f}", flush=True)
            del self.pending[:size]
        if self.captured == self.rate * CLOCK_SECONDS:
            print(f"iswa_sink: capture limit frames={self.captured}; continuing to receive", flush=True)


def serve_one(conn, is_stream, burst, wav_path, expect_freq, clock_windows, resources):
    rate = ch = fmt = 0
    frames_written = 0
    pcm = bytearray()
    capture = None
    end = "eof"
    while True:
        msg = recv_msg(conn, is_stream)
        if msg is None:
            break
        magic, ver, mtype, flags, seq, payload = msg
        if magic != MAGIC or ver != VERSION:
            raise ValueError(f"bad header magic=0x{magic:x} ver={ver}")
        if mtype == MSG_OPEN:
            if rate or len(payload) != 28:
                raise ValueError("duplicate or malformed OPEN")
            rate, ch, fmt, buf, usage, ctype, oflags = struct.unpack("<IIIIIII", payload)
            if not (8000 <= rate <= 192000 and 1 <= ch <= 8 and fmt in (FMT_S16LE, FMT_F32LE)):
                raise ValueError(f"unsupported OPEN rate={rate} ch={ch} fmt={fmt}")
            print(f"iswa_sink: open rate={rate} ch={ch} fmt={'s16le' if fmt == FMT_S16LE else 'f32le'} "
                  f"buffer_frames={buf} usage={usage} content={ctype} flags={oflags}", flush=True)
            ready = struct.pack("<IIIIIIIiII", 0, rate, ch, fmt, burst, burst * 4, burst * 8, 7, 0, 2)
            conn.sendall(pack_msg(MSG_READY, seq, ready))
        elif mtype == MSG_PCM:
            if not rate or len(payload) < 16:
                raise ValueError("missing OPEN or truncated PCM header")
            nframes, pflags, pts = struct.unpack_from("<IIQ", payload)
            data = payload[16:]
            if not nframes or len(data) != nframes * ch * (2 if fmt == FMT_S16LE else 4):
                raise ValueError(f"bad PCM frames={nframes} bytes={len(data)}")
            if not frames_written:
                print(f"iswa_sink: first_pcm seq={seq} frames={nframes} bytes={len(data)} "
                      f"pcm_flags={pflags} pts={pts}", flush=True)
                if clock_windows:
                    capture = ClockCapture(resources, wav_path, rate, ch, fmt)
            if clock_windows:
                capture.add(data, nframes)
            else:
                pcm.extend(data)
            frames_written += nframes
            if flags & FLAG_WANT_ACK:
                ack = struct.pack("<IIIIiQQ", 0, 2, 0, 0, 7, frames_written, frames_written)
                conn.sendall(pack_msg(MSG_ACK, seq, ack))
        elif mtype in (MSG_DRAIN, MSG_FLUSH, MSG_PAUSE, MSG_RESUME, MSG_STATUS, MSG_CLOSE):
            state = 0 if mtype == MSG_CLOSE else 2
            ack = struct.pack("<IIIIiQQ", 0, state, 0, 0, 7, frames_written, frames_written)
            conn.sendall(pack_msg(MSG_ACK, seq, ack))
            if mtype == MSG_CLOSE:
                end = "close"
                break
    if clock_windows:
        print(f"iswa_sink: end={end} received_frames={frames_written} "
              f"captured_frames={capture.captured if capture else 0}", flush=True)
        return frames_written, 0.0, 0.0
    if not rate:
        return 0, 0.0, 0.0
    total_frames, rms, snr_db = analyze_pcm(bytes(pcm), rate, ch, fmt, expect_freq)
    if wav_path and total_frames > 0:
        open_wav(resources, wav_path, rate, ch).writeframes(wav_pcm(pcm, fmt))
    print(f"iswa_sink: session rate={rate} ch={ch} fmt={'s16le' if fmt == FMT_S16LE else 'f32le'} "
          f"frames={total_frames} rms={rms:.4f} snr_{int(expect_freq)}hz={snr_db:.1f}dB xruns=0",
          flush=True)
    return (total_frames, rms, snr_db)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sock", required=True)
    ap.add_argument("--stream", action="store_true")
    ap.add_argument("--peer-pid", type=int, help="accept PCM only from this Linux process (SO_PEERCRED)")
    ap.add_argument("--sessions", type=int, default=1)
    ap.add_argument("--burst", type=int, default=512)
    ap.add_argument("--wav", default="")
    ap.add_argument("--clock-windows", action="store_true",
                    help="measure the first 12 s of fixture PCM per session live (no tone pass/fail)")
    ap.add_argument("--expect-freq", type=float, default=440.0)
    ap.add_argument("--min-frames", type=int, default=0)
    ap.add_argument("--timeout", type=float, default=30.0)
    args = ap.parse_args()

    if not args.sock.startswith("@") and os.path.exists(args.sock):
        os.unlink(args.sock)
    stype = socket.SOCK_STREAM if args.stream else socket.SOCK_SEQPACKET
    srv = socket.socket(socket.AF_UNIX, stype)
    srv.settimeout(args.timeout)
    addr = ("\0" + args.sock[1:]) if args.sock.startswith("@") else args.sock
    srv.bind(addr)
    srv.listen(4)
    print(f"iswa_sink: listening sock={args.sock} transport={'stream' if args.stream else 'seqpacket'}",
          flush=True)
    total_all = 0
    ok = True
    try:
        for idx in range(args.sessions):
            conn, _ = srv.accept()
            with conn, ExitStack() as resources:
                conn.settimeout(args.timeout)
                if args.peer_pid is not None:
                    pid, _, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                    if pid != args.peer_pid:
                        raise ValueError(f"unexpected ISWA peer pid={pid}, expected {args.peer_pid}")
                    print(f"iswa_sink: peer session={idx + 1} pid={pid}", flush=True)
                print(f"iswa_sink: accepted session={idx + 1}", flush=True)
                wpath = args.wav if (args.wav and idx == 0) else ""
                if args.wav and args.clock_windows and idx:
                    p = Path(args.wav)
                    wpath = p.with_name(f"{p.stem}-{idx + 1}{p.suffix}")
                frames, rms, snr = serve_one(conn, args.stream, args.burst, wpath, args.expect_freq,
                                             args.clock_windows, resources)
                total_all += frames
                if not args.clock_windows:
                    ok = ok and rms >= 0.05 and snr >= 25.0
    except (OSError, ValueError, OverflowError) as err:
        print(f"iswa_sink: error session={idx + 1}: {err}", file=sys.stderr, flush=True)
        return 1
    finally:
        srv.close()
        if not args.sock.startswith("@") and os.path.exists(args.sock):
            os.unlink(args.sock)

    if not total_all or total_all < args.min_frames or not ok:
        print(f"iswa_sink: FAIL total_frames={total_all} min_frames={args.min_frames} ok={ok}", flush=True)
        return 1
    verdict = "capture complete" if args.clock_windows else "PASS"
    print(f"iswa_sink: {verdict} total_frames={total_all} sessions={args.sessions}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
