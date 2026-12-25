# Windows PowerShell 5.1 or later. No game files, administrator rights or extra tools needed.
param([Parameter(Mandatory)][string]$Root)
$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path -LiteralPath $Root).Path
$python = Join-Path $Root 'tools\python\python.exe'
if (!(Test-Path -LiteralPath $python -PathType Leaf)) { throw 'Extract the player ZIP first.' }

@'
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(sys.argv[1]).resolve(strict=True)
tools = root / "tools"
env = {k: v for k, v in os.environ.items() if k.upper() in {
    "SYSTEMROOT", "WINDIR", "TEMP", "TMP", "USERPROFILE", "APPDATA",
    "LOCALAPPDATA", "PROGRAMFILES", "PROGRAMDATA", "COMSPEC", "PATHEXT"
}}
env["PATH"] = str(Path(env["SYSTEMROOT"]) / "System32")

with tempfile.TemporaryDirectory(prefix="FoCom tool test ") as temp:
    def run(program, *args):
        p = subprocess.run([program, *args], env=env, cwd=temp, timeout=90,
                           capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
        if p.returncode:
            raise RuntimeError(f"{program.name} failed ({p.returncode}): {p.stderr[-450:]!r}")
        return p.stdout

    version = (root / "VERSION").read_text(encoding="ascii").strip()
    if run(root / "FoCom-Recomp.exe", "--version").strip() != ("FoCom Recomp " + version).encode():
        raise ValueError("Unexpected bootstrap version")
    run(tools / "python/python.exe", "-I", "-B", "-c",
        "import capstone, pefile, ctypes, concurrent.futures; capstone.cs_version()")
    run(tools / "pwsh/pwsh.exe", "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
        "$ErrorActionPreference='Stop'; Add-Type -AssemblyName System.Windows.Forms")
    media = tools / "media"
    if b"smush" not in run(media / "ffprobe.exe", "-v", "error", "-demuxers"):
        raise ValueError("Missing SMUSH support")
    codecs = run(media / "ffmpeg.exe", "-v", "error", "-decoders")
    if not all(name in codecs for name in (b"sanm", b"adpcm_vima")):
        raise ValueError("Missing movie decoders")
    source = Path(temp) / "probe.c"
    source.write_text("#include <windows.h>\n#include <GL/gl.h>\n"
                      "int main(void) { return GetCurrentProcessId() == 0; }\n", encoding="ascii")
    probe = Path(temp) / "probe.exe"
    run(tools / "llvm/bin/clang.exe", "-O2", "-fuse-ld=lld", "--rtlib=compiler-rt",
        "--unwindlib=none", "-static", source, "-o", probe, "-lgdi32", "-luser32",
        "-lwinmm", "-lopengl32", "-ladvapi32")
    run(probe)
    print(version, "bootstrap, Python, PowerShell, movie support, compiler and linker passed.")
'@ | & $python -I -B - $Root
if ($LASTEXITCODE -ne 0) { throw 'Portable dependency check failed.' }
