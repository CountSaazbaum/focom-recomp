# FoCom Recomp - Roadmap

Based on the [v1.1.7.0 Windows preview](https://github.com/CountSaazbaum/focom-recomp/releases/tag/v1.1.7.0) for **Star Wars: Force Commander 1.1**.

I want to make Force Commander easy to play on modern PCs while keeping the feel of the original game. My priorities are reliable saves, a campaign you can play from start to finish, and smooth large-scale battles on Windows. Additional renderers and platforms are possibilities with no release dates yet.

## Available today

- [x] **Portable Windows x64 build.** The launcher imports both of your discs as ISO or BIN/CUE images and reads the official 1.1 patch you supply separately. Recompilation runs on your PC. The package contains no game assets or pre-translated game code.
- [x] **Languages.** The game supports German and English media. The launcher also offers Spanish, French and Italian menus.
- [x] **Graphics and controls.** OpenGL 4.0, widescreen, resolutions up to 4K, monitor and refresh rate selection, borderless fullscreen, VSync, MSAA and SSAA are available. The camera, mouse controls and HUD accommodate widescreen displays.
- [x] **Gameplay.** Testing has covered campaign missions with hangar visits, mission transitions, skirmishes through to victory, and saving and loading. A full campaign playthrough is still pending.
- [x] **Audio and video.** Music, voices, sound effects and cutscenes work on Windows. A separate audio thread for sound effects is available as an experimental option.
- [x] **Diagnostics and performance.** An FPS counter, frame times, CPU samples, GPU timings and crash reports help identify problems. The renderer reuses textures and geometry buffers, avoids unnecessary GPU readbacks and shares some lighting and fog calculations across threads.
- [x] **Updates.** The launcher verifies packages and creates a backup before switching versions. Local builds can reuse translated chunks and unchanged object files. Changes to shared dependencies may still require a full rebuild.

## How FoCom uses the pcrecomp optimizations

The portable build uses [pcrecomp](https://github.com/sp00nznet/pcrecomp) and an additional optimization step for selected 32-bit functions. FoCom Recomp ships the [optimizer](https://github.com/CountSaazbaum/focom-recomp/blob/v1.1.7.0/local/pcrecomp/tools/lift/optimize32.py). The [Windows build script](https://github.com/CountSaazbaum/focom-recomp/blob/v1.1.7.0/scripts/windows/build_update11.py) checks generated function bodies against the [game version 1.1 profile](https://github.com/CountSaazbaum/focom-recomp/blob/v1.1.7.0/scripts/windows/update11-passes.json) and stops the build if they differ.

| Check on game version 1.1 | Result |
| --- | --- |
| Access to emulated CPU state | 32 functions fetch a pointer to the current thread's state once on entry. |
| Additional passes on 5 of those 32 functions | The optimizer removes 5 redundant CPU flag assignments and simplifies 11 x87 multiply-and-store sequences. |
| Regeneration with the released optimizer | All 26 affected C files match the existing 1.1 reference output. |

In earlier tests on game version 1.0, two functions took about 18 to 19 percent less time to run in isolation. The effect on whole battles varied. We still need a controlled comparison to measure how much each pass affects frame times in the current 1.1 build. Translated functions still rely on shared emulated CPU state to work together.

The general-purpose changes are ready for review on a local pcrecomp branch. No pull request has been submitted. Function selection and checksums remain specific to FoCom.

## Next steps on Windows

### Stability and compatibility

- [ ] Document all 24 campaign missions in German and English. Check briefings, hangar visits where applicable, scripted events, victory, defeat, restarts, saving, loading and mission transitions.
- [ ] Repeat long battles with large armies. Watch for pathfinding problems, reinforcement failures, memory growth, audio dropouts and hangs when closing the window.
- [ ] Install on a clean Windows system without development tools. Test first-time recompilation, video playback and low resolutions on older laptops.
- [ ] When the next update ships, upgrade from v1.1.7.0 and restore the backup. Load existing saves after each step.
- [ ] Enable additional game languages only after checking each edition's media, executable, text, voices and videos.

### Performance and recompilation

| Repeatable scenario | What to measure |
| --- | --- |
| Large army with rapid switches between groups 1 through 4 | Selection, HUD updates, CPU state access and brief stalls |
| Units moving and attacking at the same time | Pathfinding, indirect function calls and draw calls |
| Move orders and WASD camera movement on Sarapin | Visible units, effects, audio and asset loading while panning |

- [ ] Repeat each scenario with each optimization enabled and disabled. Match resolution, camera path and graphics settings across runs. Include views toward the center of the map at different zoom levels and camera angles. Compare FPS and the 95th and 99th percentiles of frame time to catch short stalls.
- [ ] Test pcrecomp's CPU context caching, flag and x87 passes independently. Compare register state, memory and gameplay against the reference before adding new functions.
- [x] Prepared the general-purpose optimizer for upstream review with synthetic tests and measurements. The patch excludes game assets and translated game functions.
- [ ] Focus on the most expensive remaining functions. Move more work to other threads only when execution order, unit commands and saves remain consistent.
- [ ] Measure first builds, incremental builds, menu startup and mission loading separately. Identify unnecessary cache invalidations and repeated reads or decompression.

### Graphics and additional renderers

- [ ] **OpenGL first.** Use reference images to isolate remaining visual defects. Measure the cost of texture transfers, draw calls, transparency and anti-aliasing.
- [ ] **Direct3D 11 as a possible Windows alternative.** Test the existing [renderer interface](https://github.com/CountSaazbaum/focom-recomp/blob/v1.1.7.0/src/render/renderer.h) with menus, terrain, units and the HUD. Replay the same battles under both renderers. Use visual accuracy, frame times and memory use to decide whether to continue.
- [ ] **Evaluate Vulkan** if a shared graphics backend would offer enough benefits across platforms. Keep OpenGL as the visual reference.

### RecompLauncher integration

- [x] Checked the manifest in the released ZIP against the SDK schema and verified that the program entry point exists.
- [ ] Confirm developer access and catalog eligibility for a game originally released on PC. Use the actual client to set up, launch and update both supported editions, then reload an existing save.

## Possible longer-term work

- [ ] **Multiplayer.** Start with a LAN game and check whether two instances stay in sync when given the same commands.
- [ ] **macOS.** Once Windows is stable, assess Apple Silicon support, memory addressing, compiler requirements, window management, input, audio and a graphics backend such as Metal.
- [ ] **Linux last.** Implement a native build and platform support for graphics, input, audio and file paths. Repeat the Windows test scenarios on Linux.

## Feedback

I welcome [bug reports, constructive criticism and suggestions](https://github.com/CountSaazbaum/focom-recomp/issues). Please include your Recomp version, the mission, your settings and brief steps to reproduce the issue. Keep personal information and game files out of public reports. I decide which changes go into this project. You're welcome to fork it and build your own version under the applicable licenses.
