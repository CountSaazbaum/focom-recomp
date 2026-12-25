"""Portable standalone updater. No registry writes, scheduled jobs or elevation."""
import argparse
from contextlib import contextmanager
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import time
import uuid
import zipfile

from update_remote import GitHub, SignInRequired, standalone
from updates import number
from versioning import read_version, validate

APP = "FoCom-Recomp.exe"
DATA = "recompdata"
STORE = "FoCom-Backups"
PROGRAM = ("src", "local", "tools", "LICENSE", "README.md", "THIRD_PARTY.md",
           "recomplauncher.json", "VERSION", "scripts", APP)
ID = r"v1\.1\.\d{1,5}\.\d{1,5}_\d{8}-\d{6}_[a-f0-9]{12}"
ROOT = Path(__file__).resolve().parents[2]


class UpdateError(Exception):
    pass


def progress(step, fraction=0):
    print("progress", step, max(0, min(100, int(fraction * 100))), flush=True)


@contextmanager
def session(root, timeout=0):
    """The standalone launcher holds this lock until the game has exited."""
    import msvcrt
    end = time.monotonic() + timeout
    with (root / ".focom-session.lock").open("a+b") as f:
        f.seek(0)
        while True:
            try:
                msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
                break
            except OSError:
                if time.monotonic() >= end:
                    raise UpdateError("Busy") from None
                time.sleep(.25)
        yield


def regular(path):
    info = path.lstat()
    if (getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            or not (stat.S_ISDIR(info.st_mode) or stat.S_ISREG(info.st_mode))):
        raise UpdateError("UnsafePath")
    return info


def entries(path):
    info = regular(path)
    if stat.S_ISDIR(info.st_mode):
        for child in sorted(path.iterdir()):
            yield from entries(child)
    else:
        yield path, info


def snapshot(folder):
    return {f.relative_to(folder).as_posix(): [s.st_size, s.st_mtime_ns] for f, s in entries(folder)}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def write(path, value):
    temp = path.with_suffix(".tmp")
    with temp.open("x", encoding="utf-8") as f:
        json.dump(value, f)
    temp.replace(path)


def read(path):
    regular(path)
    return json.loads(path.read_text(encoding="utf-8"))


def package_files(root):
    # No unrelated files inside the application directories may end up
    # inside a disposable backup. Other top-level folders stay in place.
    actual = {f.relative_to(root).as_posix() for name in PROGRAM for f, _ in entries(root / name)}
    inventory = "scripts/portable/contents.json"
    if actual != set(read(root / inventory)) | {inventory}:
        raise UpdateError("CustomFiles")


def run_package(root, option, log, report=None):
    command = [root / APP, option]
    env = dict(os.environ, PYTHONUTF8="1")
    with log.open("ab") as out:
        with subprocess.Popen(command, cwd=root, env=env, stdout=subprocess.PIPE,
                              stderr=out, creationflags=subprocess.CREATE_NO_WINDOW) as child:
            for line in child.stdout:
                out.write(line)
                if report and line.startswith(b"progress "):
                    report("Preparing", float(line.split()[1]))
            if child.wait():
                raise UpdateError("VerifyFailed")


def copy_data(source, target, files, report):
    total = sum(v[0] for v in files.values())
    if shutil.disk_usage(target.parent).free < total + 3 * 1024**3:
        raise UpdateError("Space")
    done = 0
    target.mkdir()
    for folder, dirs, names in os.walk(source, onerror=raise_error):
        rel = Path(folder).relative_to(source)
        for directory in dirs:
            regular(Path(folder) / directory)
            (target / rel / directory).mkdir()
        for name in names:
            src = Path(folder) / name
            dst = target / rel / name
            regular(src)
            expected = files[(rel / name).as_posix()][0]
            shutil.copy2(src, dst)
            if digest(src) != digest(dst):
                raise UpdateError("VerifyFailed")
            done += expected
            report("BackingUp", done / max(total, 1))


def raise_error(error):
    raise error


def store(root):
    path = root / STORE
    path.mkdir(exist_ok=True)
    regular(path)
    if path.resolve() != path:
        raise UpdateError("UnsafePath")
    return path


def stage(root, version, remote, report=progress, run=run_package):
    standalone()
    current = read_version(root / "VERSION")
    if number(version) <= number(current) or (root / ".git").exists():
        raise UpdateError("WrongVersion")
    package_files(root)
    files = snapshot(root / DATA)
    if not {"ready", "game/media-manifest.json", "build/build.json"} <= files.keys():
        raise UpdateError("VerifyFailed")
    name = current + datetime.now().strftime("_%Y%m%d-%H%M%S_") + uuid.uuid4().hex[:12]
    job = store(root) / name
    job.mkdir()
    candidate = job / "next"
    try:
        archive = job / "download.zip"
        remote.fetch(version, archive, report)
        report("Extracting", 0)
        with zipfile.ZipFile(archive) as z:
            if shutil.disk_usage(job).free < (sum(i.file_size for i in z.infolist()) +
                                             sum(v[0] for v in files.values()) + 3 * 1024**3):
                raise UpdateError("Space")
            z.extractall(candidate)
        package_files(candidate)
        if read_version(candidate / "VERSION") != version:
            raise UpdateError("WrongVersion")
        archive.unlink()
        report("BackingUp", 0)
        copy_data(root / DATA, candidate / DATA, files, report)
        report("Preparing", 0)
        run(candidate, "--prepare", job / "update.log", report)
        run(candidate, "--verify", job / "update.log")
        if snapshot(root / DATA) != files:
            raise UpdateError("Busy")
        # A separate Python runtime can move tools and the bootstrap after
        # PowerShell, the old interpreter and the Windows entry point exit.
        worker = job / "worker"
        shutil.copytree(root / "tools/python", worker)
        (worker / "python312._pth").write_text("python312.zip\n.\n", encoding="ascii")
        for script in ("update_install.py", "update_remote.py", "updates.py", "versioning.py"):
            shutil.copyfile(root / "scripts/portable" / script, worker / script)
        write(job / "plan.json", dict(old=current, new=version, files=files))
        return job
    except Exception:
        # Only the not-yet-active scratch copy exists at this point.
        shutil.rmtree(job, ignore_errors=True)
        raise


