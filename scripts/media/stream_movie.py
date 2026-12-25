#!/usr/bin/env python3
"""Decode an imported Force Commander movie for the Windows playback probe."""

import gzip
import json
import shutil
import struct
import subprocess
import sys
import wave
from pathlib import Path


def main(source, snm, audio_path, volume, raw=False):
    media = Path(__file__).resolve().parents[2] / "tools/media"
    ffmpeg = media / "ffmpeg.exe" if media.is_dir() else shutil.which("ffmpeg")
    ffprobe = media / "ffprobe.exe" if media.is_dir() else shutil.which("ffprobe")
    if not ffmpeg or not ffprobe:
        raise ValueError("FFmpeg and FFprobe are required for movie playback")
    with gzip.open(source, "rb") as wrapped, snm.open("wb") as target:
        shutil.copyfileobj(wrapped, target, 1024 * 1024)
    info = subprocess.check_output([
        ffprobe, "-v", "error", "-f", "smush",
        "-show_entries", "stream=codec_type,width,height,r_frame_rate", "-of", "json", str(snm),
    ])
    streams = json.loads(info)["streams"]
    video = next((stream for stream in streams if stream["codec_type"] == "video"), {})
    if (video.get("width"), video.get("height"), video.get("r_frame_rate")) != (640, 480, "15/1"):
        raise ValueError("Expected 640x480 SMUSH video at 15 fps")
    command = [ffmpeg, "-nostdin", "-v", "error", "-xerror", "-f", "smush", "-i", str(snm)]
    samples = 0
    if any(stream["codec_type"] == "audio" for stream in streams):
        subprocess.run(command + [
            "-map", "0:a:0", "-ac", "2", "-ar", "22050", "-c:a", "pcm_s16le",
            "-af", f"volume={volume / 127}",
            "-f", "s16le" if raw else "wav", "-y", str(audio_path),
        ], check=True)
        if raw:
            samples, remainder = divmod(audio_path.stat().st_size, 4)
            if remainder:
                raise ValueError("Incomplete stereo PCM frame")
        else:
            # Archived hosts still request a WAVE file for PlaySound.
            with wave.open(str(audio_path), "rb") as wav:
                samples = wav.getnframes()
    sys.stdout.buffer.write(struct.pack("<I", samples))
    sys.stdout.buffer.flush()
    return subprocess.run(command + [
        "-map", "0:v:0", "-c:v", "rawvideo", "-pix_fmt", "bgra",
        "-fps_mode", "passthrough", "-f", "rawvideo", "pipe:1",
    ]).returncode


if __name__ == "__main__":
    sys.exit(main(*map(Path, sys.argv[1:4]), int(sys.argv[4]), sys.argv[5:] == ["--pcm"]))
