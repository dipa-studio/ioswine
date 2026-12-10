#!/usr/bin/env python3
"""Verify one PlatformCTS guest log; reject truncated or inconsistent evidence."""
import argparse
from collections import Counter
from pathlib import Path
import re
import sys

CHECKS = ('uname_ios', 'dyld_sdk', 'thread_self_churn', 'thread_info_self', 'kevent_pipe',
          'notify_register', 'keychain_access_group', 'uttype_bundle_and_dyn', 'audiosession_latency',
          'necp_nw_path', 'xattr_fd', 'proc_pid_rusage', 'metal_device_and_lib', 'cadisplaylink_ticks',
          'scrollview_overscroll_bounce', 'tcc_devicecheck', 'tcc_appattest', 'tcc_notifications',
          'tcc_avcapture', 'tcc_localauth', 'tcc_contacts', 'tcc_storekit', 'tcc_corelocation_repeat',
          'tcc_att_async', 'tcc_photos_status_and_async', 'sigpipe_ignore', 'kevent_timer',
          'kevent_vnode', 'vm_read_and_fileport', 'kern_proc_pid_starttime')
ROW = re.compile(r'CTS_CHECK name=(\w+) status=(PASS|FAIL|SKIP) detail=(\S.*)')
SUMMARY = re.compile(r'CTS_SUMMARY pass=(\d+) fail=(\d+) skip=(\d+)')


def verify(text, only=None):
    expected = {only} if only else set(CHECKS)
    results = {}
    errors = []
    totals = None
    last_begin = None
    for line in text.splitlines():
        if not line.startswith('CTS_'):
            continue
        if totals is not None:
            errors.append('CTS record after summary')
            break
        if match := ROW.fullmatch(line):
            name, status, detail = match.groups()
            if name in results or name not in expected:
                errors.append(f'duplicate or unexpected result: {name}')
            results[name] = status
        elif match := SUMMARY.fullmatch(line):
            totals = tuple(map(int, match.groups()))
        elif match := re.fullmatch(r'CTS_BEGIN name=(\w+)', line):
            last_begin = match[1]
        else:
            errors.append(f'malformed record: {line}')
    missing = expected - results.keys()
    if missing:
        errors.append('missing results: ' + ', '.join(sorted(missing)))
    counts = Counter(results.values())
    if totals is None:
        errors.append(f'missing summary (last begin: {last_begin})')
    elif totals != tuple(counts[s] for s in ('PASS', 'FAIL', 'SKIP')):
        errors.append('summary disagrees with check records')
    if errors:
        return 2, '; '.join(errors)
    status = 1 if counts['FAIL'] else 3 if counts['SKIP'] else 0
    return status, 'CTS_SUMMARY pass=%d fail=%d skip=%d' % totals


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--only', choices=CHECKS)
    args = parser.parse_args(argv)
    try:
        status, message = verify(args.log.read_text(errors='replace'), args.only)
    except OSError as exc:
        status, message = 2, str(exc)
    print(message)
    return status


if __name__ == '__main__':
    sys.exit(main())
