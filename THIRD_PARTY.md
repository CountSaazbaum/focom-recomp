# Third-party components

The [MIT license](LICENSE) applies to original contributions to FoCom Recomp. Third-party components retain the terms below. The source checkout includes selected source files and notices. The portable Windows ZIP additionally contains the runtime tools listed here.

Thank you to sp00nz for the [Force Commander host](https://github.com/sp00nznet/forcecommander), [pcrecomp](https://github.com/sp00nznet/pcrecomp) and [XWA research](https://github.com/sp00nznet/xwa). The Windows package includes selected sources and local adaptations. The upstream MIT terms, copyright and additional notices are in `local/forcecommander/LICENSE`, `local/tools/LICENSE`, `local/tools/NOTICE`, `local/tools/LICENSES`, `local/pcrecomp/LICENSE` and `local/pcrecomp/NOTICE`. The upstream revision identifiers are in `scripts/windows/profile.json`.

| Component | Origin | Notice in the Windows package |
| --- | --- | --- |
| Python 3.12.10 | [Python Software Foundation](https://www.python.org/downloads/release/python-31210/) | `tools/python/LICENSE.txt` |
| PowerShell 7.7.1 | [PowerShell](https://github.com/PowerShell/PowerShell/releases/tag/v7.7.1) | `tools/pwsh/LICENSE.txt`, `tools/pwsh/ThirdPartyNotices.txt` |
| LLVM-MinGW 20261215 | [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261215) | `tools/llvm/LICENSE.TXT` and `scripts/portable/licenses/` for the wrappers, MinGW-w64 runtime and headers, winpthreads and libffi |
| Capstone 5.0.6 | [Capstone](https://github.com/capstone-engine/capstone) | `local/python/capstone-5.0.6.dist-info` |
| pefile 2024.8.26 | [pefile](https://github.com/erocarrera/pefile) | `local/python/pefile-2024.8.26.dist-info` |
| FFmpeg and ffprobe | [FFmpeg](https://github.com/FFmpeg/FFmpeg/tree/f8dfad36134d31b03ddeeae99437f158578bb4bd) | `tools/media/LICENSE.txt` |

This software uses libraries from the [FFmpeg project](https://ffmpeg.org/) under the GNU LGPL version 2.1 or later. The player runs ffprobe and ffmpeg as separate programs. Their shared libraries can be replaced in `tools/media`. This build uses unmodified upstream code, with SMUSH video and audio support, no network protocols and no optional external codecs.

The [release downloads](https://github.com/CountSaazbaum/focom-recomp/releases) pair each player ZIP with a versioned `third-party-sources.zip`. It includes FFmpeg sources, the build recipe, source URLs and checksums, and archives for MinGW-w64 and the LLVM-MinGW build scripts. Keep that archive available alongside the matching player download. It does not contain the full LLVM compiler sources. See the [FFmpeg checklist](https://ffmpeg.org/legal.html).

The portable build changes the Python module search path in `python312._pth` to use the bundled dependencies. The Python interpreter itself is unmodified. The LLVM-MinGW subset includes compiler and linker binaries, runtime libraries and headers. Its ISC wrapper license and the LLVM Apache 2.0 license with LLVM exceptions are separate. The MinGW notices also apply to relevant runtime components of the movie tools. Only the startup objects and libraries listed in `LINK_INPUTS` are distributed from the MinGW library directory. GCC, GNU binutils and the profiling runtime are excluded.

The original game, its patch, trademarks, artwork and audio belong to their respective owners. No license to distribute game content or locally generated translations is granted here. The project includes technical metadata such as file fingerprints, addresses, script offsets and ABI information. The player supplies the original data. The HUD uses the locally verified game scripts at runtime.
