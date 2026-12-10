"""Build the fixture and check its MP4, wire replies, decoded picture and sound."""

import array
from contextlib import contextmanager
import hashlib
from http.client import parse_headers
import json
import math
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit

from generate import DEFAULT_CLIP, DIGITS, generate


def check_container(clip):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_streams", "-show_format", "-show_packets",
        "-show_entries", "stream=codec_name,profile,pix_fmt,width,height,r_frame_rate,channels,sample_rate:"
        "format=duration:packet=stream_index,pts_time,flags,pos,size", "-of", "json", clip,
    ], timeout=10))
    video, audio = info["streams"]
    assert (video["codec_name"], video["profile"], video["pix_fmt"]) == ("h264", "Constrained Baseline", "yuv420p")
    assert (video["width"], video["height"], video["r_frame_rate"]) == (640, 360, "12/1")
    assert (audio["codec_name"], audio["profile"], audio["sample_rate"], audio["channels"]) == ("aac", "LC", "48000", 1)
    assert float(info["format"]["duration"]) == 8
    keys = {float(p["pts_time"]): p for p in info["packets"] if p["stream_index"] == 0 and "K" in p["flags"]}
    assert sorted(keys) == list(range(8)), "expected independently seekable seconds"
    return int(keys[6]["pos"]), int(keys[6]["size"])


@contextmanager
def listener(clip, log, *options):
    cmd = [sys.executable, "-B", str(Path(__file__).with_name("server.py")), str(clip), *options]
    with log.open("w") as receipts, subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=receipts, text=True) as proc:
        try:
            url = urlsplit(proc.stdout.readline().strip())
            assert url.hostname == "127.0.0.1" and url.path == "/clock.mp4" and url.port, log.read_text()
            yield url.port, proc
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def request(port, method, path, *headers):
    lines = [f"{method} {path} HTTP/1.0", f"Host: 127.0.0.1:{port}", *headers, "", ""]
    with socket.create_connection(("127.0.0.1", port), timeout=5) as sock, sock.makefile("rb") as stream:
        sock.sendall("\r\n".join(lines).encode("ascii"))
        status = int(stream.readline().split()[1])
        reply = parse_headers(stream)
        body = stream.read()  # Read to EOF, including stray bytes after HEAD or 416.
    assert reply["Connection"] == "close" and reply["Cache-Control"] == "no-store"
    if method == "HEAD":
        assert not body
    else:
        assert int(reply["Content-Length"]) == len(body)
    return status, reply, body


def media_url(port):
    origin = f"http://127.0.0.1:{port}"

    def get_json(path):
        status, headers, body = request(port, "GET", path)
        assert status == 200 and headers["Content-Type"] == "application/json"
        return json.loads(body)

    instance, = get_json("/locations.json")["instances"]
    assert instance["app"] == "invidious" and instance["url"] == origin
    video, = get_json("/api/v1/trending?region=US")
    assert video["title"] == "Frame Clock 080" and video["lengthSeconds"] == 8
    thumb = video["videoThumbnails"][0]["url"]
    assert thumb == origin + "/cinema.png"
    status, headers, image = request(port, "GET", urlsplit(thumb).path)
    assert status == 200 and headers["Content-Type"] == "image/png" and image.startswith(b"\x89PNG")
    detail = get_json("/api/v1/videos/" + video["videoId"])
    stream, = detail["formatStreams"]
    assert detail["title"] == video["title"] and stream["itag"] == "18" and stream["url"] == origin + "/clock.mp4"
    return stream["url"]


def check_wire(port, data, key_start, key_size):
    size = len(data)

    def case(method, fields, status, expected, span=None):
        got, headers, body = request(port, method, "/clock.mp4", *fields)
        assert (got, body) == (status, expected), (method, fields, got, len(body))
        assert int(headers["Content-Length"]) == (size if method == "HEAD" else len(body))
        assert headers["Accept-Ranges"] == "bytes" and headers["Content-Range"] == span
        assert headers["Content-Type"] == ("text/plain" if status == 416 else "video/mp4")

    case("HEAD", [], 200, b"")
    case("HEAD", ["Range: bytes=0-1"], 200, b"")  # RFC 9110: only GET has Range semantics.
    case("GET", [], 200, data)
    for field, start, stop in [
        ("0-0", 0, 1), ("0-1", 0, 2), ("-11", size - 11, size), (f"-{size + 17}", 0, size),
        (f"{size - 3}-", size - 3, size), (f"{size - 3}-{size + 17}", size - 3, size),
        (f"{key_start}-{key_start + key_size - 1}", key_start, key_start + key_size),
    ]:
        case("GET", [f"Range: bytes={field}"], 206, data[start:stop], f"bytes {start}-{stop - 1}/{size}")
    for field in (f"{size}-", "-0", "3-1", "9" * 100 + "-"):
        case("GET", [f"Range: bytes={field}"], 416, b"", f"bytes */{size}")
    for fields in (["Range: bytes=oops"], ["Range: bytes=0-1,4-5"], ["Range: words=0-1"],
                   ["Range: bytes=0-1", "Range: bytes=4-5"], ["Range: bytes=0-1", 'If-Range: "stale"']):
        case("GET", fields, 200, data)
    assert request(port, "GET", "/missing.mp4")[0] == 404
    status, headers, _ = request(port, "POST", "/clock.mp4")
    assert status == 405 and headers["Allow"] == "GET, HEAD"


