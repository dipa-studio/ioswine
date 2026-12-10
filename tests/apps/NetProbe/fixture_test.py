"""Compare the Python listener and phone wire replies on host IPv4 loopback."""

import argparse
from contextlib import closing, contextmanager
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import zlib


HERE = Path(__file__).resolve().parent
ORIGIN = "http://127.0.0.1:"
SECRET = "private-fixture-canary"


def get(port, path, method="GET"):
    with closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
        conn.request(method, path, headers={"User-Agent": "Yattee/174 CFNetwork/fixture " + SECRET,
                                            "Cookie": SECRET, "Authorization": SECRET})
        reply = conn.getresponse()
        body = reply.read()
        assert reply.getheader("Content-Length") == str(len(body))
        assert reply.getheader("Cache-Control") == "no-store"
        return reply.status, reply.getheader("Content-Type"), body


def check_routes(app, port):
    def body(path, mime="application/json", status=200, method="GET"):
        actual_status, actual_mime, data = get(port, path, method)
        assert (actual_status, actual_mime) == (status, mime), (path, actual_status, actual_mime)
        return data

    base = ORIGIN + str(port)
    if app == "netprobe":
        assert body("/fixture.json") == b'{"fixture":"ioswine-loopback-v1"}\n'
        image = None
    elif app == "feather":
        source = json.loads(body("/"))
        record, = source["apps"]
        assert (source["name"], record["name"]) == ("Loopback Shelf 076", "Teal Notebook 076")
        assert (source["iconURL"], record["iconURL"]) == (base + "/shelf.png", base + "/notebook.png")
        image = body("/notebook.png", "image/png")
        assert body("/shelf.png", "image/png") == image
    else:
        instance, = json.loads(body("/locations.json"))["instances"]
        assert instance == {"app": "invidious", "region": "Test", "country": "Loopback-076", "flag": "*", "url": base}
        for path in ("/", "/streams/dQw4w9WgXcQ"):
            assert body(path, "text/plain", 404) == b"Not found\n"
        assert body("/api/v1/videos/dQw4w9WgXcQ") == b'{"author":"Rick Astley"}\n'
        video, = json.loads(body("/api/v1/trending?region=US&type=Default&private=" + SECRET))
        assert (video["title"], video["videoThumbnails"][0]["url"]) == ("Teal Cinema 076", base + "/cinema.png")
        image = body("/cinema.png", "image/png")
    if image is not None:
        assert image.startswith(b"\x89PNG\r\n\x1a\n") and len(image) == 74
        assert zlib.decompress(image[41:-16]) == (b"\0" + b"\x0a\x9e\xbe" * 8) * 8
    assert body("/" + SECRET, "text/plain", 404) == b"Not found\n"
    assert body("/", "text/plain", 405, "POST") == b"GET only\n"


@contextmanager
def listener(cmd, log, **kwargs):
    with log.open("wb") as stream:
        proc = subprocess.Popen(cmd, stderr=stream, start_new_session=True, **kwargs)
        try:
            yield proc
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
            proc.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nc", type=Path, help="also check the staged session with host toybox netcat (-L)")
    args = parser.parse_args()
    build = HERE.parents[2] / "build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=build) as tmp:
        directory = Path(tmp)
        env = os.environ.copy()
        if args.nc:
            (directory / "nc").symlink_to(args.nc.resolve(strict=True))
            env["PATH"] = f"{directory}:{env['PATH']}"
        for app in ("netprobe", "feather", "yattee"):
            cmd = [sys.executable, str(HERE / "server.py"), "--app", app]
            with listener(cmd, directory / "python.err", stdout=subprocess.PIPE) as proc:
                url = proc.stdout.readline().decode().strip()
                port = int(url.removeprefix(ORIGIN).split("/")[0])
                check_routes(app, port)
            assert SECRET.encode() not in proc.stdout.read()
            proc.stdout.close()
            assert SECRET not in (directory / "python.err").read_text()
            print(f"{app}: host HTTP OK")
            if not args.nc:
                continue
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            stage = directory / app
            subprocess.run(cmd + ["--port", str(port), "--stage", str(stage)], check=True)
            log = directory / "nc.log"
            with listener(["sh", str(stage / "stage-http.sh")], log, env=env) as proc:
                deadline = time.monotonic() + 5
                while True:
                    if proc.poll() is not None:
                        raise RuntimeError(log.read_text())
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=1):
                            break
                    except ConnectionRefusedError:
                        if time.monotonic() >= deadline:
                            raise
                        time.sleep(0.05)
                check_routes(app, port)
                # HTTPConnection returns as soon as it reads Content-Length;
                # let the final worker finish writing its post-send receipt.
                deadline = time.monotonic() + 5
                while "OTHER method status=405" not in log.read_text():
                    if time.monotonic() >= deadline:
                        raise AssertionError("missing final POST receipt")
                    time.sleep(0.02)
            receipts = log.read_text().splitlines()
            assert receipts and all(line.endswith("host=loopback ua=Yattee cfnetwork=1") for line in receipts)
            assert all(SECRET not in line for line in receipts)
            assert any("GET other status=404 bytes=10" in line for line in receipts)
            print(f"{app}: staged HTTP OK ({len(receipts)} redacted receipts)")


if __name__ == "__main__":
    main()
