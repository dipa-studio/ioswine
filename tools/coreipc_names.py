#!/usr/bin/env python3
"""Name CoreIPC#<id> trace lines and summarize where a WebKit page load stops.

The relay trace (IOSWINE_WEBKIT_REPLY_TRACE=1, or a root-owned
/data/local/tmp/ioswine/debug-webkit for launcher runs) prints
`[webkit] relay rx <name|CoreIPC#id> from pid=A to pid=B ...`. The lsk names
only the load/paint chain; this tool names every id from the pinned 23G90
`IPC::Detail::messageDescriptions` table (0x1e6a70780, 24-byte entries) and
caches the table under build/coreipc/ (nothing from the cache is committed).

  tools/coreipc_names.py LOG                 # milestone summary per process pair
  tools/coreipc_names.py LOG --annotate      # every relay line, named
"""
import argparse
import collections
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

REPO = Path(__file__).resolve().parents[1]
DSC_LEAF = 'vendor-local/23G90__iPhone17,3/dyld_shared_cache_arm64e'
CACHE = REPO/'build/coreipc/names-23G90.json'
TABLE, ENTRY, COUNT, BASE = 0x1e6a70780, 24, 4459, 0x180000000

LINE = re.compile(r'\[webkit\] relay rx (\S+) from pid=(\d+) to pid=(\d+)(.*)')
# Load/paint chain in order; the first missing step is where a page stops.
MILESTONES = (
    ('WebPage_LoadRequest', 'UI asked WebContent to load a URL'),
    ('WebPage_LoadData', 'UI asked WebContent to load an HTML string'),
    ('WebPageProxy_DecidePolicyForNavigationActionAsync', 'WebContent asked for the navigation policy'),
    ('WebPageProxy_DecidePolicyForNavigationActionAsyncReply', 'UI allowed the navigation'),
    ('WebPageProxy_DidStartProvisionalLoadForFrame', 'provisional load started'),
    ('NetworkConnectionToWebProcess_ScheduleResourceLoad', 'WebContent handed a resource to Networking'),
    ('WebResourceLoader_WillSendRequest', 'Networking reported a redirect'),
    ('WebResourceLoader_DidReceiveResponse', 'Networking got an HTTP response'),
    ('WebResourceLoader_DidReceiveData', 'Networking delivered body bytes'),
    ('WebResourceLoader_DidFinishResourceLoad', 'Networking finished a resource'),
    ('WebResourceLoader_DidFailResourceLoad', 'Networking failed a resource'),
    ('WebPageProxy_DecidePolicyForResponse', 'WebContent asked for the response policy'),
    ('WebPageProxy_DidCommitLoadForFrame', 'navigation committed'),
    ('WebPageProxy_DidCreateSubframe', 'a subframe (iframe) was created'),
    ('WebPageProxy_DidFirstLayoutForFrame', 'first layout'),
    ('RemoteLayerTreeDrawingAreaProxy_CommitLayerTree', 'WebContent committed a layer tree'),
    ('WebPageProxy_DidFinishLoadForFrame', 'load finished'),
    ('WebPageProxy_DidFailProvisionalLoadForFrame', 'provisional load failed'),
    ('WebPageProxy_DidFailLoadForFrame', 'load failed'),
    ('WebProcessProxy_CreateGPUProcessConnection', 'WebContent asked for a GPU process (we never spawn one)'),
    ('WebProcess_PrepareToSuspend', 'UI suspended WebContent (ProcessThrottler)'),
    ('NetworkProcess_PrepareToSuspend', 'UI suspended Networking (ProcessThrottler)'),
)


def load_names():
    if CACHE.is_file():
        return {int(k): v for k, v in json.loads(CACHE.read_text()).items()}
    # vendor-local/ lives in the main checkout, not in worktrees.
    common = subprocess.run(['git', '-C', str(REPO), 'rev-parse', '--path-format=absolute', '--git-common-dir'],
                            capture_output=True, text=True, timeout=30).stdout.strip()
    DSC = next((d/DSC_LEAF for d in (REPO, Path(common).parent if common else REPO) if (d/DSC_LEAF).is_file()), None)
    if not DSC:
        sys.exit(f'{DSC_LEAF} missing: cannot decode the 23G90 message table')

    def dump(addr, size):
        out = subprocess.run(['ipsw', 'dyld', 'dump', str(DSC), hex(addr), '-s', str(size), '-b'],
                             check=True, capture_output=True, timeout=300).stdout
        if len(out) != size:
            sys.exit(f'ipsw dyld dump {hex(addr)}: got {len(out)} of {size} bytes')
        return out

    table = dump(TABLE, ENTRY * COUNT)
    entries = []
    for i in range(COUNT):
        pointer, length = struct.unpack_from('<QQ', table, i * ENTRY)
        entries.append(((pointer & 0x3ffffffff) + BASE, length))  # slide info v5: low 34 bits = cache offset
    low = min(a for a, _ in entries)
    high = max(a + n for a, n in entries)
    strings = dump(low, high - low)
    names = {i: strings[a - low:a - low + n].rstrip(b'\0 ').decode() for i, (a, n) in enumerate(entries)}
    if names.get(1815) != 'RemoteLayerTreeDrawingAreaProxy_CommitLayerTree':
        sys.exit('unexpected message table layout (id 1815 is not CommitLayerTree)')
    CACHE.parent.mkdir(parents=True, exist_ok=True)
    CACHE.write_text(json.dumps(names, indent=0) + '\n')
    return names


def name_of(token, names):
    if token.startswith('CoreIPC#') and token[8:].isdigit():
        return names.get(int(token[8:]), token)
    return token


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('log', type=Path)
    parser.add_argument('--annotate', action='store_true', help='print every relay line with its message name')
    args = parser.parse_args()
    names = load_names()
    roles = {}
    events = []
    for raw in args.log.read_bytes().decode('utf-8', 'replace').splitlines():
        if m := re.match(r'\[webkit\] spawned (\w+) pid=(\d+)', raw):
            roles[m.group(2)] = m.group(1)
        if m := LINE.match(raw):
            events.append((name_of(m.group(1), names), m.group(2), m.group(3), m.group(4)))
    who = lambda pid: f'{roles.get(pid, "UI?")}:{pid}'
    if args.annotate:
        for name, src, dst, rest in events:
            t = re.search(r't_ms=(\d+)', rest)
            print(f'{t.group(1) if t else "-":>10} {who(src):>18} -> {who(dst):<18} {name}')
        return 0
    seen = collections.Counter(name for name, *_ in events)
    print(f'{len(events)} relay messages, processes: ' +
          ', '.join(f'{r}:{p}' for p, r in sorted(roles.items(), key=lambda x: int(x[0]))))
    for name, meaning in MILESTONES:
        print(f'{seen[name]:6d}  {name:58s} {meaning}')
    last = {}
    for name, src, dst, _ in events:
        last[(src, dst)] = name
    print('last message per direction:')
    for (src, dst), name in sorted(last.items()):
        print(f'  {who(src):>18} -> {who(dst):<18} {name}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
