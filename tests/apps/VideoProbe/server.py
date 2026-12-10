"""Serve one MP4 and a Yattee fixture instance on bounded IPv4 loopback."""

import argparse
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
from pathlib import Path
import re
import signal
import sys

from generate import DEFAULT_CLIP, FPS, HEIGHT, SECONDS, WIDTH

# Reuse the same locations manifest, validator, trending record and thumbnail
# as the working loopback test. Only this listener supplies a playable record.
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from NetProbe.server import json_body, routes_for


MEDIA = "/clock.mp4"
MAX_BYTES = 1024 * 1024


def playback_routes(port, clip):
    routes = routes_for("yattee", port)
    video, = json.loads(routes["/api/v1/trending"][2])
    video.update(videoId="ioswine0080", title="Frame Clock 080", lengthSeconds=SECONDS)
    stream = {
        "url": f"http://127.0.0.1:{port}{MEDIA}", "itag": "18", "container": "mp4",
        "type": 'video/mp4; codecs="avc1.42c01e, mp4a.40.2"', "encoding": "h264",
        "quality": "medium", "qualityLabel": "360p", "resolution": "360p", "fps": FPS,
        "size": f"{WIDTH}x{HEIGHT}", "bitrate": str(len(clip) * 8 // SECONDS),
    }
    detail = dict(video, formatStreams=[stream], adaptiveFormats=[], recommendedVideos=[], captions=[])
    routes["/api/v1/trending"] = (200, "application/json", json_body([video]))
    routes["/api/v1/videos/" + video["videoId"]] = (200, "application/json", json_body(detail))
    routes[MEDIA] = (200, "video/mp4", clip)
    return routes


def single_range(value, size):
    """Return a half-open slice, None to ignore the field, or raise for 416."""
    match = re.fullmatch(r"bytes=([0-9]*)-([0-9]*)", value.strip(), re.IGNORECASE)
    if not match or not any(match.groups()):
        return None

    def offset(digits):
        # A syntactically valid offset may be much larger than a machine int.
        digits = digits.lstrip("0") or "0"
        return size if len(digits) > len(str(size)) else min(int(digits), size)

    first, last = match.groups()
    if first:
        start = offset(first)
        stop = min(size, offset(last) + 1) if last else size
    else:
        start, stop = size - offset(last), size
    if start >= stop:
        raise ValueError("unsatisfiable range")
    return start, stop


class Handler(BaseHTTPRequestHandler):
    timeout = 3  # An idle connection cannot monopolize the listener.

    def do_HEAD(self):
        self.reply()

    def do_GET(self):
        self.reply()

    def do_POST(self):
        self.reply()

    def reply(self):
        path = self.path.partition("?")[0]
        status, mime, data = self.server.routes.get(path, (404, "text/plain", b"Not found\n"))
        partial = None
        if self.command == "POST":
            status, mime, data = 405, "text/plain", b"GET or HEAD only\n"
        elif path == MEDIA and self.command == "GET" and "If-Range" not in self.headers:
            fields = self.headers.get_all("Range", [])
            if len(fields) == 1:
                size = len(data)
                try:
                    span = single_range(fields[0], size)
                    if span:
                        start, stop = span
                        status, data = 206, data[start:stop]
                        partial = f"bytes {start}-{stop - 1}/{size}"
                except ValueError:
                    status, mime, data = 416, "text/plain", b""
                    partial = f"bytes */{size}"
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        if path == MEDIA and status in (200, 206, 416):
            self.send_header("Accept-Ranges", "bytes")
        if partial:
            self.send_header("Content-Range", partial)
        if status == 405:
            self.send_header("Allow", "GET, HEAD")
        self.end_headers()
        body = b"" if self.command == "HEAD" else data
        self.wfile.write(body)
        route = path if path in self.server.routes else "other"
        print(f"{self.command} {route} {status} {len(body)} B {partial or ''}".rstrip(),
              file=sys.stderr, flush=True)

    def log_message(self, fmt, *args):
        pass  # Receipts above omit arbitrary paths, queries and headers.


def deadline(signum, frame):
    raise SystemExit(0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("clip", type=Path, nargs="?", default=DEFAULT_CLIP)
    parser.add_argument("--port", type=int, default=0, help="0 chooses a free port")
    parser.add_argument("--seconds", type=int, default=180, help="wall-clock limit (1..600)")
    parser.add_argument("--requests", type=int, default=128, help="connection limit (1..512)")
    args = parser.parse_args()
    if not (0 <= args.port <= 65535 and 1 <= args.seconds <= 600 and 1 <= args.requests <= 512):
        parser.error("invalid port, seconds or request limit")
    with args.clip.open("rb") as file:
        clip = file.read(MAX_BYTES + 1)
    if not 0 < len(clip) <= MAX_BYTES:
        parser.error("expected a nonempty MP4 of at most 1 MiB")
    with HTTPServer(("127.0.0.1", args.port), Handler) as server:
        port = server.server_port
        server.routes = playback_routes(port, clip)
        signal.signal(signal.SIGALRM, deadline)
        signal.alarm(args.seconds)
        print(f"http://127.0.0.1:{port}{MEDIA}", flush=True)
        for _ in range(args.requests):
            server.handle_request()
