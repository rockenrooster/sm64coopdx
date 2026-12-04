![sm64coopdx Logo](textures/segment2/custom_coopdx_logo.rgba32.png)

sm64coopdx is an online multiplayer project for the Super Mario 64 PC port that synchronizes all entities and every level for multiple players. The project was started by the Coop Deluxe Team. The purpose is to actively maintain and improve, but also continue sm64ex-coop, created by djoslin0. More features, customization, and power to the Lua API allow modders and players to enjoy Super Mario 64 more than ever!

Feel free to report bugs or contribute to the project.

Contains some code from:\
[AloXado320/sm64ex-alo](https://github.com/AloXado320/sm64ex-alo) \
[VDavid003/sm64-port-android](https://github.com/VDavid003/sm64-port-android) \
[VDavid003/sm64-port-android-base](https://github.com/VDavid003/sm64-port-android-base) \
[porcino/sm64-port-android](https://github.com/porcino/sm64-port-android) \
[robertkirkman/sm64ex-coop](https://github.com/robertkirkman/sm64ex-coop)

## Initial Goal (Accomplished)
Create a mod for the PC port where multiple people can play together online.

Unlike previous multiplayer projects, this one synchronizes enemies and events. This allows players to interact with the same world at the same time.

Interestingly enough though, the goal of the project has slowly evolved over time from simply just making a Super Mario 64 multiplayer mod to constantly maintaining and improving the project (notably the Lua API.)

## Documentation

sm64coopdx is moddable via Lua, similar to Roblox and Garry's Mod's Lua APIs. To get started, click [here](docs/lua/lua.md) to see the Lua documentation. If you want to contribute to the repo, you can view the C documentation [here](docs/c/c.md).

## Wiki
The wiki is made using GitHub's wiki feature, you can go to the wiki tab or click [here](https://github.com/ManIsCat2/sm64coopdx/wiki).

## Community
We have an official Discord server open to the public [here](https://discord.gg/TJVKHS4).

## Owner notes 11/5/2026
This project is considered complete, not further work, unless owner specifies.

## Performance pass 12/3/2026 (owner request)
Measured on the Motorola One 5G Ace (SD750G, Adreno 619, 2400x1080), heavy-level tour (BOB, WF, JRB, LLL, CCM, THI, TTM, castle grounds):
- Display (SurfaceFlinger, vsync on): BOB 40 fps / P95 33.7 ms -> 58-59.5 fps / P95 17.1-17.4 ms; JRB 49 fps / P95 33.6 ms -> 59.3-59.9 fps / P95 17.1-17.2 ms; the other levels stayed at 59.9 fps.
- Throughput (vsync off, unlimited fps, old vs new renderer paths in one process): BOB 39-43 -> 177 fps, JRB 50 -> 177 fps, WF 93-108 -> 181-190 fps, others 135-163 -> 178-190 fps.
- GPU busy (kgsl gpubusy at 60 fps) dropped 10-25 points (LLL 80% -> 52-57%).

What changed:
- `gfx_pc.c`: a re-load of the texture that is already bound no longer flushes the batch (30-53% of all draws in the heavy levels); vertex attributes use a u8->float table and per-triangle constants instead of per-vertex divides (bit-identical output); loop invariants hoisted out of `gfx_sp_vertex`; shader/combiner pools 64 -> 512 (64 overflowed in normal play: programs were rebuilt and leaked).
- `gfx_opengl.c`: vertices go through one persistent coherent mapping (EXT/ARB_buffer_storage, 4 fenced segments) drawn with `glDrawArrays(first)` instead of `glBufferData` per batch; one VAO per program; uniforms only sent when they change; fragment programs specialized at compile time (3-point vs plain sampling, shader-flag effects only while a Lua shader flag is on) instead of per-pixel uniform branches.
- `rendering_graph_node.c` / `misc.c`: matrix interpolation decomposes each matrix once per game tick instead of every rendered frame, and skips matrices that did not move (75-80% of them).
- `dynos_mgr_tex.cpp`: texture override lookups use `find()` (`operator[]` inserted an entry for every texture drawn, on every import).
- `Android.mk`: `-Wl,-Bsymbolic-functions` (PLT slots 5771 -> 459).

Measuring (all off by default):
- `.\phone-perf.ps1 -Seconds 285 -Tour [-Unlocked] [-AbPerf] [-NoPerfLog]`: SurfaceFlinger windows, big-core clocks, GPU busy, thermal; with the perf log the per-phase CPU times (logcat tag `sm64perf`). `-Tour` runs `phone-perf-tour.lua` muted, `-Unlocked` turns vsync off with unlimited fps (the in-game fps is then the throughput); the player's `sm64config.txt` is put back afterwards.
- Phone: `adb shell setprop debug.sm64.perf 1` (per-phase ms, draws, compiles every 5 s), `setprop debug.sm64.abperf 1` (alternates the old and new renderer paths every 5 s window). PC: `SM64_PERF=1`, `SM64_AB_PERF=1`, `SM64_AB=1` (renders a frame per second with both paths and compares the pictures), `SM64_INTERP_CHECK=1`, `SM64_SHOT_AT=20,40` + `SM64_SHOT_DIR=dir`, `SM64_NO_PERSISTENT=1`, `SM64_GFX_LEGACY=1`; Windows needs `--console` for the output.
- Phone test setup: the game's user folder is `/sdcard/com.maniscat2.sm64coopdx/user` once it has all-files access (`appops set --uid com.maniscat2.sm64coopdx MANAGE_EXTERNAL_STORAGE allow`); a valid ROM copied there skips the ROM picker. From Git Bash, prefix adb with `MSYS_NO_PATHCONV=1`.
- Every change was checked with `SM64_AB=1` on every main level and the pause menu: identical pictures, except 1 LSB in a few pixels of some frames from the specialized shaders.
- Backups of the original files: `_backup/2026-12-03-perf` (original APK: `sm64coopdx-debug.orig-installed.apk`).

## Performance pass 12/4/2026: steady frames (owner request)
Measured on the Motorola One 5G Ace (SD750G: 2 fast + 6 slow cores, 60 Hz, Android 11) and a Samsung SM-X230 tablet (MT8775: 4 fast + 4 slow cores, 60/90 Hz, Android 16), with the level tour and with `phone-perf-roam.lua` (the same levels, a camera flying laps: a moving view as in play).

What changed:
- Render thread (`gfx_rthread.c`, Android only by default): the game thread records the frame's GL calls, a second thread replays them and swaps, so the GL driver and the blocking swap overlap with the next frame's work. Vsync off, unlimited fps: 172-191 -> 209-232 fps (JRB 179 -> 183), P95 frame time 9-10 -> 7.2-8.5 ms. With vsync the game thread begins a frame only once the render thread has the window buffer of the frame before ("late start"): frame begin to swap 33.2 -> 23.4 ms at 60 Hz.
- Display clock (`pc_main.c`): with vsync each frame is on screen for one refresh, so the game time a frame shows now steps by one measured refresh period and follows the swap times slowly, instead of being the wall clock at the frame's start (the first frame after a game tick was late by the tick's run time: motion judder at a steady 60 fps). Game time from one shown frame to the next, P5/P95: phone 9.1/25.8 -> 16.4/17.0 ms (16.7 is even), tablet 10.5/22.2 -> 16.3/16.7 ms, 10.9/11.1 ms at 90 Hz. Same game speed (30.0 ticks/s), survives leaving the app and coming back.
- Core placement (`thread_affinity.c`, Android default `fast`): the game thread and the render thread each get their own share of the fastest cores (2 fast cores: one each). The phone's scheduler kept both on the slow cores. 520 s runs with a moving camera at 60 Hz: 5 s windows with a missed frame 8 and 5 of 86 (scheduler, two runs) -> 0 of 85, level entries included; game thread per tick 6.4 -> 2.4 ms, display list per frame 4.4 -> 1.65 ms; power from USB 918 mW against 867 and 914 mW (no more than the scheduler's runs differ), temperatures unchanged (39-42 C). Only the game thread on a fast core: also 0 of 85, but 945 mW. Both threads sharing the two fast cores: the scheduler stacks them on one. The tablet misses no frames either way (165 s runs at 60 and at 90 Hz, 90.7 fps); its game thread takes 2.2 -> 1.6 ms per tick. A thread inherits the cores of the thread that starts it: the threads the game starts itself (`thread.c`, a mod's audio engine, the network library's start) get all cores (`frame_thread_affinity_release()`); threads a library starts later from the game thread on its own (peer connections) would still share its cores, and no multiplayer session was measured.
- `rendering_graph_node.c`: the per-matrix interpolation records are one contiguous table in display list order instead of one allocation each (every frame walks them, then the renderer loads each matrix: a cache miss per matrix in both places). Game thread work per frame on a slow core at its top clock, 4 levels: phone 20.7 -> 17.4 ms summed (BOB: interpolation 1.70 -> 1.04 ms, tick 4.33 -> 3.95 ms, display list 5.11 -> 4.87 ms), tablet -10%; on a fast core -7% and -9%.
- `gfx_pc.c`: `gfx_sp_vertex` asks for the vertex data of the load after the current one ahead of time (prefetch). Display list time on a slow core -4.4% (phone, all 8 levels) and -2.0% (tablet); on a fast core no change.
- Tried and not kept: asking for the start of the next model's display list ahead of time (-1.3% on a slow core), and for the next surface while walking a cell's floor list (no change).

Switches (Android: `adb shell setprop <name> <value>` before launch; elsewhere the environment variable):
- `debug.sm64.rthread 0` / `SM64_RENDER_THREAD=0|1`: render thread off / on. `debug.sm64.rtlate 0` / `SM64_RT_LATE=0`: no late start (a level's load tick then hides better, for about one refresh more input latency).
- `debug.sm64.showclock 0` / `SM64_SHOW_CLOCK=0`: frames timed by the wall clock again.
- `debug.sm64.affinity` / `SM64_AFFINITY`: `0` (scheduler), `fast`, `big` (both threads on all fast cores), a hex core mask, or `<game>,<render>` masks (`80,40`).
- Measuring: `debug.sm64.interpcheck 1` / `SM64_INTERP_CHECK=1` (every interpolated matrix against the uncached path, `interpcheck` lines in the perf log), `debug.sm64.abperf 2..9` / `SM64_AB_PERF=2..9` (a change under test, wired to a bit of `gPerfExperimentOff`, off in every other perf window: `[on]` / `[off]` lines), `debug.sm64.rtskip N`, `debug.sm64.rtspin 1`, `debug.sm64.rtahead N` (see `gfx_rthread.h`).
- `phone-perf.ps1`: `-Roam`, `-Affinity <setting>`, `-CpuBench` (vsync off, spinning waits, 2 frames drawn per refresh: compare the game thread's ms per frame, repeatable to under 1% on the phone), `-AbExp N`, `-NoShowClock`, `-NoLate`, `-NoRThread`, `-InterpCheck`, `-Resume` (home screen and back, 40 s in), `-Shot` (screenshot at the end), `-Profile N` (simpleperf, call graphs); each run logs the game time step per frame (`step`), ticks per second, core temperatures and the mean power drawn from USB (battery full).

Notes:
- The tablet shows 90 fps only if its 90 Hz screen mode is on (`settings put secure refresh_rate_mode 2`; the game follows whatever the display runs at).
- On Android the "auto" frame rate mode is paced by the display even when VSync is off in the options.
- The first run after an install compiles its shaders (the system's shader cache is emptied by an update): hitches of 30-50 ms where a new material first shows; later runs load them from the cache in under 5 ms.
- Backups of the files as they were before this pass: `_backup/2026-12-04-pacing`.
