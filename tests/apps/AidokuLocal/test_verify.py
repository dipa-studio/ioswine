#!/usr/bin/env python3
"""Host controls. Pass the 077-done-trace capture directory (with home/ and run/)."""

import argparse
from contextlib import closing
from hashlib import sha256
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
from zipfile import ZipFile


VERIFY = Path(__file__).with_name('verify.py').resolve()


def fingerprint(support):
    return {p.name: (sha256(p.read_bytes()).digest(), p.stat().st_mtime_ns, p.stat().st_ctime_ns)
            for p in support.glob('*.sqlite*')}


def check(expected, stage, target, *shots):
    support = target / 'Library/Application Support' if stage != 'page' else None
    before = fingerprint(support) if support else None
    result = subprocess.run([sys.executable, '-B', VERIFY, stage, target, *shots], capture_output=True, text=True)
    if support and before != fingerprint(support):
        raise AssertionError('verifier changed an original SQLite file or sidecar')
    if result.returncode != expected:
        raise AssertionError(f'{stage} {shots}: expected {expected}, got {result.returncode}\n'
                             f'{result.stdout}{result.stderr}')


def controls(capture, work):
    support = Path('Library/Application Support')
    home = work / 'home'
    (home / support).mkdir(parents=True)
    captured = capture / 'home'
    check(1, 'source', captured)  # untouched 077 setup, despite CBZ and cover already being present
    check(2, 'source', home)      # missing SQLite is different from a valid empty store

    # Create disposable, schema-only controls from the captured v0.9 databases.
    # Neither app home is opened for SQL writes by the verifier. No real run is
    # driven by these deliberately hand-made positive/negative control rows.
    for filename in ('Local.sqlite', 'Aidoku.sqlite'):
        original = captured / support / filename
        if any(original.with_name(filename + ext).exists() for ext in ('-wal', '-journal')):
            raise ValueError('schema control expects the checkpointed 077 capture')
        with closing(sqlite3.connect(original.as_uri() + '?mode=ro&immutable=1', uri=True)) as src:
            tables = src.execute("SELECT sql FROM sqlite_master WHERE type = 'table'").fetchall()
        with closing(sqlite3.connect(home / support / filename)) as db:
            for sql, in tables:
                db.execute(sql)
            db.execute('PRAGMA journal_mode=WAL')

    def shot(name, image, frame, scale='360x540', shift=0):
        path = work / (name + '.png')
        subprocess.run(['magick', image, '-resize', scale, '-gravity', 'center', '-background', '#121212',
                        '-extent', f'360x800+0{shift:+d}', '-set', 'ioswine.present', f'1:{frame}', path], check=True)
        return path

    fixture = captured / 'Documents/Local/SignalBook'
    with ZipFile(fixture / 'Chapter-01.cbz') as book:
        images = []
        for number in (1, 2, 3):
            name = f'{number:03d}.png'
            image = work / name
            image.write_bytes(book.read(name))
            images.append(image)
    one = shot('one', images[0], 17)
    two = shot('two', images[1], 21, shift=18)
    resumed = shot('resumed', images[1], 5, shift=-28)
    three = shot('three', images[2], 9)
    thumbnail = shot('thumbnail', fixture / 'cover.png', 17, scale='128x192')
    large_cover = shot('large-cover', fixture / 'cover.png', 17, scale='306x459')
    # Wrong digit with the correct page-2 palette; a color-coverage test would pass.
    wrong = work / 'wrong.png'
    subprocess.run(['magick', three, '-fuzz', '3%', '-fill', '#173284', '-opaque', '#bf264e',
                    '-set', 'ioswine.present', '1:21', wrong], check=True)

    # Hold the two writers open: every accepted row is committed but still in
    # WAL. Hash + timestamps also catch reads that rewrite an existing SHM.
    with closing(sqlite3.connect(home / support / 'Local.sqlite')) as local, \
            closing(sqlite3.connect(home / support / 'Aidoku.sqlite')) as aidoku:
        aidoku.execute("INSERT INTO ZSOURCE (ZID) VALUES ('local')")  # wrong store
        aidoku.commit()
        check(1, 'source', home)
        local.execute("INSERT INTO ZSOURCE (ZID) VALUES ('local')")
        local.commit()
        check(0, 'source', home)
        check(1, 'chapter', home)
        aidoku.execute("INSERT INTO ZMANGA (Z_PK, ZID, ZSOURCEID, ZTITLE) VALUES (5,'SignalBook','local','SignalBook')")
        aidoku.execute("INSERT INTO ZLOCALFILEINFO (Z_PK,ZPATH) VALUES (1,'Local/SignalBook/Other.cbz')")
        aidoku.execute("""INSERT INTO ZCHAPTER (ZID,ZMANGAID,ZSOURCEID,ZCHAPTER,ZMANGA,ZFILEINFO)
                          VALUES ('test-chapter','SignalBook','local',1,5,1)""")
        aidoku.commit()
        check(1, 'chapter', home)
        aidoku.execute("UPDATE ZLOCALFILEINFO SET ZPATH = 'Local/SignalBook/Chapter-01.cbz'")
        aidoku.execute("""INSERT INTO ZHISTORY (ZCHAPTERID,ZMANGAID,ZSOURCEID,ZPROGRESS,ZCOMPLETED,ZTOTAL)
                          VALUES ('other','SignalBook','local',2,0,0)""")
        aidoku.commit()
        check(0, 'chapter', home)
        check(1, 'saved-2', home)
        aidoku.execute("UPDATE ZHISTORY SET ZCHAPTERID = 'test-chapter', ZCOMPLETED = 1")
        aidoku.commit()
        check(1, 'saved-2', home)
        aidoku.execute('UPDATE ZHISTORY SET ZCOMPLETED = 0')
        aidoku.commit()
        for filename in ('Local.sqlite', 'Aidoku.sqlite'):
            for ext in ('-wal', '-shm'):
                assert (home / support / (filename + ext)).stat().st_size > 0
        check(0, 'first', home, one, two)
        check(1, 'page', '1', capture / 'run/setup.png')
        check(1, 'page', '1', thumbnail)
        check(1, 'page', '1', large_cover)
        check(2, 'page', '1', fixture / 'cover.png')
        check(1, 'page', '2', wrong)
        check(1, 'first', home, one, resumed)  # right page, stale frame
        check(0, 'restart', home, resumed, three)  # fresh presenter may restart its counter at 0
        aidoku.execute('UPDATE ZHISTORY SET ZPROGRESS = 3, ZCOMPLETED = 1')
        aidoku.commit()
        check(0, 'restart', home, resumed, three)
        check(1, 'first', home, one, two)
    check(0, 'restart', home, resumed, three)  # checkpointed home: do not create new SHM/WAL here either


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='aidoku-controls-', dir=Path.cwd()) as temp:
        controls(args.capture.resolve(), Path(temp))
    print('PASS: real empty setup; linked chapter/history; WAL and checkpointed stores untouched; page controls')
