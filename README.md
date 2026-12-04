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
