"""Make an eight-second numbered H.264/AAC MP4 without downloading any media."""

import argparse
from pathlib import Path
import subprocess
import tempfile


DEFAULT_CLIP = Path(__file__).resolve().parents[3] / "build/VideoProbe/clock.mp4"
WIDTH, HEIGHT = 640, 360
FPS, SECONDS = 12, 8
CELL = 40
# Each glyph is three cells wide and five cells high. No system font needed.
DIGITS = (
    "111 101 101 101 111", "010 110 010 010 111", "111 001 111 100 111",
    "111 001 111 001 111", "101 101 111 001 001", "111 100 111 001 111",
    "111 100 111 101 111", "111 001 001 001 001", "111 101 111 101 111",
    "111 101 111 001 111",
)


def rectangle(frame, x, y, width, height, color):
    row = bytes(color) * width
    for line in range(y, y + height):
        start = (WIDTH * line + x) * 3
        frame[start:start + len(row)] = row


def draw(number):
    frame = bytearray(bytes((15, 34, 49)) * (WIDTH * HEIGHT))
    if number % (2 * FPS) < FPS // 2:
        rectangle(frame, 0, 0, WIDTH, 40, (255, 202, 40))
    for column, digit in enumerate(f"{number:02d}"):
        left = 180 + column * 4 * CELL
        for y, row in enumerate(DIGITS[int(digit)].split()):
            for x, bit in enumerate(row):
                if bit == "1":
                    rectangle(frame, left + x * CELL, 80 + y * CELL, CELL, CELL, (248, 248, 248))
    return frame


def generate(output):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        encoded = Path(tmp) / "clock.mp4"
        audio = rf"aevalsrc=0.125*sin(2*PI*440*t)*lt(mod(t\,2)\,0.5):s=48000:d={SECONDS}"
        cmd = [
            "ffmpeg", "-nostdin", "-v", "error", "-filter_threads", "1",
            "-f", "rawvideo", "-pixel_format", "rgb24", "-video_size", f"{WIDTH}x{HEIGHT}",
            "-framerate", str(FPS), "-i", "pipe:0", "-f", "lavfi", "-i", audio,
            "-map", "0:v", "-map", "1:a", "-c:v", "libx264", "-threads:v", "1",
            "-pix_fmt", "yuv420p", "-profile:v", "baseline", "-level:v", "3.0",
            "-g", str(FPS), "-sc_threshold", "0", "-crf", "18",
            "-c:a", "aac", "-profile:a", "aac_low", "-b:a", "64k", "-threads:a", "1",
            "-map_metadata", "-1", "-movflags", "+faststart", str(encoded),
        ]
        with subprocess.Popen(cmd, stdin=subprocess.PIPE) as encoder:
            for number in range(FPS * SECONDS):
                encoder.stdin.write(draw(number))
            encoder.stdin.close()
            if encoder.wait():
                raise subprocess.CalledProcessError(encoder.returncode, cmd)
        encoded.replace(output)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", nargs="?", type=Path, default=DEFAULT_CLIP)
    args = parser.parse_args()
    generate(args.output)
    print(args.output)
