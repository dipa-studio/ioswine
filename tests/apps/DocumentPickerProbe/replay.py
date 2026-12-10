"""Lead PC acceptance, from the repository root with the 23G90 runtime staged."""
import os
from pathlib import Path
import re
import subprocess
import tempfile


def capture(directory, fallback, actions):
    env = dict(os.environ, QID=f"{directory.parent.name}-{directory.name}", QCARENDER="0",
               QEXE=str(Path("build/tests/apps/DocumentPickerProbe.app").resolve()),
               IOSWINE_LSK=str(Path("build/libsystem_kernel.dylib").resolve()),
               IOSWINE_SYSROOT=str(Path("build/sysroot-23G90").resolve()),
               IOSWINE_FILES_PLACEHOLDER=fallback,
               QEMU_PLUGIN=str(Path("build/document-picker/branch-trace.so").resolve()))
    subprocess.run(["tools/qtap", str(directory), *actions], check=True, env=env)
    return (directory / "q.log").read_text(errors="replace")


def require_count(log, marker, expected):
    count = log.count(marker)
    if count != expected:
        raise SystemExit(f"Expected {expected} × {marker!r}; observed {count}. Inspect q.log and shots.")


def check_branch(log, opens):
    require_count(log, "[files-pc] 23G90 cache verified", 1)
    require_count(log, " lookup-Files-extension\n", 1)
    for site in ("factory-asks-serviceExtension", "nil-extension-branch", "send-nil-extension-error",
                 "DOCRemoteContainer-displayError:return", "browser-stores-container"):
        require_count(log, " " + site + "\n", opens)
    require_count(log, " non-nil-extension-instantiate\n", 0)
    require_count(log, " display-remote-after-success\n", 0)
    require_count(log, " callDelegateWithSelectedURLsAndDismiss:\n", 0)
    require_count(log, "DocumentPickerProbe: pick=", 0)


def main():
    out = Path(tempfile.mkdtemp(prefix="files-", dir="build")).resolve()
    print(f"Files captures: {out}", flush=True)
    open_files = "tap 720 500"
    off = capture(out / "off", "0", ["shot", open_files, "wait-render DocumentPickerProbe: sheetCenter=", "shot"])
    check_branch(off, 1)
    require_count(off, "local Cancel added", 0)
    require_count(off, " _didTapCancel\n", 0)
    center = re.search(r"DocumentPickerProbe: sheetCenter=([0-9.]+),([0-9.]+)", off)
    if not center or not all(0 < float(n) < 1 for n in center.groups()):
        raise SystemExit("No attached picker center in the off run; see off/q.log.")
    x, y = (round(float(n) * size) for n, size in zip(center.groups(), (1440, 3200)))
    actions = ["shot"]
    for i in range(1, 4):
        actions += [open_files, "wait-render local Cancel added", "shot", f"tap {x} {y}",
                    "wait-render nav top=DocumentProbePage prev=UIDocumentPickerViewController",
                    "tap 720 1600", f"wait-render DocumentPickerProbe: presenterTap={i} ", "shot"]
    actions += ["tap 720 2700", "wait-render DocumentPickerProbe: unrelated alert presented", "shot"]
    on = capture(out / "on", "1", actions)
    check_branch(on, 3)
    for marker, expected in (("local Cancel added", 3), (" _didTapCancel\n", 3), (" cancel-auto-dismiss\n", 3),
                             (" tellDelegateDocumentPickerWasCancelled\n", 3),
                             (" send-documentPickerWasCancelled:\n", 2), ("DocumentPickerProbe: cancel=", 2),
                             ("DocumentPickerProbe: unrelated alert requested", 1),
                             ("DocumentPickerProbe: unrelated alert presented", 1)):
        require_count(on, marker, expected)
    for i, (copy, multiple, delegate, before, after) in enumerate(((1, 0, 1, 0, 1), (0, 1, 1, 1, 2),
                                                                   (1, 0, 0, 2, 2)), start=1):
        require_count(on, f"DocumentPickerProbe: initialized=1 open={i}\n", 1)
        require_count(on, f"DocumentPickerProbe: presented={i}\n", 1)
        require_count(on, f"DocumentPickerProbe: open={i} asCopy={copy} multiple={multiple} delegate={delegate} "
                          f"cancels={before} picks=0\n", 1)
        if delegate:
            require_count(on, f"DocumentPickerProbe: cancel={after} open={i} current=1\n", 1)
        require_count(on, f"DocumentPickerProbe: presenterTap={i} open={i} modal=0 cancels={after} picks=0\n", 1)
    print("Branch, cancel, nil-delegate and presenter-tap logs passed. Inspect the off/on frames for visible controls.")


if __name__ == "__main__":
    main()
