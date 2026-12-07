#!/usr/bin/env python3
"""
Encode the benchmark clips for all five codecs.

Extracts a clip, converts to 48 kHz mono, and encodes to FLAC, MP3, Opus, Vorbis,
and WAV, writing main/clip.{flac,mp3,opus,ogg,wav}. main/CMakeLists.txt embeds them
in the app with EMBED_FILES.

Requirements:
    - ffmpeg (command-line tool)
    - Python 3.9+

Usage:
    python convert_audio.py -i input.flac
    python convert_audio.py -i input.flac -s 60 -d 10
"""

import argparse
import os
import subprocess
import sys


CODECS = [
    {"name": "flac", "file": "clip.flac", "ffmpeg_args": ["-c:a", "flac"]},
    {"name": "mp3", "file": "clip.mp3", "ffmpeg_args": ["-c:a", "libmp3lame", "-b:a", "128k"]},
    {"name": "opus", "file": "clip.opus", "ffmpeg_args": ["-c:a", "libopus", "-b:a", "64k"]},
    {"name": "vorbis", "file": "clip.ogg", "ffmpeg_args": ["-c:a", "libvorbis", "-q:a", "4"]},
    {"name": "wav", "file": "clip.wav", "ffmpeg_args": ["-c:a", "pcm_s16le"]},
]


def encode_audio(input_path: str, output_path: str, start: float, duration: float,
                 ffmpeg_args: list[str]) -> None:
    """Encode a clip from the input file using ffmpeg."""
    cmd = [
        "ffmpeg", "-y",
        "-ss", str(start),
        "-t", str(duration),
        "-i", input_path,
        "-ac", "1",
        "-ar", "48000",
        *ffmpeg_args,
        output_path,
    ]
    subprocess.run(cmd, check=True, capture_output=True)


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Encode the benchmark clips for all five codecs"
    )
    parser.add_argument("-i", "--input", required=True, help="Input audio file")
    parser.add_argument(
        "-s", "--start", type=float, default=60.0,
        help="Start time in seconds (default: 60)"
    )
    parser.add_argument(
        "-d", "--duration", type=float, default=10.0,
        help="Clip duration in seconds (default: 10)"
    )
    parser.add_argument(
        "-o", "--output-dir", default="main",
        help="Output directory for the clips (default: main)"
    )

    args = parser.parse_args()

    if not os.path.exists(args.input):
        print(f"Error: Input file '{args.input}' not found", file=sys.stderr)
        sys.exit(1)

    os.makedirs(args.output_dir, exist_ok=True)

    print(f"Input: {args.input}")
    print(f"Clip: {args.start}s to {args.start + args.duration}s ({args.duration}s)")
    print(f"Output: 48 kHz mono, 16-bit\n")

    for codec in CODECS:
        clip_path = os.path.join(args.output_dir, codec["file"])

        print(f"Encoding {codec['name'].upper()}...")
        encode_audio(args.input, clip_path, args.start, args.duration, codec["ffmpeg_args"])
        size = os.path.getsize(clip_path)
        print(f"  {clip_path}: {size} bytes ({size / 1024:.1f} KB)")

    print("\nDone!")


if __name__ == "__main__":
    main()
