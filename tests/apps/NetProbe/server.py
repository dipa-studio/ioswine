"""Serve a NetProbe, Feather or Yattee fixture on IPv4 loopback only."""

import argparse
import base64
import json
import shutil
from http.server import BaseHTTPRequestHandler
from pathlib import Path
from socketserver import ThreadingTCPServer


def json_body(value):
    return json.dumps(value, separators=(",", ":")).encode("ascii") + b"\n"


# The same generated 8x8 teal PNG is served at distinct per-record URLs.
ICON = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAEUlEQVR4nGPgmrcP"
    "K2IYWhIAy8ZZgWncCScAAAAASUVORK5CYII="
)
NOT_FOUND = (404, "text/plain", b"Not found\n")
METHOD_NOT_ALLOWED = (405, "text/plain", b"GET only\n")


def routes_for(app, port):
    base = f"http://127.0.0.1:{port}"
    image = (200, "image/png", ICON)
    if app == "feather":
        source = json_body({
            "name": "Loopback Shelf 076",
            "identifier": "org.ioswine.fixture.shelf",
            "iconURL": base + "/shelf.png",
            "apps": [{
                "name": "Teal Notebook 076",
                "bundleIdentifier": "org.ioswine.fixture.notebook",
                "developerName": "Fixture",
                "version": "1.0",
                "iconURL": base + "/notebook.png",
            }],
        })
        return {"/": (200, "application/json", source), "/shelf.png": image, "/notebook.png": image}
    if app == "yattee":
        manifest = {"instances": [{
            "app": "invidious", "region": "Test", "country": "Loopback-076", "flag": "*", "url": base,
        }]}
        videos = [{
            "videoId": "ioswine0076",
            "title": "Teal Cinema 076",
            "author": "Fixture Channel",
            "authorId": "fixture-channel",
            "lengthSeconds": 240,
            "viewCount": 76,
            "videoThumbnails": [{"quality": "medium", "url": base + "/cinema.png"}],
        }]
        return {
            "/locations.json": (200, "application/json", json_body(manifest)),
            "/": NOT_FOUND,                     # PeerTube validation probe
            "/streams/dQw4w9WgXcQ": NOT_FOUND,  # Piped validation probe
            "/api/v1/videos/dQw4w9WgXcQ": (200, "application/json", json_body({"author": "Rick Astley"})),
            "/api/v1/trending": (200, "application/json", json_body(videos)),
            "/cinema.png": image,
        }
    return {"/fixture.json": (200, "application/json", json_body({"fixture": "ioswine-loopback-v1"}))}


def write_stage(directory, app, port):
    """Static wire replies for the phone's toybox netcat handler; no Python on device."""
    directory.mkdir(mode=0o700, parents=True, exist_ok=False)
    routes = routes_for(app, port)
    routes.update({"method": METHOD_NOT_ALLOWED, "other": NOT_FOUND})
    with (directory / "routes").open("w", encoding="ascii") as index:
        for number, (path, (status, mime, body)) in enumerate(routes.items()):
            name = f"reply-{number}"
            reason = BaseHTTPRequestHandler.responses[status][0]
            headers = (f"HTTP/1.0 {status} {reason}\r\nContent-Type: {mime}\r\n"
                       f"Content-Length: {len(body)}\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n")
            (directory / name).write_bytes(headers.encode("ascii") + body)
            print(path, status, len(body), name, file=index)
    (directory / "port").write_text(f"{port}\n", encoding="ascii")
    shutil.copyfile(Path(__file__).with_name("stage-http.sh"), directory / "stage-http.sh")


class FixtureHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        path = self.path
        if path.startswith("/api/v1/trending?"):
            path = "/api/v1/trending"  # region and optional category
        route = self.server.routes.get(path)
        if route is None:
            path, route = "other", NOT_FOUND
        self.reply(path, route)

    def do_POST(self):
        self.reply("method", METHOD_NOT_ALLOWED)

    def reply(self, path, route):
        status, mime, body = route
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)
        method = "GET" if self.command == "GET" else "OTHER"
        print(f"{method} {path} status={status} bytes={len(body)}", flush=True)

    def log_message(self, fmt, *args):
        pass  # Never echo the raw request line or headers.


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=0, help="default: choose a free port")
    parser.add_argument("--app", choices=["netprobe", "yattee", "feather"], default="netprobe")
    parser.add_argument("--stage", type=Path, metavar="NEW_DIR", help="write phone fixture files instead of listening")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535 or (args.stage and not args.port):
        parser.error("use a port in 1..65535 (--port 0 is available only for the host server)")
    if args.stage:
        write_stage(args.stage, args.app, args.port)
        raise SystemExit(0)
    with ThreadingTCPServer(("127.0.0.1", args.port), FixtureHandler) as server:
        port = server.server_address[1]
        server.routes = routes_for(args.app, port)
        print(f"http://127.0.0.1:{port}" + ("/fixture.json" if args.app == "netprobe" else ""), flush=True)
        server.serve_forever()