def switch(root, job, run=run_package):
    plan = read(job / "plan.json")
    candidate, old = job / "next", job / "previous"
    if (read_version(root / "VERSION") != plan["old"] or
            read_version(candidate / "VERSION") != plan["new"] or
            snapshot(root / DATA) != plan["files"]):
        raise UpdateError("Busy")
    package_files(root)
    package_files(candidate)
    old.mkdir()
    moved, installed = [], []
    try:
        # Move the original data intact. The tested copy becomes active.
        for name in (APP, DATA, *PROGRAM[:-1]):
            (root / name).rename(old / name)
            moved.append(name)
        for name in (DATA, *PROGRAM):
            (candidate / name).rename(root / name)
            installed.append(name)
        # Rebase Focom.ini at its final location, then check the new build.
        run(root, "--prepare", job / "update.log")
        run(root, "--verify", job / "update.log")
        # A later rollback or new files placed inside a backup must never
        # be mistaken for the original disposable snapshot.
        write(job / "success.json", dict(old=plan["old"], new=plan["new"], files=snapshot(job)))
    except Exception:
        for name in reversed(installed):
            (root / name).rename(candidate / name)
        for name in reversed(moved):
            (old / name).rename(root / name)
        raise


def backups(root):
    if not (root / STORE).exists():
        return []
    result = []
    for job in store(root).iterdir():
        if not re.fullmatch(ID, job.name) or job.resolve() != job:
            continue
        if (job / "success.json").is_file() and (job / "previous" / DATA).is_dir():
            result.append(job.name)
    return sorted(result, key=lambda n: n.split("_", 1)[1], reverse=True)


def discard(root, name, confirmation, run=run_package):
    standalone()
    if name != confirmation or name not in backups(root):
        raise UpdateError("NotApproved")
    job = store(root) / name
    record = read(job / "success.json")
    old = job / "previous"
    files = snapshot(job)
    files.pop("success.json", None)
    files.pop("update.log", None)
    record["files"].pop("update.log", None)
    if (read_version(old / "VERSION") != record["old"] or
            number(read_version(root / "VERSION")) < number(record["new"]) or
            not (root / DATA / "ready").is_file() or files != record["files"]):
        raise UpdateError("UnsafePath")
    run(root, "--verify", job / "update.log")
    shutil.rmtree(job)


def spawn(job, monitor):
    worker = job / "worker"
    subprocess.Popen([worker / "python.exe", "-I", "-B", worker / "update_install.py",
                      "--finish", "--monitor", str(monitor)], cwd=worker,
                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                     creationflags=subprocess.CREATE_NO_WINDOW)


def finish(monitor):
    job = Path(__file__).resolve().parent.parent
    root = job.parent.parent
    if job.parent.name != STORE or not re.fullmatch(ID, job.name):
        raise UpdateError("UnsafePath")
    result = "UpdateFailed"
    with session(root, timeout=90):
        try:
            # The bootstrap can remain mapped briefly after Python exits.
            for attempt in range(40):
                try:
                    switch(root, job)
                    result = "UpdateDone"
                    break
                except PermissionError:
                    previous = job / "previous"
                    if not previous.is_dir() or any(previous.iterdir()):
                        raise
                    previous.rmdir()
                    time.sleep(.25)
            if result != "UpdateDone":
                raise UpdateError("Busy")
        except Exception as error:
            with (job / "update.log").open("a", encoding="utf-8") as log:
                print(type(error).__name__, file=log)
    subprocess.Popen([root / APP, "--launcher-monitor", str(monitor)], cwd=root,
                     env=dict(os.environ, FOCOM_UPDATE_RESULT=result),
                     creationflags=subprocess.CREATE_NO_WINDOW)


def main():
    standalone()
    parser = argparse.ArgumentParser()
    command = parser.add_mutually_exclusive_group(required=True)
    command.add_argument("--check", action="store_true")
    command.add_argument("--stage", type=validate)
    command.add_argument("--finish", action="store_true")
    command.add_argument("--backups", action="store_true")
    command.add_argument("--discard")
    parser.add_argument("--confirm")
    parser.add_argument("--account", action="store_true")
    parser.add_argument("--monitor", type=int, default=0)
    args = parser.parse_args()
    if args.check:
        return GitHub(args.account).check(read_version())
    if args.stage:
        job = stage(ROOT, args.stage, GitHub(args.account))
        spawn(job, args.monitor)
        return dict(restart=True)
    if args.finish:
        finish(args.monitor)
    elif args.backups:
        return dict(backups=backups(ROOT))
    elif args.discard:
        discard(ROOT, args.discard, args.confirm)
    return dict(ok=True)


if __name__ == "__main__":
    try:
        print(json.dumps(main()), flush=True)
    except SignInRequired:
        print(json.dumps(dict(error="SignIn")))
    except UpdateError as error:
        print(json.dumps(dict(error=str(error))))
    except Exception as error:
        # Never pass URLs, credentials or private paths to logs or dialogs.
        print(json.dumps(dict(error="UpdateFailed", kind=type(error).__name__)))
