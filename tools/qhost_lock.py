"""One emulator per Linux host, across harnesses, QIDs and worktrees."""

import errno
import os
from pathlib import Path
import socket
import subprocess
import sys

# Keep the original qmatrix address. The kernel releases it on last close.
LOCK_NAME = b"\0ioswine-qmatrix"
LOCK_FD = "IOSWINE_QLOCK_FD"


def acquire():
    lock = socket.socket(socket.AF_UNIX)
    try:
        lock.bind(LOCK_NAME)
    except OSError as e:
        lock.close()
        if e.errno != errno.EADDRINUSE:
            raise
        return None
    return lock


def inherited():
    try:
        with socket.fromfd(int(os.environ[LOCK_FD]), socket.AF_UNIX, socket.SOCK_STREAM) as lock:
            return (lock.getsockopt(socket.SOL_SOCKET, socket.SO_TYPE) == socket.SOCK_STREAM
                    and lock.getsockname() == LOCK_NAME)
    except (KeyError, ValueError, OverflowError, OSError):
        return False


def legacy_owner():
    # Be polite to a presenter or guest launched outside these harnesses.
    names = {"hostpresent", "qemu-aarch64-ios", "qemu-aarch64", "qemu-aarch64-static"}
    if os.getenv("QEMU"):
        names.add(Path(os.environ["QEMU"]).name)
    probe = subprocess.run(["pidof", "-s", *sorted(names)], capture_output=True, text=True)
    if probe.returncode == 0:
        return f"QEMU or hostpresent already running (pid {probe.stdout.strip()})"
    if probe.returncode != 1:
        raise OSError(f"pidof failed ({probe.returncode}): {probe.stderr.strip()}")
    return None


if __name__ == "__main__":
    if sys.argv[1:] == ["--held"]:
        sys.exit(0 if inherited() else 1)
    lock = acquire()
    busy = legacy_owner() if lock else "another QEMU harness is active"
    if busy:
        print(f"{Path(sys.argv[1]).name}: {busy}", file=sys.stderr)
        sys.exit(75)
    lock.set_inheritable(True)
    os.environ[LOCK_FD] = str(lock.fileno())
    os.execv(sys.argv[1], sys.argv[1:])
