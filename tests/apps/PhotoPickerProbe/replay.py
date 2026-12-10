"""Lead PC guest acceptance; use a private synthetic picker with the usual qtap renderer."""
import argparse
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile


HEADER = struct.Struct("<IHHI")
PHOTO = struct.Struct("<Q8B")
MAGIC = 0x49535753
READY, PICK_OPEN, PICK_RESULT = 0x81, 0x0B, 0x8E
PHOTO_PICK_CAP = 0x80000
PIXEL = bytes(int(x, 16) for x in Path(__file__).with_name("pixel.inc").read_text().split(","))


def pick_reply(body, inbox, ids):
    # Both public entry points ask for one image. Do not silently accept a broader request.
    request_id, *fields = PHOTO.unpack(body)
    if not request_id or request_id in ids or fields != [1, 0, 1, 1, 0, 0, 0, 0] or len(ids) >= 2:
        raise ValueError(f"unexpected PHOTO_PICK_OPEN #{len(ids) + 1}: {body.hex()}")
    ids.append(request_id)
    if len(ids) == 2:
        print(f"picker: id={request_id:016x} CANCEL, no items", flush=True)
        return PHOTO.pack(request_id, 1, 1, 0, 0, 0, 0, 0, 0)
    ticket = inbox / f"photos-{request_id:016x}"
    inbox.mkdir(mode=0o700, exist_ok=True)
    ticket.mkdir(mode=0o700)
    leaf = "Selection-1.png"
    with (ticket / leaf).open("xb") as f:
        f.write(PIXEL)
    print(f"picker: id={request_id:016x} OK, {len(PIXEL)} bytes at {ticket / leaf}", flush=True)
    return (PHOTO.pack(request_id, 1, 0, 0, 0, 1, 0, 0, 0)
            + struct.pack("<BBI", 2, len(leaf), len(PIXEL)) + leaf.encode("ascii"))


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError("incomplete presenter packet")
        data.extend(chunk)
    return bytes(data)


def relay_packet(source, target, guest, inbox, ids):
    # HELLO transfers the frame memfd. Forward it to hostpresent so screenshots,
    # rendering, physical input and timing still follow the stock harness.
    head, fds, flags, _ = socket.recv_fds(source, HEADER.size, 1)
    try:
        if not head:
            return False
        magic, kind, options, size = HEADER.unpack(head + read_exact(source, HEADER.size - len(head)))
        if magic != MAGIC or size > 65535 or flags & socket.MSG_CTRUNC:
            raise ValueError("bad ISWS header from fixture connection")
        body = read_exact(source, size)
        if source is guest and kind == PICK_OPEN:
            if options or fds:
                raise ValueError("unexpected PHOTO_PICK_OPEN flags or descriptors")
            body = pick_reply(body, inbox, ids)
            kind, target = PICK_RESULT, guest
        elif source is not guest and kind == READY:
            version, caps, maximum = struct.unpack("<III", body)
            body = struct.pack("<III", version, caps | PHOTO_PICK_CAP, maximum)
        packet = HEADER.pack(magic, kind, options, len(body)) + body
        written = socket.send_fds(target, [packet], fds) if fds else 0
        target.sendall(packet[written:])
        return True
    finally:
        for fd in fds:
            os.close(fd)


def relay(listener, upstream, pidfile, inbox, ids, qtap):
    while qtap.poll() is None:
        if not select.select([listener], [], [], 0.25)[0]:
            continue
        connection, _ = listener.accept()
        with connection as guest, socket.socket(socket.AF_UNIX) as presenter:
            pid, uid, _ = struct.unpack("3i", guest.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            if uid != os.getuid() or not pidfile.exists() or pidfile.read_text().strip() != str(pid):
                continue  # Only forward this qrun instance's frames and app requests.
            presenter.connect("\0" + upstream)
            while True:
                ready, _, _ = select.select([guest, presenter], [], [])
                source = ready[0]
                try:
                    if relay_packet(source, presenter if source is guest else guest, guest, inbox, ids):
                        continue
                except (BrokenPipeError, ConnectionResetError):
                    pass  # The guest or qtap ended this renderer session.
                break


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=("modern", "legacy"))
    kind = parser.parse_args().kind
    os.umask(0o077)
    out = Path(tempfile.mkdtemp(prefix=f"photos-{kind}-", dir="build")).resolve()
    qid = out.name
    upstream = f"ioswine-surface-q{qid}"
    private_socket = f"{qid}-picker"
    runtime = Path("/data/local/tmp/ioswine")
    inbox = runtime / "home/apps/org.ioswine.fixture.photopickerprobe" / f"run-{qid}/tmp/Inbox"
    env = dict(os.environ, QID=qid, QCARENDER="0", QEXE=str(Path("build/tests/apps/PhotoPickerProbe.app").resolve()),
               QENV=f"{os.environ.get('QENV', '')} IOSWINE_SURFACE_SOCKET={private_socket}")
    env.setdefault("IOSWINE_LSK", str(Path("build/libsystem_kernel.dylib").resolve()))
    env.setdefault("IOSWINE_SYSROOT", str(Path("build/sysroot-23G90").resolve()))
    if kind == "modern":
        tap = "tap 720 800"
        selected = f"provider open=1 png=1 bytes={len(PIXEL)} exact=1 error=0"
        cancelled = "modern callback=2 open=2 current=1 results=0"
        extra = ("modern callback=1 open=1 current=1 results=1",)
    else:
        tap = "tap 720 2400"
        selected = f"legacy callback=1 open=1 current=1 typeImage=1 pixel=1 fileURL=1 bytes={len(PIXEL)} exact=1"
        cancelled = "legacy cancel callback=2 open=2 current=1"
        extra = ()
    actions = ["shot", tap, "wait-render PhotoPickerProbe: " + selected]
    if kind == "legacy":
        # didFinishPicking delivers the payload before the outgoing sheet stops intercepting taps.
        actions.append("wait-render PhotoPickerProbe: legacy dismissed open=1 restored=1")
    actions.extend(["shot", tap, "wait-render PhotoPickerProbe: " + cancelled])
    if kind == "legacy":
        actions.append("wait-render PhotoPickerProbe: legacy dismissed open=2 restored=1")
    actions.append("shot")
    print(f"PhotoPickerProbe {kind}: {out}", flush=True)
    ids = []
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind("\0" + private_socket)
        listener.listen(1)
        with subprocess.Popen(["tools/qtap", out, *actions], env=env) as qtap:
            try:
                relay(listener, upstream, runtime / f"qemu-q{qid}.pid", inbox, ids, qtap)
            finally:
                if qtap.poll() is None:
                    qtap.terminate()
            if qtap.wait():
                raise SystemExit(f"qtap failed; inspect {out / 'q.log'}")
    log = (out / "q.log").read_text(errors="replace")
    for marker in (f"open=1 kind={kind}", f"open=2 kind={kind}", selected, cancelled, *extra):
        if log.count("PhotoPickerProbe: " + marker + "\n") != 1:
            raise SystemExit(f"Expected exactly one {marker!r}; inspect {out / 'q.log'}")
    callbacks = [line for line in log.splitlines() if "PhotoPickerProbe:" in line and " callback=" in line]
    if len(ids) != 2 or len(callbacks) != 2:
        raise SystemExit(f"Expected two opens/two delegate calls, got {len(ids)}/{len(callbacks)}")
    print(f"PASS: {kind} real guest delegate, exact dummy PNG and one cancellation (private presenter).")


if __name__ == "__main__":
    main()
