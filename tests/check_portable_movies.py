"""Compare decoded movies by digest without storing frames or player data in Git."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def digest(movie, package):
    with tempfile.TemporaryDirectory(prefix="focom-movie-") as work:
        folder = Path(work)
        command = [package / "tools/python/python.exe", "-I", "-B",
                   package / "scripts/media/stream_movie.py", movie, folder / "movie.snm",
                   folder / "audio.pcm", "82", "--pcm"]
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              creationflags=subprocess.CREATE_NO_WINDOW) as child:
            video = hashlib.sha256()
            header = child.stdout.read(4)
            size = 0
            while payload := child.stdout.read(1024**2):
                size += len(payload)
                video.update(payload)
            error = child.stderr.read()
            if child.wait() or len(header) != 4:
                raise RuntimeError(error.decode("utf-8", errors="replace")[-512:])
        samples, = struct.unpack("<I", header)
        sound = folder / "audio.pcm"
        audio = None
        if samples:
            if samples * 4 != sound.stat().st_size:
                raise ValueError("Unexpected stereo sample count")
            with sound.open("rb") as stream:
                audio = hashlib.file_digest(stream, "sha256").hexdigest()
        frames, extra = divmod(size, 640 * 480 * 4)
        if extra or not frames:
            raise ValueError("Missing or incomplete video frame")
        with movie.open("rb") as stream:
            key = hashlib.file_digest(stream, "sha256").hexdigest()
        return dict(source=key, frames=frames, samples=samples, bgra=video.hexdigest(), pcm=audio)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("movies", nargs="+", type=Path)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--reference", type=Path)
    args = parser.parse_args()
    files = [m for folder in args.movies for m in sorted(folder.glob("*.znm"))]
    if not files or not (args.package / "tools/media/ffmpeg.exe").is_file():
        raise ValueError("Missing test movies or packaged FFmpeg")
    results = []
    with ThreadPoolExecutor(2) as pool:
        for report in pool.map(lambda m: digest(m, args.package.resolve()), files):
            results.append(report)
            print(f"{len(results)}/{len(files)}", flush=True)
    args.report.write_text(json.dumps(results, indent=2), encoding="ascii")
    print(len(results), "movies,", sum(x["frames"] for x in results), "frames,",
          sum(x["samples"] for x in results), "stereo samples")
    if args.reference:
        old = json.loads(args.reference.read_text(encoding="ascii"))
        if old != results:
            raise ValueError("Decoded output differs from reference")


if __name__ == "__main__":
    main()