def decode(url, *options, seek=False):
    # A direct seek makes the demuxer's keyframe request observable even for a
    # file this small; with ordinary buffers the whole MP4 can be read ahead.
    before = ["-avioflags", "direct", "-probesize", "1024", "-analyzeduration", "1000", "-ss", "6"] if seek else []
    return subprocess.check_output([
        "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-protocol_whitelist", "http,tcp",
        "-threads", "1", *before, "-i", url, *options, "pipe:1",
    ], timeout=15, env={**os.environ, "no_proxy": "127.0.0.1", "NO_PROXY": "127.0.0.1"})


def check_picture(url, seek=False):
    # Downsample to 32 x 18. Each glyph cell still covers two samples per side.
    frames = decode(url, "-map", "0:v:0", "-vf", "scale=32:18:flags=neighbor", "-pix_fmt", "rgb24",
                    "-frames:v", "1" if seek else "97", "-threads", "1", "-f", "rawvideo", seek=seek)
    frame_size = 32 * 18 * 3
    expected = [72] if seek else range(96)
    assert len(frames) == len(expected) * frame_size
    for index, number in enumerate(expected):
        frame = frames[index * frame_size:(index + 1) * frame_size]
        digits = []
        for left in (9, 17):
            rows = []
            for y in (5, 7, 9, 11, 13):
                bits = ""
                for x in (left + 1, left + 3, left + 5):
                    red = frame[(y * 32 + x) * 3]
                    assert red > 200 or red < 65, (number, x, y, red)
                    bits += "1" if red > 200 else "0"
                rows.append(bits)
            digits.append(DIGITS.index(" ".join(rows)))
        assert digits == list(map(int, f"{number:02d}")), (number, digits)
        expected_color = (255, 202, 40) if number % 24 < 6 else (15, 34, 49)
        assert all(abs(a - b) <= 15 for a, b in zip(frame[:3], expected_color)), (number, frame[:3])


def check_sound(url):
    samples = array.array("f", decode(url, "-map", "0:a:0", "-c:a", "pcm_f32le", "-f", "f32le"))
    if sys.byteorder == "big":
        samples.byteswap()
    rate = 48000
    assert len(samples) == 8 * rate
    rms_levels, quiet_peaks = [], []
    for second in (0, 2, 4, 6):
        start = second * rate  # Leave 50 ms for the lossy codec at each edge.
        tone = samples[start + rate // 20:start + 9 * rate // 20]
        quiet = samples[start + 11 * rate // 20:start + 39 * rate // 20]
        rms = math.sqrt(sum(s * s for s in tone) / len(tone))
        # This 400 ms window spans exactly 176 periods, starting on a zero crossing.
        fundamental = 2 * sum(s * math.sin(2 * math.pi * 440 * i / rate) for i, s in enumerate(tone)) / len(tone)
        quiet_peak = max(map(abs, quiet))
        assert 0.080 < rms < 0.096 and 0.112 < fundamental < 0.138, (second, rms, fundamental)
        assert quiet_peak < 0.001, (second, quiet_peak)
        rms_levels.append(rms)
        quiet_peaks.append(quiet_peak)
    print(f"PCM: {len(samples)} mono samples; four 440 Hz bursts, RMS {min(rms_levels):.4f}..{max(rms_levels):.4f} FS; "
          f"quiet peak {max(quiet_peaks):.6f} FS")


def main():
    clip = DEFAULT_CLIP
    generate(clip)
    data = clip.read_bytes()
    assert 0 < len(data) < 1024 * 1024 and data[4:8] == b"ftyp" and 0 < data.find(b"moov") < data.find(b"mdat")
    log = clip.parent / "http.log"
    with tempfile.TemporaryDirectory(dir=clip.parent) as directory:
        second = Path(directory) / "second.mp4"
        generate(second)
        assert second.read_bytes() == data, "repeat encode differed"
        bounds_log = Path(directory) / "bounds.log"
        with listener(clip, bounds_log, "--requests", "1") as (port, proc):
            assert request(port, "HEAD", "/clock.mp4")[0] == 200 and proc.wait(timeout=3) == 0
        with listener(clip, bounds_log, "--seconds", "1") as (port, proc):
            with socket.create_connection(("127.0.0.1", port), timeout=2):
                assert proc.wait(timeout=3) == 0
    print(f"MP4: {clip} ({len(data)} B, identical repeat); sha256 {hashlib.sha256(data).hexdigest()}")
    key_start, key_size = check_container(clip)
    with listener(clip, log) as (port, _):
        url = media_url(port)
        check_wire(port, data, key_start, key_size)
        check_picture(url)
        check_sound(url)
        check_picture(url, seek=True)
    # The explicit closed packet-range check and FFmpeg's open-ended seek must
    # produce distinct receipts. A decoded frame alone can come from prefetch.
    seek_receipt = f"GET /clock.mp4 206 {len(data) - key_start} B bytes {key_start}-{len(data) - 1}/{len(data)}"
    assert seek_receipt in log.read_text().splitlines(), log.read_text()
    print(f"Video: HTTP decode 00..95; 6 s seek read frame 72 ({seek_receipt})")
    print(f"PASS: Yattee fixture routes, bytes, range and server limits; host receipts: {log}")


if __name__ == "__main__":
    main()
