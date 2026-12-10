"""One versioned App Store smoke sweep. Runs on the host, never on a phone."""

import argparse
from base64 import b64decode
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import fcntl
import json
import os
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import time

TOOLS = Path(__file__).resolve().parent
REPO = TOOLS.parent


def inventory(root):
    entries = []
    for bundle in sorted(root.glob('*/x/Payload/*.app')):
        record = {'path': str(bundle.relative_to(root))}
        try:
            with (bundle / 'Info.plist').open('rb') as f:
                info = plistlib.load(f)
            record.update(id=info['CFBundleIdentifier'], version=info.get('CFBundleShortVersionString', ''),
                          build=info.get('CFBundleVersion', ''), executable=info['CFBundleExecutable'])
        except (OSError, KeyError, ValueError, plistlib.InvalidFileException) as e:
            record['error'] = str(e)
        entries.append(record)
    if not entries:
        raise ValueError(f'no extracted app versions below {root}')
    return entries


def run_app(job, out, apps, lsk):
    n, entry = job
    rel = Path(entry['path'])
    if len(rel.parts) != 4 or rel.parts[1:3] != ('x', 'Payload') or rel.suffix != '.app' or '..' in rel.parts:
        raise ValueError(f'invalid catalog path: {rel}')
    directory = out / f'{n:02d}-{rel.stem}'
    bundle = apps / rel
    receipt = dict(entry, run=directory.name)
    if entry.get('error') or not (bundle / entry['executable']).is_file():
        receipt['error'] = entry.get('error', 'bundle executable not staged')
        return receipt
    env = dict(os.environ, IOSWINE_LSK=str(lsk), QEMU_APP_BUNDLES=str(bundle.parent))
    with (out / (directory.name + '.txt')).open('wb') as log:
        admission_deadline = time.monotonic() + 120
        while True:
            proc = subprocess.run(['timeout', '-k', '8', '165', TOOLS / 'qemu-app.sh', '--generic', rel.stem, directory],
                                  env=env, stdout=log, stderr=subprocess.STDOUT)
            if proc.returncode != 75 or time.monotonic() >= admission_deadline:
                break
            time.sleep(2)
    receipt['rc'] = proc.returncode
    print(f'{directory.name}: exit {proc.returncode}', flush=True)
    return receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--inventory', type=Path, help='print versioned catalog JSON only')
    parser.add_argument('--report-only', type=Path, help='reanalyze an existing attempt without launching apps')
    parser.add_argument('--previous', type=Path, help='override the previous finished report.json')
    parser.add_argument('--out-root', type=Path, default=REPO / 'build/qemu-crawls')
    args = parser.parse_args()
    if args.inventory:
        print(json.dumps(inventory(args.inventory)))
        return 0
    from qemu_crawl_report import report
    if args.report_only:
        return report(args.report_only.resolve(), args.previous)
    root = args.out_root.resolve()
    root.mkdir(exist_ok=True, parents=True)
    with (root / '.campaign.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print('another campaign is active', file=sys.stderr)
            return 75
        runtime = Path(os.environ.get('QEMU_APP_RUNTIME', Path.home() / 'vendor-local/phonefree-runtime')).resolve()
        apps = runtime.parent / 'apps'
        catalog = os.environ.get('QEMU_CRAWL_CATALOG')
        entries = json.loads(b64decode(catalog)) if catalog else inventory(apps)
        if not entries:
            raise ValueError('empty app catalog')
        stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ-')
        out = Path(tempfile.mkdtemp(prefix=stamp, dir=root))
        previous = args.previous or (root / 'latest' / 'report.json')
        previous = str(previous.resolve()) if previous.is_file() else None
        if previous and not any(r['status'] != 'not run' for r in json.loads(Path(previous).read_text())['apps']):
            previous = None  # An entirely busy lane is not an app baseline.
        print(f'QEMU smoke: {out} ({len(entries)} versions, 4 slots)', flush=True)
        lsk = Path(os.environ.get('IOSWINE_LSK', REPO / 'build/libsystem_kernel.dylib'))
        if 'IOSWINE_LSK' not in os.environ:
            subprocess.run(['timeout', '150', 'make', '-s', '-j12', 'lsk'], cwd=REPO, check=True)
        subprocess.run(['timeout', '45', TOOLS / 'check_lsk.sh', lsk.resolve()], cwd=REPO, check=True)
        with lsk.open('rb') as f:
            if b'[crawl-ui] end=' not in f.read():
                raise ValueError(f'{lsk} lacks IOSWINE_CRAWL_UI instrumentation')
        pinned = out / 'libsystem_kernel.dylib'
        shutil.copyfile(lsk, pinned)
        (out / 'catalog.json').write_text(json.dumps({'apps': entries, 'previous': previous,
                                                     'apps_root': str(apps)}, indent=2) + '\n')
        with ThreadPoolExecutor(max_workers=4) as pool:
            jobs = list(pool.map(lambda job: run_app(job, out, apps, pinned), enumerate(entries, 1)))
        (out / 'jobs.json').write_text(json.dumps(jobs, indent=2) + '\n')
        status = report(out, args.previous)
        if any(j.get('rc') == 75 for j in jobs):
            return 75  # Keep the partial report without replacing the full comparison baseline.
        tmp = root / '.latest-next'
        tmp.unlink(missing_ok=True)
        tmp.symlink_to(out.name)
        tmp.replace(root / 'latest')
        return status


if __name__ == '__main__':
    sys.exit(main())
