# Building FoCom Recomp for Windows x64

The player package contains its own tools. These instructions are for maintainers of the clean source checkout.

1. Use Windows x64, Python 3.12 and Visual Studio C++ Build Tools with the Windows SDK including C++/WinRT for the native Windows launcher and crash reporter.
2. Run `python -m pip install --only-binary=:all: --target local/python capstone==5.0.6 pefile==2024.8.26` in a fresh checkout. The package builder checks installed file digests and the pinned Capstone DLL.
3. Put the two upstream ZIPs listed in `scripts/portable/toolchain.py` in `local/release-tools`. Build the third ZIP using the movie build below or reuse a verified copy. Use the exact names and SHA-256 values. Retain reviewed inputs when upstream downloads change.
4. Run `python -B scripts/portable/stage.py`. The output under `local/packages` includes the player ZIP, a SHA-256 checksum and an update index. No discs or patch are needed to build this archive.
5. Run `python -B tests/check_portable_setup.py`, `python -B tests/check_portable_updates.py`, `python -B tests/check_update_install.py` and `python -B tests/check_portable_package.py`. These tests use temporary directories, simulated releases and a local HTTP server.
6. With a disposable prepared copy, run `python -B tests/check_portable_protocol.py PACKAGE_FOLDER DATA_FOLDER` to test the manifest arguments, completion markers, client update policy, settings and build reuse with a restricted search path. This exercises the subprocess protocol without opening a game window. The actual RecompLauncher developer test is separate.

Run `python -B tests/check_portable_prerequisites.py PACKAGE_FOLDER` to probe an extracted package. The player does not need PowerShell. For the native controls test, run `scripts\windows\compile-debugger.cmd launcher-test` from the project root and then `launcher-test.exe "%CD%" "%TEMP%\focom-ui-%RANDOM%"` from cmd.exe with a secondary DISPLAY2. The test requires an unused scratch folder and never starts the game.

The upstream files in this checkout are a selected subset. Their normalized hashes are checked against `upstream.json`. The original game is read and translated only on the player's computer. The build profile contains entry boundaries, API metadata and verification hashes. It contains no translated functions.

## Preparing a release

Use the exact value of `VERSION` as the tag. A release must have the player ZIP, its SHA-256 file, `latest.json`, the matching `third-party-sources.zip` and its SHA-256 file. Keep them together for each version. The scripts build local files only. A preview marked as a GitHub prerelease is available through the Releases page but may not be selected by the latest-release endpoint.

The standalone command `FoCom-Recomp.exe --download-update` remains a download-only option for public releases. The launcher checks GitHub only on request. It compares the installed version tag with main and asks separately for the latest published release. If anonymous access fails, the user can opt into Git Credential Manager for the current dialog. The credential goes only to the GitHub API and is never passed to the asset CDN. RecompLauncher manages its own updates.

The launcher checks the release, asset size, SHA-256, ZIP paths and package inventory before switching. Both the index and package come from GitHub. These checks do not provide an independent publisher signature. Keep the release assets immutable. Each standalone update builds and verifies a separate copy before the launcher exits. An isolated helper moves the old installation to `FoCom-Backups`, activates the new one and repeats preparation and verification at the final path. A failed switch attempts to restore the previous installation. Only successful backups are offered for explicit deletion. Keep personal files outside the managed application folders. Never share backups or logs.

Test a new archive in a separate directory with a backup of the entire data directory. For the HUD regression test compile `tests/check_unit_grid.c` as C11 with `src/guest_runtime` on the include path. Pass the player's own `fcv1p1.rpk` and `forcecommand.rpk` in that order. The test checks the two selection sizes and the script used to restore saved selections.

Review [third-party obligations](THIRD_PARTY.md), the local changes and the game-specific metadata before distribution. The ignore file intentionally excludes all new files unless explicitly staged. Keep game data, generated source, local builds, test reports and credentials out of Git.

## Rebuilding the movie tools

Use an x64 Git for Windows installation with Bash and libzstd, Python 3.12 and a short build path without spaces. This constraint only applies to the maintainer's FFmpeg build. Put the three unmodified source archives listed in `INPUTS` in `local/release-tools` under the exact names shown. The separate source ZIP already contains these archives at its root. Also place the MSYS2 GNU Make package listed in `MAKE` and the LLVM-MinGW ZIP listed in `SOURCES` there. Neither Bash nor Make is shipped to players.

Run `python -B scripts/portable/build_media.py`. It validates the inputs, builds the two executables and six DLLs, checks the resulting ZIP digest and creates a separate source ZIP in `local/packages/sources`. Use `--sources-only` to recreate the source ZIP with an already verified media ZIP. The shell script contains the exact configure options. The only generated file added to the extracted FFmpeg source tree is its own VERSION marker to prevent discovery of an unrelated Git revision.

Run `python -B tests/check_portable_movies.py OLD_PACKAGE MOVIES_DE MOVIES_EN --report reference.json`, then repeat with the new package, a different report filename and `--reference reference.json`. Use private working directories for the input movies and reports. The test compares decoded BGRA pixels and stereo PCM samples without opening a window.
