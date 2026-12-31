"""Offline startup diagnostics, including failures before PowerShell can run."""
import csv
import ctypes
from datetime import datetime, timezone
import locale
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
HANDLED = 0x464301  # entry.cpp restores exit 1 without a second generic dialog.
LOG = "logs/startup-error.log"


def language(data):
    try:
        lang = (data / "settings/language.txt").read_text(encoding="utf-8-sig").strip()
        if lang in ("de", "en", "es", "fr", "it"):
            return lang
    except (OSError, UnicodeError):
        pass
    if os.name == "nt":
        return locale.windows_locale.get(ctypes.windll.kernel32.GetUserDefaultUILanguage(), "en").split("_")[0]
    return "en"


def messages(lang):
    with (ROOT / "scripts/portable/startup.csv").open(encoding="utf-8-sig", newline="") as stream:
        return {row["Key"]: row.get(lang) or row["en"] for row in csv.DictReader(stream, delimiter="|")}


def marked(path):
    # Inspect the Zone.Identifier stream read-only. Windows retains control of trust.
    try:
        with open(str(path) + ":Zone.Identifier", "rb") as stream:
            return bool(re.search(rb"(?im)^\s*ZoneId\s*=\s*[34]\s*$", stream.read(4096)))
    except OSError:
        return False


def policy():
    # Only query after a security error. Never set or override a policy.
    try:
        check = subprocess.run([ROOT / "tools/pwsh/pwsh.exe", "-NoProfile", "-NonInteractive",
                                "-Command", "Get-ExecutionPolicy"], capture_output=True, timeout=10)
        value = check.stdout.decode("ascii", "ignore").strip()
        if check.returncode == 0 and value in ("RemoteSigned", "Restricted", "AllSigned",
                                                "Unrestricted", "Bypass", "Undefined"):
            return value
    except (OSError, subprocess.TimeoutExpired):
        pass
    return "unknown"


def classify(detail):
    if re.search(r"SecurityError|PSSecurityException|not digitally signed|running scripts is disabled",
                 detail, re.I):
        scripts = (p for folder in ("portable", "windows") for p in (ROOT / "scripts" / folder).glob("*.ps1"))
        affected = next((p for p in scripts if str(p).casefold() in detail.casefold() and marked(p)), None)
        effective = policy()
        if affected and effective == "RemoteSigned":
            return "Download", f"PowerShell blocked {affected.name} (Internet zone, RemoteSigned)."
        return "Policy", f"PowerShell security error (policy {effective})."
    for match, key in (("Incomplete game import.", "Import"), ("Run setup first.", "Resume"),
                       ("Another standalone launcher", "Busy"), ("Missing portable PowerShell", "Missing"),
                       ("Missing launcher.ps1", "Missing"), ("Cannot read launcher settings", "Settings")):
        if match in detail:
            return key, detail
    return "Error", detail or "The process exited without a diagnostic."


def clean(detail, data):
    for path in (str(data), str(ROOT), os.getenv("USERPROFILE")):
        if path:
            detail = re.sub(re.escape(path), "<folder>", detail, flags=re.I)
    detail = re.sub(r'(?i)(?:[a-z]:[\\/]|\\\\)[^\r\n]*', "<path>", detail)
    return " ".join(detail.split())[:600]


def write_log(data, text):
    # Replace atomically. Do not follow an existing log file link.
    try:
        folder = data / "logs"
        folder.mkdir(parents=True, exist_ok=True)
        if folder.is_symlink() or folder.is_junction():
            return False
        with tempfile.NamedTemporaryFile(dir=folder, delete=False) as f:
            pending = Path(f.name)
            f.write(text.encode("utf-8"))
        try:
            pending.replace(data / LOG)
        finally:
            pending.unlink(missing_ok=True)
        return True
    except OSError:
        return False


def choose_zip():
    # OPENFILENAMEW. The process has no PowerShell UI when scripts are blocked.
    from ctypes.wintypes import DWORD, HWND, LPWSTR, LPCWSTR, WORD
    pointer = ctypes.c_void_p

    class OpenFile(ctypes.Structure):
        _fields_ = [("size", DWORD), ("owner", HWND), ("instance", pointer),
                    ("filter", LPCWSTR), ("custom", LPWSTR), ("max_custom", DWORD),
                    ("index", DWORD), ("file", LPWSTR), ("max_file", DWORD),
                    ("file_title", LPWSTR), ("max_title", DWORD), ("initial", LPCWSTR),
                    ("title", LPCWSTR), ("flags", DWORD), ("offset", WORD), ("ext", WORD),
                    ("default_ext", LPCWSTR), ("data", pointer), ("hook", pointer),
                    ("template", LPCWSTR), ("reserved", pointer), ("reserved2", DWORD),
                    ("flags_ex", DWORD)]

    buf = ctypes.create_unicode_buffer(32768)
    spec = OpenFile(size=ctypes.sizeof(OpenFile), file=ctypes.cast(buf, LPWSTR), max_file=len(buf),
                    filter="FoCom Recomp (*.zip)\0*.zip\0\0", title="FoCom Recomp",
                    flags=0x1000 | 0x800 | 0x8)  # Existing file and path, preserve cwd.
    if ctypes.windll.comdlg32.GetOpenFileNameW(ctypes.byref(spec)):
        return Path(buf.value)
    return None


