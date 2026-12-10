"""Prepare the finite phone listener's table from the same routes as the PC replay."""
from pathlib import Path
import sys

from generate import generate
from server import MAX_BYTES, playback_routes


def stage(directory, port=18780):
    directory.mkdir(mode=0o700)
    clip = directory / 'clock.mp4'
    generate(clip)
    media = clip.read_bytes()
    if not 0 < len(media) <= MAX_BYTES:
        raise ValueError('unexpected encoded clip size')
    with (directory / 'routes').open('x') as table:
        for i, (path, (status, mime, body)) in enumerate(playback_routes(port, media).items()):
            asset = clip.name if path == '/clock.mp4' else f'body-{i}'
            if asset != clip.name:
                (directory / asset).write_bytes(body)
            print(path, status, mime, asset, file=table)


if __name__ == '__main__':
    stage(Path(sys.argv[1]))
