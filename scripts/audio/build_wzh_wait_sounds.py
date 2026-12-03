#!/usr/bin/env python3
"""Cut the approved waiting sounds into 16 kHz signed 8-bit mono PCM."""

import argparse
import array
import math
from pathlib import Path
import subprocess
import sys


RATE = 16_000
OUTPUT = Path(__file__).resolve().parents[2] / "main/assets/wzh_sounds"
CUTS = {
    "wait_dinosaur": ((0, 0.90, 1.50), (1, .34, .85), (1, .93, 1.34)),
    "wait_panda": ((2, .97, 1.58), (2, 2.59, 3.12), (2, 4.08, 4.68)),
}


def decode(path):
    pcm = array.array("f")
    pcm.frombytes(subprocess.check_output([
        "ffmpeg", "-v", "error", "-nostdin", "-i", str(path),
        "-ac", "1", "-ar", str(RATE), "-f", "f32le", "pipe:1",
    ]))
    if sys.byteorder != "little":
        pcm.byteswap()
    return pcm


def cut(source, start, stop):
    first = round(start * RATE)
    last = round(stop * RATE)
    if last > len(source):
        raise ValueError(f"Reference is shorter than {stop:.2f} seconds")
    pcm = source[first:last]
    attack = round(.040 * RATE)
    release = round(.100 * RATE)
    for i in range(attack):
        pcm[i] *= (1 - math.cos(math.pi * i / (attack - 1))) / 2
    for i in range(release):
        pcm[-1 - i] *= (1 - math.cos(math.pi * i / (release - 1))) / 2
    peak = max(map(abs, pcm))
    rms = math.sqrt(sum(sample * sample for sample in pcm) / len(pcm))
    if not math.isfinite(rms) or rms < 1e-4:
        raise ValueError("Reference excerpt is missing audible PCM")
    gain = min(10 ** (-32 / 20) / rms, 10 ** (-19 / 20) / peak)
    # Store the full 8-bit range. Firmware applies the cue's quiet playback gain.
    return array.array("b", (round(sample * gain * 32768 / 32) for sample in pcm)).tobytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dinosaur_flac", type=Path)
    parser.add_argument("elevenlabs_mp3", type=Path)
    parser.add_argument("panda_opus", type=Path)
    parser.add_argument("--output", type=Path, default=OUTPUT)
    args = parser.parse_args()
    sources = [decode(args.dinosaur_flac), decode(args.elevenlabs_mp3),
               decode(args.panda_opus)]
    for bank, cuts in CUTS.items():
        directory = args.output / bank
        directory.mkdir(parents=True, exist_ok=True)
        for index, (source, start, stop) in enumerate(cuts, 1):
            data = cut(sources[source], start, stop)
            (directory / f"conversation_wait_{index}.pcm").write_bytes(data)


if __name__ == "__main__":
    main()
