"""Local build cache. Never trust a previous script, link command or absolute path."""
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import tempfile


class CacheMiss(Exception):
    """Retry using the normal translation and per-source checks."""


def guest_recipe(root):
    # Changes here require regenerating the list of guest translation units.
    # A host-only fix or a new BUILD_VERSION doesn't change this list.
    files = set()
    for pattern in ("scripts/windows/*.py", "scripts/windows/*.json",
                    "scripts/portable/fast_lift.py", "scripts/portable/native_*.py",
                    "scripts/portable/profile11.json", "scripts/portable/bounds11.csv",
                    "scripts/media/audit_update11.py", "local/forcecommander/*.py",
                    "local/tools/tools/**/*.py", "local/pcrecomp/tools/lift/optimize32.py",
                    "local/python/capstone/lib/capstone.dll", "src/guest_runtime/cpu_entry.h"):
        files.update(root.glob(pattern))
    inputs = [(p.relative_to(root).as_posix(), digest(p)) for p in sorted(files)]
    return hashlib.sha256(json.dumps(inputs).encode()).hexdigest()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def old_builds(cache):
    # The first portable versions kept all intermediate files but their
    # stamps didn't authenticate object contents. Only accept pinned pairs.
    builds = [p for p in cache.glob("build-*") if re.fullmatch("build-[0-9a-f]{12}", p.name)
              and (p / "timing.json").is_file() and p.resolve() == p]
    return [p / "local/update11-lift" for p in sorted(builds, key=lambda p: p.stat().st_mtime,
                                                     reverse=True) if (p / "local/update11-lift").is_dir()]


def read_index(path, checksum=None):
    try:
        raw = path.read_bytes()
        if checksum is not None and hashlib.sha256(raw).hexdigest() != checksum:
            raise ValueError("Object index changed")
        index = json.loads(raw)
        if index["format"] == 1 and isinstance(index["units"], dict) and isinstance(index["groups"], dict):
            return index
    except (OSError, ValueError, KeyError, TypeError):
        pass
    return {"format": 1, "units": {}, "groups": {}}


def replace_file(source, dest):
    # Write on the same volume. A cancelled write must not damage the old entry.
    with tempfile.NamedTemporaryFile(dir=dest.parent, delete=False) as pending:
        path = Path(pending.name)
    try:
        shutil.copyfile(source, path)
        path.replace(dest)
    finally:
        path.unlink(missing_ok=True)


