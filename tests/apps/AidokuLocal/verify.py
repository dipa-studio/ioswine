#!/usr/bin/env python3
"""Check a stopped Aidoku 0.9 home and portrait hostpresent shots of SignalBook.

First: capture pages 1 and 2, close the reader on 2, wait for the save, stop.
Restart: launch a new guest with the same home; capture 2 before any turn, then 3.
The caller records the launches and actions. PNGs identify visible pixels and
their order within one presenter, not guest process identity across launches.
"""

import argparse
from contextlib import closing
import os
from pathlib import Path
import re
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile

from make_book import PAGES


class NotMet(Exception):
    """Valid evidence does not show the requested milestone."""


def stamp(path):
    try:
        st = path.stat()
    except FileNotFoundError:
        return None
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


def copy_stores(support, scratch, names):
    # A stopped home (or a coherent offline capture) is required. SQLite must
    # never open the originals: even mode=ro can touch -shm, while immutable=1
    # on the main file alone misses committed WAL frames. Rebuild SHM privately.
    paths = [support / (name + suffix) for name in names for suffix in ('', '-wal', '-journal')]
    before = {path: stamp(path) for path in paths}
    for name in names:
        if before[support / name] is None:
            raise ValueError(f'missing store: {support / name}')
    for path, state in before.items():
        if state is not None:
            shutil.copyfile(path, scratch / path.name)
    if any(stamp(path) != state for path, state in before.items()):
        raise ValueError('store changed during copy; stop the guest and capture again')


def row(db, label, sql, params=()):
    rows = db.execute(sql, params).fetchmany(2)
    if len(rows) != 1:
        raise NotMet(f'{label}: {"multiple matches" if rows else "no match"}')
    return rows[0]


def check_home(home, stage):
    # 0.9.xcdatamodel: only Source belongs to Local; the other entities belong
    # to Cloud (Aidoku.sqlite). Both captured SQLite files contain both schemas.
    stores = ['Local.sqlite'] if stage == 'source' else ['Local.sqlite', 'Aidoku.sqlite']
    scratch = Path(os.environ.get('TMPDIR') or Path.cwd()).resolve()
    if scratch.is_relative_to(home.resolve()):
        raise ValueError('set TMPDIR to a writable directory outside the captured home')
    with tempfile.TemporaryDirectory(prefix='aidoku-check-', dir=scratch) as directory:
        private = Path(directory)
        copy_stores(home / 'Library/Application Support', private, stores)
        with closing(sqlite3.connect(private / 'Local.sqlite')) as db:
            row(db, 'Local.sqlite local source', "SELECT Z_PK FROM ZSOURCE WHERE ZID = 'local'")
            print('Local.sqlite: ZSOURCE local')
        if stage == 'source':
            return
        with closing(sqlite3.connect(private / 'Aidoku.sqlite')) as db:
            manga, = row(db, 'Aidoku.sqlite SignalBook series', """
                SELECT Z_PK FROM ZMANGA
                WHERE ZSOURCEID = 'local' AND ZID = 'SignalBook' AND ZTITLE = 'SignalBook'""")
            print('Aidoku.sqlite: ZMANGA local/SignalBook')
            chapter, = row(db, 'linked chapter 1 archive', """
                SELECT c.ZID FROM ZCHAPTER AS c
                JOIN ZLOCALFILEINFO AS f ON f.Z_PK = c.ZFILEINFO
                WHERE c.ZMANGA = ? AND c.ZSOURCEID = 'local' AND c.ZMANGAID = 'SignalBook'
                  AND length(c.ZID) > 0 AND c.ZCHAPTER = 1
                  AND f.ZPATH = 'Local/SignalBook/Chapter-01.cbz'""", (manga,))
            print(f'Aidoku.sqlite: ZCHAPTER {chapter}, Local/SignalBook/Chapter-01.cbz')
            if stage != 'chapter':
                # ReaderViewController.loadCurrentChapter looks up the three
                # string IDs. The optional chapter relationship and ZTOTAL are
                # not resume criteria: dismissal can save a page without total.
                progress, completed, total = row(db, 'SignalBook chapter history', """
                    SELECT ZPROGRESS, ZCOMPLETED, ZTOTAL FROM ZHISTORY
                    WHERE ZSOURCEID = 'local' AND ZMANGAID = 'SignalBook' AND ZCHAPTERID = ?""", (chapter,))
                print(f'Aidoku.sqlite: ZHISTORY progress={progress} completed={completed} total={total}')
                if stage == 'restart':
                    # Page 3 can mark the chapter complete before dismissal
                    # updates progress. The original page-2 save was checked
                    # at the end of the first run.
                    if progress not in (2, 3):
                        raise NotMet('expected retained page 2 or subsequent page 3 history')
                elif (progress, completed) != (2, 0):
                    raise NotMet('expected unfinished progress on page 2')