def release_index(version):
    # Use the Windows TLS trust store and the system executable, never a copy
    # from PATH or a player's curl configuration. No account or file upload.
    from urllib.parse import urlsplit
    from updates import PROJECT
    from versioning import validate

    folder = ctypes.create_unicode_buffer(32768)
    if not 0 < ctypes.windll.kernel32.GetSystemDirectoryW(folder, len(folder)) < len(folder):
        raise OSError("System directory unavailable")
    url = f"{PROJECT}/releases/download/{validate(version)}/latest.json"
    result = subprocess.run([Path(folder.value) / "curl.exe", "--disable", "--silent", "--fail",
                             "--proto", "=https", "--proto-redir", "=https", "--max-time", "15",
                             "--max-filesize", "4096", "--location", "--max-redirs", "1",
                             "--write-out", "\\n%{url_effective}", url],
                            capture_output=True, timeout=20, creationflags=subprocess.CREATE_NO_WINDOW)
    raw, _, final = result.stdout.rpartition(b"\n")
    target = urlsplit(final.decode("ascii"))
    if (result.returncode or len(raw) > 4096 or target.scheme != "https" or
            target.netloc not in ("release-assets.githubusercontent.com", "objects.githubusercontent.com")):
        raise ValueError("Invalid release metadata")
    return raw


def verify_zip(path, version):
    import hashlib
    import json
    from updates import MAX_PACKAGE

    if path.suffix.casefold() != ".zip" or path.is_symlink() or not path.is_file():
        return False
    meta = json.loads(release_index(version))
    if (meta["version"] != version or type(meta["bytes"]) is not int
            or not 0 < meta["bytes"] <= MAX_PACKAGE or path.stat().st_size != meta["bytes"]):
        return False
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest() == meta["sha256"]


def review_zip(ui, version):
    path = choose_zip()
    if not path:
        return
    try:
        verified = verify_zip(path, version)
    except (OSError, ValueError, TypeError, KeyError, ImportError, subprocess.TimeoutExpired):
        verified = False
    if not verified:
        ctypes.windll.user32.MessageBoxW(None, ui["Unverified"], "FoCom Recomp", 0x30)
        return
    # Windows owns the trust decision. Never modify the ZIP, scripts or policy.
    ctypes.windll.user32.MessageBoxW(None, ui["Verified"], "FoCom Recomp", 0x40)
    ctypes.windll.shell32.SHObjectProperties(None, 2, str(path), None)


def report(data, code, detail, desktop):
    key, reason = classify(detail)
    reason = clean(reason, data)
    try:
        version = (ROOT / "VERSION").read_text(encoding="ascii").strip()
    except (OSError, UnicodeError):
        version = "unknown"
    try:
        english = messages("en")
        ui = messages(language(data)) if desktop else english
    except (OSError, UnicodeError, KeyError, csv.Error):
        english = ui = {key: "Could not start FoCom Recomp.", "Log": "Local diagnostic"}
    diagnostic = f"FoCom Recomp {version} [{key}] exit={code} {reason}"
    logged = write_log(data, f"{datetime.now(timezone.utc).isoformat()} {diagnostic}\n{english[key]}\n")
    print(f"{diagnostic}\n{english[key]}", file=sys.stderr, flush=True)
    if desktop:
        message = f"{ui[key]}\n\n{diagnostic}"
        if logged and data.resolve() == ROOT / "recompdata":
            message += f"\n\n{ui['Log']}  recompdata\\logs\\startup-error.log"
        offer = (key == "Download" and "Check" in ui and not os.getenv("RECOMPLAUNCHER_DATA")
                 and os.getenv("RECOMPLAUNCHER") != "1")
        if offer:
            message += "\n\n" + ui["Check"]
        result = ctypes.windll.user32.MessageBoxW(None, message, "FoCom Recomp", 0x134 if offer else 0x10)
        if result == 6 and offer:  # IDYES, default No
            initialized = ctypes.windll.ole32.OleInitialize(None)
            try:
                review_zip(ui, version)
            finally:
                if initialized in (0, 1):
                    ctypes.windll.ole32.OleUninitialize()
        if result:
            return HANDLED
    return code


def start(args, launcher):
    desktop = len(sys.argv) == 1
    try:
        result = launcher(args)
    except Exception as error:
        return report(args.data, 1, f"{type(error).__name__}: {error}", desktop)
    detail = result.stderr.decode("utf-8", "replace")
    if result.returncode:
        return report(args.data, result.returncode, detail, desktop)
    if detail:
        print(detail, file=sys.stderr, end="")
    return 0


if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    try:
        import prepare
        prepare.main(start)
    except Exception as error:
        data = Path(os.getenv("RECOMPLAUNCHER_DATA") or ROOT / "recompdata")
        sys.exit(report(data, 1, f"{type(error).__name__}: {error}", len(sys.argv) == 1))