class Units:
    def __init__(self, work, compiler, includes, flags):
        self.work = work
        self.llvm = compiler.parent.parent
        self.index = {"format": 1, "groups": {}, "units": {}}
        self.inputs = []
        self.reused = set()
        # A newly added header can shadow an earlier dependency without
        # changing its content. Include directory order matters as well.
        layout = [(d.relative_to(work).as_posix(), sorted(p.name for p in d.glob("*.h")))
                  for d in includes]
        tools = [(p.name, digest(p)) for p in sorted(compiler.parent.iterdir())
                 if p.suffix.lower() in (".dll", ".exe") and p.name != "ld.lld.exe"]
        self.context = [compiler.name, tools, layout, flags]
        self.hash_header = lru_cache(maxsize=None)(self._hash_header)
        self.group_keys = lru_cache(maxsize=None)(self._group_key)

    def use(self, directory, older, checksum):
        if checksum:
            self.inputs.append((directory, read_index(directory / "objects.json", checksum)))
        if older:
            pinned = read_index(Path(__file__).with_name("previous_units.json"))
            for trial in older:
                self.inputs.append((trial / "build", pinned))

    def plan(self, recipe, guests):
        context = hashlib.sha256(json.dumps(self.context).encode()).hexdigest()
        self.index["plan"] = dict(recipe=recipe, context=context, guests=guests)

    def restore_guests(self, output, recipe):
        # The previous successful install pins both the ordered link inputs
        # and their source keys. Recheck compiler, headers and object bytes.
        folder, index = self.inputs[0]
        try:
            guests = index["plan"]["guests"]
            self.plan(recipe, guests)
            if (self.index["plan"] != index["plan"] or not isinstance(guests, list)
                    or "recomp_dispatch.obj" not in guests or len(set(guests)) != len(guests)):
                raise CacheMiss
            for name in guests:
                if not re.fullmatch(r"recomp_(?:[0-9]{4}(?:_[0-9]+)?|dispatch)\.obj", name):
                    raise CacheMiss
                _, group, _ = index["units"][name]
                if group != self.group_keys(tuple(index["groups"][group])):
                    raise CacheMiss
                if not self.copy_object(folder, index, output / name):
                    raise CacheMiss
            return guests
        except (OSError, ValueError, TypeError, KeyError, AttributeError) as error:
            raise CacheMiss from error

    def relative(self, path):
        path = Path(os.path.abspath(path))
        for label, base in (("work", self.work), ("llvm", self.llvm)):
            if path.is_relative_to(base):
                return label + "/" + path.relative_to(base).as_posix()
        raise ValueError("Dependency outside the build and toolchain directories")

    def _hash_header(self, name):
        label, relative = name.split("/", 1)
        if "\\" in name or ":" in name or relative.startswith("/") or ".." in PurePosixPath(name).parts:
            raise ValueError("Invalid cached dependency")
        base = {"work": self.work, "llvm": self.llvm}[label]
        return digest(base / relative)

    def _group_key(self, names):
        return hashlib.sha256(json.dumps([(h, self.hash_header(h)) for h in names]).encode()).hexdigest()

    def dependencies(self, source, depfile):
        # Clang -MD lists the actual transitive includes, including system
        # headers. Never split drive letters at the colon or quoted spaces.
        text = depfile.read_text(encoding="utf-8").replace("\\\n", " ")
        if not text.startswith("unit:"):
            raise ValueError("Invalid Clang dependencies")
        paths = re.findall(r"(?:\\[ #\t]|[^\s])+", text[5:])
        names = {self.relative(re.sub(r"\\([ #\t])", r"\1", p).replace("$$", "$")) for p in paths}
        names.remove(self.relative(source))
        return tuple(sorted(names))

    def key(self, source, options, names):
        # Normalize the path of -include, but not the contents of the header.
        extra = [self.relative(p) if isinstance(p, Path) else p for p in options]
        record = [self.context, extra, self.relative(source), digest(source), self.group_keys(names)]
        return hashlib.sha256(json.dumps(record).encode()).hexdigest()

    def record(self, source, obj, options, names):
        group = self.group_keys(names)
        self.index["groups"][group] = list(names)
        self.index["units"][obj.name] = [self.key(source, options, names), group, digest(obj)]

    def copy_object(self, folder, index, obj):
        key, group, expected = index["units"][obj.name]
        candidate = folder / obj.name
        if candidate.resolve() != candidate or not candidate.is_file():
            return False
        shutil.copyfile(candidate, obj)
        if digest(obj) != expected:
            obj.unlink()
            return False
        self.index["groups"][group] = index["groups"][group]
        self.index["units"][obj.name] = [key, group, expected]
        self.reused.add(obj.name)
        return True

    def restore(self, source, obj, options):
        for folder, index in self.inputs:
            try:
                key, group, _ = index["units"][obj.name]
                names = tuple(index["groups"][group])
                if group != self.group_keys(names) or key != self.key(source, options, names):
                    continue
                if self.copy_object(folder, index, obj):
                    return True
            except (OSError, ValueError, TypeError, KeyError, AttributeError):
                continue
        return False

    def save(self, directory, output):
        directory.mkdir(parents=True, exist_ok=True)
        for name, (_, _, expected) in self.index["units"].items():
            dest = directory / name
            if name in self.reused and dest.is_file() and digest(dest) == expected:
                continue
            replace_file(output / name, dest)
        manifest = output / "objects.json"
        manifest.write_text(json.dumps(self.index, sort_keys=True), encoding="utf-8")
        replace_file(manifest, directory / "objects.json")
