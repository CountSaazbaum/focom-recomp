"""Read the project version or advance it once for a completed change."""
import argparse
from pathlib import Path
import re


VERSION_FILE = Path(__file__).resolve().parents[2] / "VERSION"


def validate(value):
    match = re.fullmatch(r"v1\.1\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})", value)
    if not match or max(map(int, match.groups())) > 65535:
        raise ValueError("Expected v1.1.FEATURE.FIX with Windows version fields in 0..65535")
    return value


def read_version(path=VERSION_FILE):
    return validate(path.read_text(encoding="ascii").strip())


def bump(change, path=VERSION_FILE):
    version = read_version(path)
    feature, fix = map(int, version.split(".")[2:])
    if change == "feature":
        feature, fix = feature + 1, 0
    elif change == "fix":
        fix += 1
    else:
        raise ValueError("Choose feature or fix")
    updated = validate(f"v1.1.{feature}.{fix}")
    path.write_text(updated + "\n", encoding="ascii", newline="\n")
    return updated


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("change", nargs="?", choices=("feature", "fix"))
    args = parser.parse_args()
    print(bump(args.change) if args.change else read_version())
