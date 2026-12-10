"""Exercise shell -> owner with subordinate UIDs (ordinary caller, private Linux user namespace)."""
import os
from pathlib import Path
import struct
import subprocess


def transfer(mode, series, expected, payload=b"chapter"):
    if mode == "shell":
        command = ["setpriv", "--reuid=2000", "--regid=2000", "--clear-groups", "--", "./helper", mode]
    else:
        command = ["setpriv", "--bounding-set=-all", "--no-new-privs", "--", "./helper", mode]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        assert child.stdout.read(4) == b"IWC2"
        name = b"chapter.cbz"
        child.stdin.write(struct.pack(">BH", 0, len(name)) + name + struct.pack(">H", len(series)) + series)
        child.stdin.flush()
        assert child.stdout.read(1) == expected  # No provider payload sent to get this decision.
        if expected == b"R":
            child.stdin.write(struct.pack(">I", len(payload)) + payload + bytes(4))
            child.stdin.flush()
            assert child.stdout.read(1) == b"D"
        child.stdin.close()
        assert child.wait() == (0 if expected == b"R" else 1)


docs = Path("ioswine/home/aidoku/Documents")
docs.mkdir(parents=True)
local = docs / "Local"
transfer("shell", b"", b"P")  # Cannot open O_TMPFILE for a flat import in root-owned Documents.
transfer("root-owned", b"", b"R")
assert (docs / "chapter.cbz").read_bytes() == b"chapter"
transfer("shell", b"First", b"P")  # Cannot mkdir Local under root-owned Documents.
assert not local.exists()
transfer("root-owned", b"First", b"R")
assert (local / "First/chapter.cbz").read_bytes() == b"chapter"
transfer("shell", b"Second", b"P")  # Local exists; missing series.
transfer("root-owned", b"Second", b"R")
assert (local / "Second/chapter.cbz").read_bytes() == b"chapter"
(local / "First").chmod(0o777)
transfer("root-owned", b"First", b"H")  # Ownership checks repeated even after an alleged 'P'.
os.symlink("First", local / "Alias")
transfer("root-owned", b"Alias", b"S")
assert (local / "Alias").is_symlink() and (local / "First/chapter.cbz").read_bytes() == b"chapter"


def transfer_inbox(mode, subdir, expected, payload=b"inbox-data"):
    if mode == "shell-inbox":
        command = ["setpriv", "--reuid=2000", "--regid=2000", "--clear-groups", "--", "./helper", mode]
    else:
        command = ["setpriv", "--bounding-set=-all", "--no-new-privs", "--", "./helper", mode]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
        assert child.stdout.read(4) == b"IWC3"
        name = b"Chapter-01.cbz"
        child.stdin.write(struct.pack(">BH", 0, len(subdir)) + subdir + struct.pack(">H", len(name)) + name)
        child.stdin.flush()
        assert child.stdout.read(1) == expected
        if expected == b"R":
            child.stdin.write(struct.pack(">I", len(payload)) + payload + bytes(4))
            child.stdin.flush()
            assert child.stdout.read(1) == b"D"
        child.stdin.close()
        assert child.wait() == (0 if expected == b"R" else 1)


tmp = Path("ioswine/home/aidoku/tmp")
tmp.mkdir(parents=True)
sub = b"r0000000000000001"
transfer_inbox("shell-inbox", sub, b"P")
assert not (tmp / "Inbox").exists()
transfer_inbox("root-owned-inbox", sub, b"R")
staged = tmp / "Inbox" / "r0000000000000001" / "Chapter-01.cbz"
assert staged.read_bytes() == b"inbox-data"
assert (staged.stat().st_mode & 0o222) == 0  # strictly read-only
(tmp / "Inbox").chmod(0o777)
transfer_inbox("root-owned-inbox", b"r0000000000000002", b"S")
print("document copy: namespace shell/owner mkdir retry, inbox retry and unsafe-directory refusal passed")