def page_shape(pixels, height, number):
    # Sample interiors of every 8x8 digit cell and its surrounding margins
    # (fixture coordinates 48x72). Search centered, nearly full-width pages;
    # bars can displace the aspect-fitted page vertically. Background alone,
    # including an auto-colored reader backdrop, gives no match for the digit.
    background, ink, digit = PAGES[number - 1]
    palette = [tuple(bytes.fromhex(color)) for color in (background, ink)]
    labels = bytearray()
    for r, g, b, a in struct.iter_unpack('4B', pixels):
        label = 2
        if a >= 240:
            for index, (cr, cg, cb) in enumerate(palette):
                if max(abs(r - cr), abs(g - cg), abs(b - cb)) <= 32:
                    label = index
                    break
        labels.append(label)

    pattern = ['00000', *['0' + line + '0' for line in digit], '00000']
    for width in (96, 92):  # sampled screenshot width is 96
        samples = []
        for y, line in zip((5, 20, 28, 36, 44, 52, 67), pattern):
            for x, bit in zip((3, 16, 24, 32, 45), line):
                for offset in (-2, 2):
                    col = int(48 + (x + offset - 24) * width / 48)
                    dy = int((y + offset) * width / 48)
                    samples.append((96 * dy + col, int(bit)))
        page_height = width * 3 // 2
        margin = (height - page_height) // 2
        first_top = max(0, margin - height // 10)
        last_top = min(height - page_height, margin + height // 10)
        for top in range(first_top, last_top + 1):
            if all(labels[top * 96 + offset] == bit for offset, bit in samples):
                return True
    return False


def check_page(path, number):
    if not path.is_file():
        raise ValueError(f'missing PNG: {path}')
    cmd = ['magick', '-regard-warnings', '-limit', 'width', '4096', '-limit', 'height', '4096',
           'png:' + str(path.resolve()), '-format', '%w %h %[ioswine.present]\\n', '-write', 'info:-',
           '-sample', '96x', '-depth', '8', 'rgba:-']
    decoded = subprocess.run(cmd, capture_output=True, timeout=15)
    header, _, pixels = decoded.stdout.partition(b'\n')
    match = re.fullmatch(rb'([0-9]+) ([0-9]+) ([1-9][0-9]{0,19}):([0-9]{1,20})', header)
    if decoded.returncode or not match:
        raise ValueError(f'{path}: expected hostpresent shot PNG with ioswine.present=session:frame')
    width, original_height, session, frame = map(int, match.groups())
    height = (original_height * 96 + width // 2) // width
    if width < 320 or not 144 <= height <= 288 or len(pixels) != 96 * height * 4:
        raise ValueError(f'{path}: expected one portrait presenter frame of at least 320 px width')
    if not page_shape(pixels, height, number):
        raise NotMet(f'{path}: no full-width SignalBook page {number} in reader position')
    print(f'{path}: page {number}, presenter {session}:{frame}')
    return session, frame


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                     epilog='Exit: 0 matched; 1 milestone not met; 2 unusable input or invocation.')
    stages = parser.add_subparsers(dest='stage', required=True)
    for name in ('source', 'chapter', 'saved-2', 'first', 'restart'):
        stage = stages.add_parser(name)
        stage.add_argument('home', type=Path, help='stopped guest home, including committed SQLite sidecars')
        if name in ('first', 'restart'):
            stage.add_argument('shots', type=Path, nargs=2, help='first: page 1 then 2; restart: resumed 2 then 3')
    stage = stages.add_parser('page', help='test one shot independently of database progress')
    stage.add_argument('number', type=int, choices=(1, 2, 3))
    stage.add_argument('shot', type=Path)
    args = parser.parse_args()
    try:
        if args.stage == 'page':
            check_page(args.shot, args.number)
        else:
            check_home(args.home, args.stage)
        if args.stage in ('first', 'restart'):
            pages = (1, 2) if args.stage == 'first' else (2, 3)
            (a, first), (b, second) = [check_page(path, number) for path, number in zip(args.shots, pages)]
            if a != b or second <= first:
                raise NotMet('expected two ordered frames from one presenter session within this pass')
    except NotMet as exc:
        print(f'FAIL: {exc}', file=sys.stderr)
        return 1
    except (ValueError, OSError, sqlite3.Error, subprocess.TimeoutExpired) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        return 2
    print(f'PASS: {args.stage}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
