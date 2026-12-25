"""Read optional launcher artwork and cues from a verified CD 1 without running it."""
import argparse
import hashlib
import sys
from pathlib import Path
from cd_image import DATA_SECTOR, Mode1View

# The two tested editions store identical files at different sector addresses.
FILES = {
    "BACK.WAV": (5350, "a4398ffd5aa9bbe6e74b8d7ba894396d603dc40b2ecaf4beaf2ab3b744991848"),
    "CLICK.WAV": (2780, "578507dca88f26df6553cb3338c6eb4b45b537970cae896f177df6fd8ad880d4"),
    "FOCOMG.BMP": (271844, "259baecde233fe1d82cd5ed7b2d34f7b9d8cddb64a9edb825df14ad84f23b999"),
    "HOVER.WAV": (348, "b1a54a38ba2e8063e9563d9b0da6f53af7cb4a72eaf20b844f725f4e821a54bd"),
    "OPEN.WAV": (81618, "bda269be724017a1fb735e6e85f33fb25d93a03552bc7f4513bef3b71c0475b7"),
    "START.WAV": (85092, "a8636ad240db98448bc4acaf4b36c2dc4143c2793939944d20df4e0832e2687c"),
}


def extract(view, walk):
    assets = {}
    for path, sector, length in walk(view, joliet=True):
        folder, _, name = path.upper().partition("/")
        if folder != "INSTALL" or name not in FILES:
            continue
        expected, digest = FILES[name]
        if name in assets or length != expected or sector < 0:
            raise ValueError(f"Invalid launcher entry: {name}")
        view.seek(sector * DATA_SECTOR)
        data = view.read(length)
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"Unexpected launcher asset: {name}")
        assets[name] = data
    if assets.keys() != FILES.keys():
        raise ValueError("Missing launcher files on CD 1")
    return assets


def save_assets(assets, host):
    for name, data in assets.items():
        folder = host / "launcher-sounds" if name.endswith(".WAV") else host
        folder.mkdir(parents=True, exist_ok=True)
        target = folder / name
        if not target.is_file() or target.read_bytes() != data:
            target.write_bytes(data)


if __name__ == "__main__":
    local = Path(__file__).resolve().parents[2] / "local"
    sys.path.insert(0, str(local / "forcecommander/tools"))
    from iso_extract import walk

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("disc1", type=Path, help="CD 1 MODE1/2352 BIN or ISO")
    args = parser.parse_args()
    with args.disc1.open("rb") as source:
        view = source if args.disc1.suffix.lower() == ".iso" else Mode1View(source, 0)
        save_assets(extract(view, walk), local / "spieltest-host")
