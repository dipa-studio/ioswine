"""Lead-only PC run, invoked under tools/qhost_lock.py. No app guest or IPC bridge."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[4]
BUILD = ROOT / "build"
OUT = BUILD / "trust-launch"
BUNDLE = Path("System/Library/Security/Certificates.bundle")
TRUSTD_SHA = "f0cc0c2de81037a4a23cf4b85c99eb38b62089bcd23fcd64badc44614386cf37"


def copyout_pc(dylib):
    # Only a successful queued XPC check-in reaches the fallthrough of this
    # null-name check. An in-process daemon's own check-in is not a receipt.
    dump = subprocess.check_output(["llvm-objdump", "-dr", BUILD / "lsk/src/ipc.o"], text=True)
    fn = None
    sites = []
    lines = dump.splitlines()
    for i, line in enumerate(lines[:-1]):
        label = re.fullmatch(r"([\da-f]+) <([^>]+)>:", line)
        if label:
            fn = label
        if line.split()[-2:] == ["ARM64_RELOC_BRANCH26", "_ipc_launchd_copyout_listener_locked"]:
            branch = re.match(r"\s*([\da-f]+):.*\bcbz\s+w0,", lines[i + 1])
            if branch and fn:
                sites.append((fn[2], int(branch[1], 16) + 4 - int(fn[1], 16)))
    if len(sites) != 1:
        sys.exit("Cannot uniquely locate successful XPC listener copyout in ipc.o; inspect the current compiler output.")
    name, offset = sites[0]
    nm = subprocess.check_output(["llvm-nm", "-an", dylib], text=True)
    symbol = re.search(rf"^([\da-f]+) [tT] {re.escape(name)}$", nm, re.M)
    if not symbol:
        sys.exit(f"Missing copyout function {name} in {dylib}")
    return 0x300000000 + int(symbol[1], 16) + offset  # loader/dyld.c LSK_BASE


def qemu_libraries(qemu):
    # This qemu is the trusted host tool, never the supplied Mach-O. Mount
    # only the ELF interpreter/libraries it needs, not /usr or the host root.
    proc = subprocess.run(["ldd", qemu], capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})
    listing = proc.stdout + proc.stderr
    if "not a dynamic executable" in listing or "statically linked" in listing:
        return []
    if proc.returncode or "not found" in listing:
        sys.exit(f"Cannot resolve host QEMU libraries:\n{listing}")
    paths = {word for word in listing.split() if word.startswith("/")}
    return sorted(paths)


def sandbox_command(qemu, stage, state, mode, pc):
    sysroot = BUILD / "sysroot-23G90"
    cache = ROOT / "vendor-local/23G90__iPhone17,3"
    bundle = stage / BUNDLE
    mounts = [(qemu, "/qemu"), (BUILD / "ioswine-loader", "/loader"), (OUT / "observer.dylib", "/observer.dylib"),
              (BUILD / "dsc/tls_sites.bin", "/tls_sites.bin"), (cache, "/dsc"), (sysroot, "/sysroot"),
              (stage / "usr/libexec/trustd", "/usr/libexec/trustd"), (bundle, "/" + str(BUNDLE))]
    if (sysroot / BUNDLE).is_dir():
        mounts.append((bundle, "/sysroot/" + str(BUNDLE)))
    for path in qemu_libraries(qemu):
        mounts.append((path, path))
    if Path("/etc/ld.so.cache").is_file():
        mounts.append(("/etc/ld.so.cache", "/etc/ld.so.cache"))

    cmd = ["timeout", "-k", "5", "90", "bwrap", "--unshare-all", "--unshare-user",
           "--uid", "282", "--gid", "282", "--cap-drop", "ALL", "--disable-userns", "--new-session",
           "--die-with-parent", "--clearenv", "--proc", "/proc", "--remount-ro", "/proc", "--dev", "/dev"]
    for src, dest in mounts:
        cmd += ["--ro-bind", src, dest]
    cmd += ["--bind", state, "/private/var", "--symlink", "private/var", "/var", "--symlink", "var/tmp", "/tmp",
            "--remount-ro", "/", "--chdir", "/"]
    env = {"HOME": "/var/db/trustd-home", "CFFIXED_USER_HOME": "/var/db/trustd-home", "TMPDIR": "/var/tmp/",
           "QEMU_CPU": "max", "IOSWINE_SYSROOT": "/sysroot", "IOSWINE_DSC": "/dsc/dyld_shared_cache_arm64e",
           "IOSWINE_TLS": "/tls_sites.bin", "IOSWINE_LSK": "/observer.dylib", "IOSWINE_BOOT_TIMING": "1",
           "IOSWINE_TRUST_LAUNCH": mode}
    for key, value in env.items():
        cmd += ["--setenv", key, value]
    # exec logs TB entry; in_asm identifies the instructions in that block.
    ranges = f"0x1000290e0..0x100029150,0x1835c5da4+4,{pc - 256:#x}..{pc + 32:#x}"
    cmd += ["/qemu", "-d", "in_asm,exec,nochain", "-dfilter", ranges, "-D", "/var/pc.log",
            "/loader", "/usr/libexec/trustd"]
    return cmd


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=["observe", "declare"])
    parser.add_argument("stage", type=Path, help="trusted 23G90 base-OS subtree under vendor-local")
    args = parser.parse_args()
    stage = args.stage.resolve()
    if not stage.is_relative_to((ROOT / "vendor-local").resolve()):
        sys.exit("Stage the IPSW files under vendor-local/.")
    trustd = stage / "usr/libexec/trustd"
    if not trustd.is_file():
        sys.exit(f"Missing {trustd}; stage the pinned base-OS executable and Certificates.bundle first.")
    if hashlib.sha256(trustd.read_bytes()).hexdigest() != TRUSTD_SHA:
        sys.exit("Unexpected trustd SHA-256; need iPhone17,3 23G90.")
    for name in ("Info.plist", "Anchors.plist", "certsIndex.data", "certsTable.data", "valid.sqlite3"):
        if not (stage / BUNDLE / name).is_file():
            sys.exit(f"Missing pinned bundle input: {stage / BUNDLE / name}")

    # qhost_lock's parent FD stays with this supervisor. The timeout/bwrap
    # children receive only stdin=/dev/null and the two diagnostic streams.
    sys.path.insert(0, str(ROOT / "tools"))
    from qhost_lock import inherited
    if not inherited():
        sys.exit("Run through python3 tools/qhost_lock.py /usr/bin/python3 (see README).")
    qemu = Path(os.environ.get("QEMU", Path.home() / "bin/qemu-aarch64-ios")).resolve(strict=True)
    pc = copyout_pc(OUT / "observer.dylib")
    run = Path(tempfile.mkdtemp(dir=OUT, prefix=args.mode + "-"))
    state = run / "var"
    for name in ("protected/trustd", "tmp", "db/trustd-home/Library/Preferences", "db/trustd-home/Library/Caches"):
        (state / name).mkdir(parents=True, mode=0o700)

    cmd = sandbox_command(qemu, stage, state, args.mode, pc)
    print(f"{run}\nsuccessful listener copyout: {pc:#x}; CFRunLoopRun: 0x1835c5da4", flush=True)
    with (run / "guest.log").open("wb") as log:
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=log, close_fds=True).returncode


if __name__ == "__main__":
    sys.exit(main())
