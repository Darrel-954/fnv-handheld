# FNV on a handheld: working notes

> **About this file.** This is the development log of the port, kept as working notes during development
> (largely with a coding agent). Addresses, device names and paths of the original setup are replaced by
> placeholders (`<repo>`, `root@<device>`, `<bench-pc>`). "The user" is the original developer. The `recomp/`
> folder was a submodule (branch `rg35xx` of fnv-web-recomp) during development; here it is a plain folder.
> To build, follow README.md (`build.sh`, or `build.bat` on Windows); the "Rebuilding from scratch" commands below are what that script runs.

Fallout: New Vegas (the user's own Steam copy) running natively on an **Anbernic RG35XX Pro** and on R36S-style
clones. It uses the static
recompilation from [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp), which is built on
[momusdigital/fnv_decomp](https://github.com/momusdigital/fnv_decomp). The goal is to see how far it can be pushed;
"potato" quality is expected.

Keep this file current: what was done, what is planned, and what a newcomer must know. Commit regularly: this repo,
and the `recomp` submodule's `rg35xx` branch.

**Current state (2026-12-09):** the game is playable on the device from the ports menu, with graphics (GLES 3 on the
Mali blob, ETC2 texture pack), sound effects, voices, music, controller, all five DLC. The shipping build is
**aarch64 + PGO + graphics** (`fnv_a64gfx`, build command below); armhf and i686 builds still work for experiments.
Typical frame rates with the default low preset: open exteriors 20-25 fps (GPU-bound), light-heavy interiors ~24 fps
with Fast interior lighting, the Strip ~29. The main open problem was memory: the game's pools only grow, and the
working set (~650-720 MB with ~200 MB of unswappable Mali memory) exceeds the 975 MB device, so roaming thrashed
zram. Now the port triggers the game's own dormant memory-reclaim GC (`FNV_MEM_GC_MB`, default 700) and uses a 32 MB
command ring: swap held at <=112 MB on the travel route (was 200+). Open stability issue: an intermittent Havok
island-sort race on cell changes ("Stability items"). Remaining options: "Optimization options
left" below. History reads top to bottom; later sections supersede earlier numbers.

## R36S clone (RK3326 / ArkOS) support and 2026-12-12 work

The port now also runs on an **R36S clone**: ArkOS (Ubuntu 19.10 base, kernel 5.10-arkos4clone), Rockchip **RK3326**
(4x Cortex-A35), **Mali-G31 MP2** on the same blob driver as the RG35XX Pro (`libmali-bifrost-g31-rxp0-gbm`, release
`g29p1-12eac0 / rk_so_ver 5`), 977 MB RAM + 1 GB zram, a **DRM/KMS console** display (EmulationStation runs on tty1 via
`/usr/bin/emulationstation/emulationstation.sh`; there is no X or Wayland server). Two card slots: `/roms` (mmcblk0,
system + roms) and an optional faster `/roms2` (mmcblk1, 239 GB exFAT) -- the game was installed under
`/roms2/ports/fnv`. ssh is `ark@<device>`; **`ark` has passwordless sudo** and is in the `video`/`input` groups (can open
`/dev/dri/card0`, but *not* `renderD128` -- it is not in the `render` group). The RG35XX Pro/H700 ssh is a **root login
with no `sudo` installed** -- never use `sudo` there.

**The glibc blocker and its fix (the big one).** The clone's system glibc is **2.30**, but the binary is built against
the Arm toolchain's glibc **2.42** and carries `GLIBC_2.32`-`2.38` version requirements, so it would not load. The
device already ships a complete **`/opt/glibc-2.42/64`** runtime (loader, libc, libm, libpthread, libdl, librt,
libresolv, libstdc++). Fix: build a separate variant linked against it --
`FNV_LDFLAGS="-Wl,--dynamic-linker=/opt/glibc-2.42/64/lib/ld-linux-aarch64.so.1 -Wl,-rpath,/opt/glibc-2.42/64/lib"`
(variant `a64r36s`; the H700 variant `a64h700` is the same objects relinked with the normal system-glibc linker). Then
launch with **`LD_LIBRARY_PATH=/opt/glibc-2.42/64/lib`** so the whole glibc *family* (libc/libm/libpthread/...) stays
2.42-consistent -- `RUNPATH` alone only covers the binary's direct libc/libm, and a system lib's transitive
`libpthread` would otherwise pull the 2.30 copy and fault (`__libc_pthread_init@GLIBC_PRIVATE`). **Order matters:** put
`/opt/glibc-2.42/64/lib` *first*, then the multiarch dirs, or the binary grabs the system 2.30 libc and fails.

**Device-specific launch quirks on the clone (all of these bit us):**
- **Video driver:** DRM/KMS console, so `SDL_VIDEODRIVER=kmsdrm` (the front end only forces `wayland` when
  `WAYLAND_DISPLAY` is set -- host_linux_gfx.cpp:124 -- so on ArkOS SDL auto-detects the console driver, same stack
  EmulationStation uses). No Wayland.
- **EmulationStation holds the DRM master:** ES (on tty1) owns `/dev/dri/card0`, and `emulationstation.service` has
  `KillMode=control-group`, so stopping it kills its whole cgroup. The game must therefore run in a *separate* unit to
  survive ES being stopped: the ports entry uses **`systemd-run --user --unit=fnv-play`** (a user unit, no root), *not*
  `systemd-run --unit=` (a system transient unit), which fails for `ark` with "Interactive authentication required".
  A plain `setsid` child would also be killed with ES's cgroup. Stop ES around the run (`sudo systemctl stop
  emulationstation.service`), restart it after.
- **Controller mapping:** the pad is a **"GO-Super Gamepad"** (odroidgo3 joypad, usb `484b:1100`, `/dev/input/js0`). Its
  mapping lives in ArkOS's PortMaster database (`/opt/system/Tools/PortMaster/gamecontrollerdb.txt`, plus `knulli/` and
  `batocera/` variants), *not* in the binary's built-in H700 fallback. Set **`SDL_GAMECONTROLLERCONFIG_FILE`** to that
  file (the front end's `open_pad()` already honours it) or A/B come up swapped and Start/Select are dead. The clone's
  `docs/` is a fresh assembly with no saved display prefs, so graphics fall back to the low preset; the H700's `docs/`
  carries the user's saved prefs (notably higher `fLODFadeOutMult*`), which is why an unmatched A/B confounded draws.
- **Vulkan ICD path:** the `/opt` glibc-2.42 loader does **not** search the multiarch dir, so it cannot find
  `libMaliVulkan.so.1` (in `/usr/lib/aarch64-linux-gnu`) and Vulkan init fails -> the port falls back to GLES. Adding the
  multiarch dirs to `LD_LIBRARY_PATH` (after `/opt`) makes the ICD reachable and Vulkan works; `FNV_GFX_API=gles` forces
  GLES. PPSSPP (system glibc + system loader) confirmed the blob's Vulkan is healthy on this GPU ("Found working Vulkan
  API!", Mali-G31, api 1.3.303).
- **Installer (unified 2026-12-16):** `build.sh` asks for the device, then the distribution (`--device`/`--distro`,
  `--list`); each pair is a profile `setup/targets/<device>-<distro>.sh` (`T_*` variables, documented in
  `setup/targets/README.md`): glibc to link against (non-empty `T_GLIBC` -> variant `a64gfx_<cksum>` with
  --dynamic-linker + rpath), frontend stop/start, detach command, SDL video env, default API, Vulkan library folders,
  pad databases, ports folders. The profile is copied to `fnv/target.conf`; the generic `scripts/device/play.sh` and
  ports entry read it on the device. `LD_LIBRARY_PATH` is set on the game command only (the /opt glibc breaks system
  programs: env/grep fail with GLIBC_2.35 not found). `--deploy USER@HOST` copies over ssh (docs/ never overwritten).
  Replaces `scripts/install-r36s.sh`. Launcher dry-run verified on both devices (2026-12-16).

**ASTC / AFBC (checked on both devices via a headless Vulkan probe, `dlopen`s libvulkan + queries physical-device
features):** both Mali-G31 blobs report **`textureCompressionASTC_LDR = YES`** (and the GLES extensions
`GL_KHR_texture_compression_astc_ldr/hdr/sliced_3d`) and `textureCompressionETC2 = YES`, `textureCompressionBC = no`.
So ASTC is available on *both* devices, but the port uses the **ETC2** pack (`textures.etc2pack`) and does not use ASTC
-- re-encoding as ASTC + adding ASTC upload formats is a possible future quality/size win, not done. **AFBC** is the
real differentiator: GPU reg `AFBC_FEATURES` (0x04C) reads **H700 = 0x00010001 (no AFBC hardware)** vs **RK3326/clone =
0x00000000 (AFBC present)**; that is why the blob is binary-patched to disable AFBC on the H700. kbase does not expose
that reg to userspace.

**Performance (clone, Vulkan, diagnosed live):** at the porch and on the Strip the bottleneck is the **main game thread
(CPU-side frame production)**, not the GPU or memory -- the renderer sits ~60-90% idle "waiting for the game", GPU
utilization is ~69-79% (headroom), `vmstat` si/so ~ 0 (no zram thrash), and per-thread CPU shows `Main` pegged at about
one core with `gfx` (renderer) second. `perf` is not installed on the clone, so no function-level profile there.

**Very Near draw distance + fair A/B (2026-12-12):** added a 5th Display value, **Very Near = 5000 units** (half of
Near), extending `add_display_option` past its 4-value limit (`v4`/`l4`/`args[12]`/`n=5`; the game's variadic option
ctor 0x007d6350 accepts five -- it registered cleanly on both, no crash). Fair A/B at the porch (headless `FNV_BENCH=20`,
both devices at matched minimum settings via `FNV_INI_EXTRA` forcing kLowPreset + iSize 320x240, ES stopped on both):
Very Near culls ~**3.2x** more objects (545 -> ~1727 of ~3030-3240 tested) and cuts draws/prims hard; fps rises on both
-- **clone 21.14 -> 24.33 (+15%)**, **H700 34.18 -> 40.21 (+18%)**. At matched settings the scene loads are comparable,
and the **H700 is ~62-65% faster than the clone** at the porch (Near 34.18 vs 21.14; Very Near 40.21 vs 24.33).

**Deployment (2026-12-12):** the Very Near binaries are deployed as `fnv_a64gfx` on both devices (clone `/roms2/ports/fnv`,
H700 `/storage/roms/ports/fnv`), each previous binary backed up as `fnv_a64gfx.pre-vn`. The H700's `.pre-vn` is the BOLT
+ PGO shipping build; the deployed H700 Very Near binary is plain `-O3`, so it gains the option but loses ~3-6%
(BOLT/PGO) versus that backup -- PGO/BOLT can be redone for parity. Both deployed binaries were smoke-tested headless:
the 5-value Draw Distance option registers and frames present, no crash.

## Rules

- **Autonomous mode (user, 2026-12-07, CPU phase):** work until manually stopped, pick from the recommendations, build
  and A/B variants without asking. Since the graphics work (2026-12-08) the user directs the work step by step and
  plays on the device; act on their requests and report back.
- **Never modify the Steam install** (`<Steam library>/steamapps/common/Fallout New Vegas`).
  Work on copies.
- **Never commit anything derived from the game**: the exe, data, lifted C++ (`recomp/out/`), shaders, caps dumps.
  Both `.gitignore` files enforce this. Never publish or share game files.
- **Build on the build PC** (this machine). **Benchmark on the bench PC or the device, never on the build PC**: the
  user works on it, so its numbers are unreliable.
- On the device, the user allows stopping EmulationStation for tests (`systemctl stop essway.service`). Always start
  it again afterwards (`devbench.sh`/`devgfx.sh` do; if you kill one of them early, start it yourself). Don't kill
  anything else there without asking.
- **The user plays on the device.** Before any device run, check `ps -o pid,args | grep fnv_`: a game logging to
  `play.log` is theirs; do not launch next to it (two games swap each other to death) and never kill it. Read its
  log and `/proc` freely.
- Stop your own device runs by PID (`ps -o pid,args`, then `kill`). `pkill -f`/`pgrep -f` inside an ssh command
  match the ssh shell's own command line and kill it first.
- System settings on the device (zram, GPU/CPU clocks, kernel knobs) need the user's OK.
- Screenshots: device captures (`grim`) or the game window only; never the build PC's full desktop (private windows).

## Machines

| Role | Address | Notes |
| --- | --- | --- |
| Build PC | local | Arch, 16 threads, clang 23, mingw-w64, Wine. |
| Device | `root@<device>` | RG35XX Pro: Allwinner H700, 4x Cortex-A53 at 1.42 GHz max, 975 MB RAM + 1 GB zram swap, Mali-G31 (blob driver, GLES 3.2; Vulkan blob 64-bit only), 640x480. ROCKNIX (64-bit kernel 7.2, 64-bit userland plus 32-bit libraries in `/usr/lib32`), Sway + EmulationStation. `perf` with A53 counters is available. The port is in `/storage/roms/ports/fnv` (exFAT: case-insensitive, about 46 GB free). |
| Device (R36S clone) | `ark@<device>` | R36S-style clone: Rockchip RK3326, 4x Cortex-A35, Mali-G31 MP2 (blob), 977 MB RAM + 1 GB zram, DRM/KMS console (EmulationStation on tty1, no X/Wayland). ArkOS (Ubuntu 19.10 base); `ark` has passwordless sudo, is in video/input (not render). System glibc 2.30 vs the binary's 2.42 -> run against `/opt/glibc-2.42/64`. Game in `/roms2/ports/fnv` (or `/roms/ports/fnv`). See "R36S clone" above. |
| Bench PC | `<user>@<bench-pc>` | Ryzen 5 1600X, Ubuntu 26.04, no sudo, no 32-bit userland (so i686 builds link `-static`). Holds the device's data set in `~/fnv-bench`. Slower than the build PC, so CPU wins show more clearly. |

## Layout (`<repo>`)

| Path | What it is |
| --- | --- |
| `recomp/` | Submodule: fnv-web-recomp, branch **`rg35xx`** (local only, not pushed). All port code lives here. |
| `recomp/port/recomp/host_linux.cpp` | **The Linux host** (new): maps the exe at 0x00400000, guest memory from anonymous mmaps, imports go to the PAL, crash handler, Fallout.ini seeding, boot/memory/fps log, `FNV_BENCH`. |
| `recomp/tools/recomp_build_linux.py` | **Build**: `FNV_TARGET=armhf` (default), `aarch64` (shipping) or `i686`. `FNV_GFX=1` adds the SDL2/GLES front end (`host_linux_gfx.cpp`, `gfx_gles.cpp`, `gfx_d3dbc.cpp`), `FNV_PGO=generate|use=<profdata>`, `FNV_CC=gcc`, `FNV_OPT`, `FNV_CFLAGS`, `FNV_LDFLAGS`, `FNV_LTO=1`, `FNV_ORDER`; `FNV_VARIANT=name` builds in `out/recomp/linux_<arch>_<name>/`. |
| `recomp/port/recomp/` | Port code: `host_linux*.cpp` (host, front end), `gfx_*` (GLES renderer, shader translator), `pal_*` (Win32/D3D9/DirectSound/DirectShow/XInput/Vorbis emulation), `fnv_hooks.cpp` + `fnv_hooks.txt` (hooks on game functions: light cap, menu options, task manager lock, occlusion, ...), `pal_start.cpp` (scripted starts, console lines). |
| `recomp/out/recomp/` | Generated, git-ignored: `recomp_NN.cpp` (64 shards of lifted C++, about 308 MB), `import_table.inc`, `com_tables.inc`, `d3d9_caps.inc`, builds. |
| `recomp/out/cache/` | Lifter caches (whole-.text disassembly). **If a lifter run dies, delete them**: an empty `.dis` is trusted and makes the next run crawl. |
| `fnv_decomp/` | Clone of the decompilation (names, `build/units.json`, `build/image_check.json`), not tracked. |
| `toolchains/` | Arm GNU toolchains 15.2 (armhf and aarch64: sysroots, libstdc++, g++), `aarch64-clang-rt` / `armhf-clang-rt` (profiling runtimes for PGO). Not tracked. |
| `sysroot-aarch64/`, `sysroot-aarch64-panfrost/` | The device's SDL2/EGL/GLESv2/libmali (or Mesa) libraries and headers for linking the graphics build. Not tracked. |
| `work/texpack/` | The ETC2 texture pack (`textures.etc2pack`, 1.77 GB, copied to the device). Not tracked. |
| `tools/winprobe/` | Stub `steam_api.dll` with probes for comparing against the stock game under Wine. |
| `profiles/` | Link order file(s). PGO profiles are in `recomp/out/recomp/merged_*.profdata` (not tracked). |
| `venv/` | Python venv with `capstone` (the lifter needs it). Not tracked. |
| `game/FalloutNV.exe` | The Steam exe after Steamless (SteamStub 2.1 removed). All 16 fnv_decomp probes match (1.4.0.525). Not tracked. |
| `game/pc/` | Local i686 run folder (exe + INIs, `Data` symlink to the Steam install). Not tracked. |
| `game/mobile/` | Shrunk archives from `tools/mobile_archives.py`: Textures 1197→161 MB, Textures2 961→166 MB (256 px cap, 128 for normal maps), Sound 851→532 MB. Not tracked. |
| `wineprefix/`, `dl/` | Wine prefix (Steamless, caps dump) and downloads (Steamless 3.1.0.5, toolchain tarball). |
| `scripts/` | `build_deploy.sh` (build an armhf variant, upload, optionally `--bench`), `remote_bench.sh` (build an i686 variant, bench on the bench PC), `symprof.py` (symbolize `perf` samples). `device/` (run on the device): `play.sh` + `Fallout New Vegas.sh` (ports-menu launcher), `devgfx.sh` (windowed run with screenshots), `gfxrun.sh` (graphics benchmark from a save), `route.sh` (travel route memory test), `sky.sh` (sky save + whole-game perf record), `mods.sh`, `fps.sh`, `memmap.sh`, `thr.sh`, `sys.sh` (see "Tests and benchmarks"), `devbench.sh` / `devprof.sh` (headless bench/profile). |

The device folder (`/storage/roms/ports/fnv`) holds `fnv_a64gfx` (the play build, stripped), `FalloutNV.exe`, the
INIs, `play.sh`, the device scripts, `textures.etc2pack`, `shadercache/`, `docs/` (the game's My Games folder: saves,
`Fallout.ini`, `port.ini` with the port's own options, `plugins.txt`) and `Data/`: FalloutNV.esm, Update.bsa, Misc,
Meshes and Voices1 BSAs, the shrunk Textures, Textures2 and Sound BSAs, `Shaders/`, `Sound/` (radio songs), `Music/`,
the DLC (Dead Money, Honest Hearts, Old World Blues, Lonesome Road, Gun Runners' Arsenal, Courier's Stash; enabled) and the
user's mods (installed, disabled). Courier's Stash (Caravan, Classic, Mercenary, Tribal packs) copied and enabled 2026-12-09 (previous load order in
`plugins.txt.before-stash`). Not copied: `Video/` (Bink is not supported). Test
binaries are `fnv_<variant>`. The launcher is `/storage/roms/ports/Fallout New Vegas.sh`.

## Rebuilding from scratch

```sh
P=<repo>; cd $P/recomp; export FNV_DECOMP=$P/fnv_decomp
$P/venv/bin/python -B tools/recomp.py --exe $P/game/FalloutNV.exe --shards 64     # ~70 s
$P/venv/bin/python -B tools/gen_import_table.py --exe $P/game/FalloutNV.exe
$P/venv/bin/python -B tools/gen_com_tables.py                                     # Wine headers
# d3d9_caps.inc: i686-w64-mingw32-g++ -O1 -static tools/d3d9_caps_dump.cpp -ld3d9, run under Wine > out/recomp/d3d9_caps.inc
python3 -B tools/recomp_build_linux.py                 # armhf, ~70-80 s on 16 threads
FNV_TARGET=i686 python3 -B tools/recomp_build_linux.py # x86 debug/bench build
# the shipping build (aarch64 + PGO + graphics), installed as fnv_a64gfx:
FNV_JOBS=8 FNV_TARGET=aarch64 FNV_GFX=1 \
  FNV_PGO=use=$PWD/out/recomp/merged_a64pgo.profdata FNV_VARIANT=a64gfx \
  systemd-run --user --scope -q -p MemoryMax=12G -p MemorySwapMax=0 python3 tools/recomp_build_linux.py
llvm-objcopy --strip-debug out/recomp/linux_aarch64_a64gfx/fnv_linux /tmp/fnv && rsync -t --no-perms /tmp/fnv root@<device>:/storage/roms/ports/fnv/fnv_a64gfx
```

Run (device): `play.sh` (what the ports menu runs), or `devgfx.sh <tag> ./fnv_a64gfx "<screenshot seconds>" [ENV=..]`
for tests. Headless: `./fnv_<variant> --exe /storage/roms/ports/fnv/FalloutNV.exe --docs /storage/roms/ports/fnv/docs
--log /tmp/x.log` with `FNV_HEADLESS=1`.

Host environment variables (more in the sections below):
- `FNV_START=quick|house|strip|at:<ref>[,x,y,z[,a]]|load:<save>`: scripted starts (empty: plain main menu).
  `quick` skips the opening by console, so its saves get the character-creation name menu when leaving Goodsprings.
- `FNV_CONSOLE="line;line"`: console lines on arrival (e.g. `tgm`, `fov 50`). `FNV_ROUTE="secs:line;..."`: timed
  console lines after arrival. `FNV_SAVE=<name>[,s]`. `FNV_INPUT_SCRIPT="ms:p<hex>,..."`: pad/key steps.
- `FNV_INI="key:Section=value;..."` (the graphics preset sets it), `FNV_INI_EXTRA` (on top; last entry wins),
  `FNV_GFX_PRESET=none`.
- Graphics: `FNV_HEADLESS=1`, `FNV_IMAGESPACE=on|menus|off`, `FNV_MAX_LIGHTS` (interior light cap), `FNV_OCCLUSION=0`,
  `FNV_FPS=0` (overlay), `FNV_FPS_CAP=<n>` (0 = uncapped; overrides the menu), `FNV_SHADER_CACHE`, `FNV_SHADER_ASYNC`, `FNV_GFX_DEBUG` bits, `FNV_GFX_SNAP`.
- Audio: `FNV_AUDIO=0`. Input: `FNV_PAD=0`, `FNV_PAD_LAYOUT=position`, `FNV_RUMBLE=1`.
- `FNV_BENCH=<s>`: measure the frame rate that long, 10 s after the porch, then exit.
- `FNV_FS_TRACE=1`: log file opens and lookups. `FNV_TRACE_IMPORTS=1`: log every import call.
- `FNV_MEMORY_ORDER=x86|weak`: the default is weak on ARM.
- `FNV_DRAIN_RING=1`: run a renderer ring with a drain consumer. Off by default: draws are dropped.
- `FNV_FIXED_AREA_MB`, `FNV_WIDTH`/`FNV_HEIGHT` (default 640x480).

## Things to know

- **Targets:** the recomp assumes guest pointers are host pointers in a 32-bit space, and the PAL stores host
  pointers in guest u32s (as in wasm32). armhf (32-bit) was first. The **aarch64** build (now shipping) keeps every
  guest-visible block below 4 GB (binary at 0x20000000, guest arena 0x40000000-0xa7000000, brk pinned by re-exec
  without ASLR; see "Planned (CPU)" item 7). Anything the game reads through a pointer (decoded audio, COM objects,
  vorbis_info) must come from `low_alloc`/`low_calloc`, not plain malloc/mmap.
- The device kernel has **no `COMPAT_ALIGNMENT_FIXUPS`**: unaligned LDRD/LDM/VLDR kill a 32-bit (armhf) process. Guest
  accesses use `aligned(1)` types on `__arm__` (`fnv_recomp.h`). Keep it that way for any new guest-memory access.
- The binary is linked at `0x20000000` (`--image-base`), above the exe image (0x00400000–0x01409000). The game's
  fixed-address heap reservations are granted inside a 1280 MB `MAP_NORESERVE` area.
- Paths are case-insensitive in `pal_fs_std.cpp` (the game uses `Data`, `DATA` and `data`). On a case-sensitive
  filesystem, missing this gives an `InterfaceManager` null-pointer crash.
- A first start without `My Games/FalloutNV/Fallout.ini` dies with **R6025 pure virtual call** in the tasklet
  threads. `seed_ini()` copies `Fallout_default.ini` the way the PC launcher does.
- The upstream dev used the GOG exe. The Steam one imports `steam_api.dll`, which `gen_import_table.py` treats as
  cdecl; the PAL answers "no client".
- The exe has effectively no `lock`-prefixed instructions. Atomics come through the `Interlocked*` imports, which are
  real atomics in the PAL.
- Debug on the PC with the i686 build first (same lifted code, local full data). Map guest addresses to names with
  `fnv_decomp/build/units.json` and the disassembly cache. Lifted functions are named `f_<addr>`, so `perf` and gdb
  stacks are readable.

## Tests and benchmarks (how to run each kind)

Every kind of test used so far, how to run it, and how to read it. Details and results are in the history sections.

**Hygiene (all device runs):** check first that the user is not playing (`ps -o pid,args | grep fnv_`; a game
logging to `play.log` is theirs). Device runs take `flock /tmp/devbench.lock` (one game at a time) and stop
EmulationStation, restarting it after the last queued run; if you kill a run early, `systemctl start
essway.service` yourself. Never benchmark on the build PC. Prefer A/B with **one binary and an env switch** (same
code layout). Noise: headless porch runs agree within ~0.3%; graphics runs ~1-3% (repeat anything under 3%); memory
samples swing ~50 MB (compare series, not points).

### Saves and scenes
No saves are in this repository (they are game data). Saves go in `fnv/docs/My Games/FalloutNV/Saves/` on the
device; `FNV_START=load:<name>` loads `Saves/<name>.fos`.

Starts that need no save:

| Name | What | Used for |
|---|---|---|
| `FNV_START=quick` | scripted new game, out to Doc Mitchell's porch (opening skipped by console) | `devbench.sh`, `devprof.sh`, headless CPU bench |
| `house`, `strip`, `at:<ref>[,x,y,z[,a]]` | Doc's interior, Lucky 38 plaza, any persistent ref | headless/graphics scenes |

Saves the scripts can make themselves (`FNV_SAVE=<name>[,seconds]` saves once a scripted start has been there that
long):

| Save | Make it with | Used for |
|---|---|---|
| `porch.fos` | `END=130 sh gfxrun.sh mksave FNV_START=quick FNV_SAVE=porch,45` | `gfxrun.sh` default |

Saves you must make by playing (copy them to the name given):

| Save | What it must show | Used for |
|---|---|---|
| `sky.fos` | outdoors, camera pointing straight up at the sky (no geometry in view) | `sky.sh`: frame cost without rendering |
| `route.fos` | anywhere in the Mojave **past character creation** (a `quick`-start save gets the name menu on leaving Goodsprings and stalls the run); or pass `SAVE=<name>` | `route.sh`: travel route, open-world fps/memory |
| optional, any name | e.g. facing a wall with a gun drawn (GPU-bound), the Prospector Saloon (many lights), a close-up of an NPC's face | one-off measurements: `sh devgfx.sh <tag> ./fnv_a64gfx <end_s> FNV_START=load:<name>` |

### CPU (game thread)
- **Headless porch bench**: `scripts/build_deploy.sh <variant> --bench` (armhf) or on the device
  `sh devbench.sh <tag> ./fnv_<variant> [ENV=..]`: quick start, `FNV_BENCH=60`, prints the `[bench]` line (fps,
  swap; swap > 0 means two runs overlapped). aarch64 + graphics builds: add `FNV_HEADLESS=1`.
- **Bench PC (i686)**: `scripts/remote_bench.sh <variant> [runs]` builds static i686 and runs it on
  <user>@<bench-pc> (full clock hits the game's ~100 fps limiter: use the 2.2 GHz-capped numbers).
- **Profiles**: `devprof.sh <tag> ./bin` (perf stat counters for 20 s + perf record 40 s on the porch),
  `scripts/symprof.py` to symbolize; `FNV_STACK_PROFILE` + `scripts/stack_profile.py` (main-thread phases from guest
  stacks); frame-pointer i686 build on the bench PC (`FNV_VARIANT=fp`, `perf record -g`) for inclusive call graphs.
- **Per-thread profile from a save**: `sky.sh <tag> 140` (device) loads `sky.fos` and records every thread; aggregate
  `/tmp/perf_<tag>.txt` per tid and name `f_XXXXXXXX` from `fnv_decomp/build/units.json`; for main-thread phases add
  `NOPERF=1 ... FNV_STACK_PROFILE=/tmp/x.bin FNV_STACK_SECONDS=40` and run `venv/bin/python scripts/stack_profile.py`.
- **Per-thread profile of a graphics run** (renderer vs game thread): find the tid (`ps -T -p <pid>`; threads are
  named `Main`, `gfx`, `gfx-shaders`, ...), `perf record -F 997 -p <pid>` then `perf script -F comm,tid,ip,sym,dso`
  aggregated on the PC (`perf report` printed nothing on the device), or `perf record --call-graph dwarf,8192 -t
  <tid> -- sleep 3` to attribute driver time to GL entry points. `thr.sh` (per-thread CPU %, core busy, major faults)
  and `sys.sh` (user vs kernel time per thread, reclaim counters) for a quick look at a running game.
- **Correctness check builds** for lifter work: `FNV_CFLAGS=-DFNV_X87_CHECK` (x87 depth), `FNV_SSP_CHECK` /
  `FNV_SSP_POISON` (stack slots), `FNV_POISON_KEEP`, `FNV_CHECK_SAVED` (callee-saved registers): run the porch, expect
  zero reports.
- **Compiler/flag A/B**: `FNV_OPT`, `FNV_CFLAGS`, `FNV_CC=gcc`, `FNV_LTO`, `FNV_PGO`, each as its own `FNV_VARIANT`.

### Graphics (fps)
- **`gfxrun.sh <tag> [ENV=..]`** (device; `BIN=./fnv_x` to pick the binary): windowed run, prints the mean of the 5 s
  fps reports in a window after arrival, RSS/swap, message boxes and crashes. Default: `porch.fos`, 10..40 s after
  arrival, stop at 100 s. With `FNV_START=load:<save>`: 30..60 s, stop at 140 (`FROM`, `TO`, `END` override; the
  window must fit before END, or you get 2-3 samples). Screenshot at END: `/tmp/shot_<tag>_<END>.png`.
- **`devgfx.sh <tag> ./bin "<s1 s2 ...>" [ENV=..]`**: windowed run with `grim` screenshots at those seconds; the base
  of gfxrun. Look at screenshots for every rendering change (game window only).
- Settings A/B without rebuilding: `FNV_INI_EXTRA="key:Section=v"` (last entry wins over the preset), console lines
  `FNV_CONSOLE="tgm;fov 50"` (one argument; in scripts quote it, do not build env strings in a loop).
- Mods: `mods.sh` (porch, one run per plugin set; now restores the user's `plugins.txt`).
- `fps.sh <tags>`: fps from presented-frame counts in old logs.
- **Renderer diagnostics** (read the `[gfx] renderer:` split: idle / present+swap / packets): `FNV_GFX_DEBUG` bits 32
  (rasterizer discard), 64 (no draw calls), 128 (trivial pixel shader), 256 (1-pixel scissor), 512/1024 (trace frame,
  per-op GPU time), 2048 (occlusion query per draw); `FNV_GFX_EXP` 1/2 (freeze constants/textures: upper bounds);
  `FNV_GFX_SLOW`, `FNV_GFX_FINISH`; `[gfx] per frame:` attribute/constant counts. Game side: `FNV_PASS_LOG=<frame>`
  (passes per geometry, builder inputs), `FNV_LIGHT_DUMP=1`, `FNV_OCC_LOG=1` / `FNV_OCC_DUMP=<frame>`.
- **Stock game under Wine** (`tools/winprobe`, see its section) to check whether a visual bug is ours.

### Memory
- **Travel route**: `route.sh` (see the memory notes: 12 map markers, god mode, `/tmp/mem_<tag>.txt` every 10 s).
- **Memory census**: `census.sh` (device) splits RSS/swap by address range (guest exe, binary, glibc heap, guest
  arena, BMEM fixed area, libraries, anon) every 20 s during a run, and dumps Mali `mem_allocs` every 3rd sample.
  GC trigger A/B: `FNV_MEM_GC_MB=100000` disables it; `[mem] gc` lines log each trigger.
- **Static scene**: `gfxrun.sh` from `route.fos`; the last `[boot] stage` line has RSS/swap/draws/prims.
- **Inspecting the user's running game (read-only, allowed)**: `/proc/<pid>/status` (VmRSS, RssAnon, RssFile,
  VmSwap), `memmap.sh` or `/proc/<pid>/smaps` grouped by mapping (guest arena = big `[anon]` at 0x40000000.., host
  heap = `[heap]`), `free -m`, `/proc/pressure/memory` (full avg10 = time all tasks stalled on memory),
  `/sys/kernel/debug/mali0/gpu_memory` (driver pages per context; unswappable, counted as RssFile) and
  `ctx/<pid>_<n>/mem_allocs`; logs: `[boot] stage` (rss, swap, brk, arena), `[mem]` (PAL pools: textures, buffers,
  vorbis, sound), `[gfx] memory` (GL objects). Do not attach perf or send input to the user's game.

### Functional tests
- **New game through the menus**: `FNV_START=` (empty) + `FNV_INPUT_SCRIPT=50000:p0002,2000:p1000,3000:p1000` (Down,
  A on New, A on the overwrite-autosave prompt); screenshots every ~15 s. Checks the opening (title theme stops,
  narration and Doc Mitchell's voice), overwrites the device's autosave.
- **Firing**: `FNV_START=load:firetest` + `FNV_INPUT_SCRIPT=70000:pff000000,1500:pff000000,...` (pad word = buttons |
  LT << 16 | RT << 24); `FNV_HOOK_LOG=1` logs task-manager inline runs; `FNV_OBJ_DUMP=<frame>` for stuck smoke.
- **Pip-Boy / menus**: pad steps `p2000` (B, Pip-Boy), `p0010` (Start); `FNV_MENU_LOG=1`. With a controller the game
  ignores the keyboard (`FNV_PAD=0` to use keys). Scripted menu navigation is fragile: the user tests menus by hand.
- **Audio**: `[audio]` every 5 s (L/R peaks, underruns, queue), `[music] play/stop`, `[vorbis]` first stream;
  peaks that stay flat while dialogue should play = something is missing. Nobody can hear the device but the user.
- **Shader translation**: build `gfx_d3dbc.cpp` with a small main over the unpacked shader package and run
  `glslangValidator` on every output (all 1003 of package 013 pass).
- **Save loads with a changed plugin list**: `gfxrun`/`devgfx` from the save; scripted starts auto-dismiss message
  boxes (`[start] message box up`), the user will see them once.

## Status and history

1. **Done:** toolchain, Steamless unpack, lift, Linux host, armhf + i686 builds, data on the device.
2. **Done: headless milestone.** Draw calls are dropped (no renderer yet).
   - Device: main menu at 23 s, Goodsprings porch at 52–58 s, RSS about 300–380 MB.
   - Baseline about 11.6–13 fps on the porch (CPU only, default PC INI).
   - PC (i686, local): menu 7 s, porch 33 s.
3. **Done (2026-12-07/08): CPU optimization**, before graphics (the user's call). Headless porch 11.6 -> 29.4 fps.
   - Baseline profile (A53 perf, main thread about 99% busy): IPC 0.48, L1i miss 23.6/1000 instructions, branch miss
     9.3/1000. Runtime overhead: register write-back/reload at calls 15.7%, indirect dispatch 8.3%, eager parity
     flag 3%.
   - Done (`eac8dad`): flags no longer cross call/ret, so dead flag work vanishes. Armhf text went 67.4→49.2 MB,
     branch misses −32%, porch 57.7→51.9 s. Also a direct-mapped dispatch table for 16-aligned targets.
   - Profile after it: `out_call`/`in_call`/`in` about 13%, dispatch about 5%. x87 instructions are 28.5% of the
     instructions executed in hot lifted code.

   - Done (`8951e2b`): calls outside the CRT skip reloading callee-saved ebx/esi/edi/ebp (FNV_CHECK_SAVED proved
     only CRT helpers change them), and imports dispatch before the hash probe. Bench PC 92.8 → 94.2 fps.
   - Done (`see recomp log: "x87 stack and condition codes in locals"`): x87 state in locals (`FnvX87Local`, mask bit
     1024, the stack array declared by the lifted body as `double x87_[8]`). Pitfalls hit on the way: a
     non-inlined `FnvLocal` constructor, and an array member inside `FnvLocal`, each put every register in memory
     (94 → 68 fps). Text grows (armhf 48.7 → 62.2 MB) but it is still a big win.

Benchmarks (`FNV_BENCH=60` on the porch; runs agree within about 0.3%):

| Build | Bench PC i686 (full clock) | Bench PC i686 (2.2 GHz cap, from 2026-12-07) | Device armhf |
| --- | --- | --- | --- |
| flags across calls (old) | 79.9 | – | 12.33 |
| flags off at calls | 92.8 | – | 14.24 |
| + keep callee-saved, imports first | 94.2 | 59.8 | 14.86 |
| + x87 locals | – | 74.3 | **18.36** |

At full clock the bench PC is near the game's own frame limit (about 100 fps), so use the capped numbers from now on.

   - Done (`f4321cd`): keep calls also skip *storing* ebx/esi/edi/ebp; lifter finds callees that read them as
     inputs (LTCG custom conventions), transitively; poison test (`FNV_POISON_KEEP`, caller-held registers only)
     passes. Device 18.36 → 18.62; with the profile-ordered link (`profiles/porch_armhf.order`,
     `scripts/make_order.py`) **19.24 fps**.

   - Optimisation level (device, porch, ordered link, no tasklets, 2 runs each): `-O2` 19.24/19.21, `-O3`
     19.16/19.22 (no gain, text +1.5%), `-O3 -ffast-math` 19.54/19.36 (+1.2%, within reach of noise). Kept `-O2`:
     fast-math changes NaN/compare semantics the x87 code (FCOM, unordered compares) relies on; not worth the risk.
     (`FNV_OPT` takes one flag only; put extra flags in `FNV_CFLAGS`.)

   - Done (recomp `887094a`, `0ec5374`): **static x87 stack depth** (`recomp/tools/x87_static.py`, run from
     `recomp.py`'s `shards()`). Data flow over each lifted body proves the x87 depth relative to entry; `ST(i)`,
     `FPUSH`, `FPOP` become constant-index locals `x87_[k]` (registers), base `x87b_` = depth at entry (mask bit
     2048, `FnvX87Static`). Per-function summaries (stack inputs n_in, net change delta; fixpoint, only callers of
     changed functions re-analyzed) drive call-site sync: store `depth` and the callee's inputs, reload its inputs
     and results. Unknown callees (indirect, CRT) are guessed from the code after the call (reads ST/pops before a
     push = one float result). CRT region (>= `CRT_LO`, 0x00ec2f00) keeps the run-time stack: its math helpers pass
     values on the stack in ways the model gets wrong (first try crashed in `pow`). Game code: 9918 bodies static,
     50 not (merges at different depths). Check build: `FNV_CFLAGS=-DFNV_X87_CHECK` (logs `[x87] site ...` to
     stderr for any call whose real depth differs); porch run: 0 mismatches. `FNV_X87_DYNAMIC=1` at lift time turns
     it off. Results: device 19.26 -> **21.7 fps** (+13%), bench PC 75.9 -> 84.5 (+11%), text 60 -> 43 MB.
   - `FNV_ALIGNED_FP` (experiment): guest float/double typed aligned(4), so loads are `vldr` instead of `ldr`+`vmov`;
     SIGBUS handler in `host_linux.cpp` emulates misaligned VLDR/VSTR and counts them (`[bench]` line).

   - Depth-store elision (`x87m`, track the depth the FnvCpu holds; 168k -> 40k stores): 21.7 fps, no measurable
     change; kept.
   - **Leaf inliner** (recomp `e343f28`, `6b21e81`; `inline_leaves()` in `recomp.py`, `FNV_NO_INLINE=1` off): direct
     calls to small leaf functions (<= 24 statements, no calls/traps/jump tables; branches and early rets allowed,
     labels suffixed with the call site) become the body on the caller's registers; ret address still pushed.
     7635 leaves, 86.8k call sites (the hottest function, a 1-load getter, has 1764 callers). Device 21.76 ->
     **23.40 fps** (+7.5%); bench PC 84 -> 99.7 (at the game's ~100 fps cap: the bench PC needs a lower clock
     cap to measure further).
   - ThinLTO (`FNV_LTO=1`, without the inliner): 21.7 -> 22.98 (+6%), text 54.5 MB, link ~90 s. Combined with the
     inliner: being measured.
   - `FNV_ALIGNED_FP` (vldr/vstr for guest floats): 21.92 vs 21.6 (+1%), but 75k misaligned stores emulated during
     loading (`f_004f7310`, packed float data; listed in `port/recomp/fnv_unaligned_fp.txt` for byte-safe access).
   - Bench hygiene: `devbench.sh` takes `flock /tmp/devbench.lock` (runs never overlap) and restarts EmulationStation
     only after the last queued run. Two earlier runs overlapped (swap in the [bench] line gives it away).
   - **Thumb-2** (`FNV_CFLAGS=-mthumb`, with the inliner): text 43.2 -> 33.4 MB, device 23.27 -> **24.40 fps**
     (+4.9%; icache). Best build so far. (The SIGBUS VFP fixup handler only decodes ARM mode: no `FNV_ALIGNED_FP`
     with Thumb.)
   - GCC (`FNV_CC=gcc`, Arm GNU g++ 15.2, links with lld) vs clang, same sources (inliner, Thumb-2): GCC text
     42.1 MB vs 33.4 MB, device **21.8 vs 24.3 fps**, build 170 s at 10.9 GB peak (8 jobs). Clang stays.
   - Stack slot promotion results: device Thumb-2 24.3 -> **25.3 fps** (+4%); check and poison builds clean (0
     `[ssp]` reports, poison run finishes). Wider coverage (226k accesses) gave no further gain.
   - Threading re-check on the current best build (`sspthumb`): tasklets 25.37 -> **26.12** (+3%, keep);
     tasklets + `bMTRendering` 25.49 (still a loss). Thread load (top): main 90%, two workers 26% / 17%, device
     44% idle.
   - Direct import calls (`RCALLIAT`: `call [IAT slot]` -> `fnv_iat[]` filled at load; generic stubs stay on
     dispatch; SSP must see them as calls): device porch, tasklets: **26.44/26.60** vs 25.98/25.95 (+2.2%), new best
     (`iatthumb`).
   - House (`FNV_START=house`, Doc Mitchell's interior): tasklets 29.00/28.89, tasklets + bMTRendering 28.75/28.84:
     MT render still a (small) loss even in the cheapest scene. The house is only ~10% faster than the porch.
   - BSParallelTaskManager workers (`FNV_PTM_WORKERS`, device porch, tasklets, `ptmthumb`): 1: 26.64/26.62,
     2: 26.98/27.08, **3: 27.30/27.18** (+2.3%). Default is now 3.
   - Strip (`FNV_START=strip`): first headless device run 33.8 fps, *faster* than the porch (early game, standing
     population only; its cost is probably GPU-side: neon, lights). The first version used `coc StripLucky38` between
     frames and crashed in Havok on an AI thread 3 times in 4; now moveto a persistent plaza marker + setpos.
   - Strip, fixed start (moveto + setpos): 1 worker 32.58/32.55, **3 workers 34.05/34.18** (+4.8%; more actors, more
     gain). Headless, the Strip is lighter than the porch.
   - ModelLoader::ProcessQueuedTasks (stats hook): **455-475 us every frame** walking a 5039-bucket map that held
     nothing in 50000 calls (bench PC). Bucket heads are at `[map+0xc] + 4*i`, all null when empty (dumped), so the
     hook returns "finished" when every head is null (`FNV_QUEUE_WALK=1` restores the walk). Loading unaffected: porch
     draw counts follow the same curve with and without (716 -> ~925 draws). **Device (`qthumb`, 3 workers,
     tasklets): porch walk 27.22/27.23 -> skip 28.70/28.70 (+5.4%); Strip 36.46/36.41.** Best armhf build then
     (superseded by aarch64 + PGO, 29.4).
   - Main-thread call-graph profile (bench PC, frame-pointer build `FNV_VARIANT=fp`, `perf record -e cpu-clock:u -g
     --user-callchains`: kernel callchains are refused at paranoid 2): render 61% (batch render / shader setup 37%,
     culling 17%, accumulate 16%), PostSwapProcess 12.6%, UpdateNonRenderSafeAITasks 8.6%, player 6.4%,
     IOManager/ModelLoader LockFreeMap scan 4.9%, water 4%. Workers idle most of the time. Names: decomp `// @fnv` +
     `// pdb:` lines.
   - Device profile (`sspthumb2`, main thread, perf; IPC 0.44, 17 L1i misses and 10 branch misses per 1000
     instructions): register sync at calls/returns (`in_call_k`, `out_call`, `in`, `out_call_k`) ~11%, indirect
     dispatch ~7% (`fnv_dispatch_fast` 4.1%, `fnv_dispatch` 2.7% = almost all Win32 import calls), spinlock
     release fences 0.85%. Fix for imports: direct IAT calls (`RCALLIAT`, `fnv_iat[]` filled by the loader).
   - `scripts/device/devprof.sh <tag> [binary] [ENV=..]` now takes the bench lock too.
   - Memory on the build PC: run heavy jobs **one at a time** (the user's request after two OOM kills) and inside
     `systemd-run --user --scope -p MemoryMax=12G -p MemorySwapMax=0` (zsh: define a function, `$CAP` does not
     word-split). `FNV_JOBS=8` caps compile and ThinLTO jobs. Lifter + stack slot analysis peak: 0.8 GB.
   - **Stack slot promotion** (in progress; `recomp/tools/stack_slots.py`, `FNV_SSP=1` at lift time): 47% of guest
     memory accesses are [ebp - k] locals. Per function, track esp/ebp offsets (pushes, sub/add esp, frames of
     inlined leaves, calls with known `ret n`), find frame bytes nothing else can see, and turn their accesses into
     `FRn(off, addr)` on a local `uint8_t fr_[]` (SROA -> registers). Excluded: bytes above an escaped frame address
     (lea/mov of esp/ebp, `mov fs:[0], esp` SEH registration), argument windows of calls, pushes after the prologue,
     anything a guessed esp (unknown callee pop after an indirect call) could misplace; whole functions with frame
     helpers (EH/SEH prologs, alloca, setjmp). Unknown callee pops: guess "pops what was pushed since the last
     call", retry with "pops nothing" when paths disagree. Coverage: ~197k of 799k ebp-local accesses.
     Validation builds: `FNV_SSP_CHECK` (mirror to memory, compare on read, `[ssp]` lines with host pc) and
     `FNV_SSP_POISON` (promoted stores write 0xCD to memory: a missed outside reader breaks). Bugs found so far:
     `add esp, -4` lifted as +0xfffffffc (12 GB analysis blow-up), FPUSH/FPOP counted as stack pushes, an inlined
     frame placed by a guessed pop (first check run: 2 mismatches, crash at startup).

### Where the main thread's time goes (device, porch; `FNV_STACK_PROFILE` + `scripts/stack_profile.py`)

| Share | Phase (game functions) |
| --- | --- |
| ~31% (38% with water, image space, menus) | Render submission: `BSShaderAccumulator_FinishAccumulating*` → `RenderBatches` / `UpdateVisibility` → `DrawGeometryPass` (shader setup, D3D calls) |
| 13.2% | Culling: `BSShaderUtil_AccumulateScene` → `BSCullingProcess_Process` → `NiNode_OnVisible` |
| 6.5% | Actor animation scenegraph: `ProcessLists::ParallelUpdateAnimationScenegraph` |
| 6.5% | `IOManager::UpdateQueue` → model loader post-processing |
| 5.7% | Particles: `TESObjectCELL::RunQueuedParticleUpdates` |
| 5.6% | Player update → `NiNode::UpdateTransformAndBounds` |
| 3.1% | `PackedTaskQueueProcessor` |

Earlier "waiting/spinlock" readings were stale frames after indirect calls; the script now validates chains from
the outermost frame inward, following direct targets, tail jumps (direct and `jmp reg`), and address-taken
functions after indirect calls.

### Benchmark scenes (`FNV_START`)

`quick` (Doc's porch), `house` (inside Doc Mitchell's house), `strip` (Lucky 38 plaza), or
`at:<ref>[,x,y,z[,angle]]`: anywhere, no rebuild. The ref must be **persistent** (moveto cannot reach a ref whose cell
is not loaded); setpos/setangle run once the player is in the new cell. Never `coc` between frames (it crashed in
Havok on an AI thread). Find persistent refs with an ESM walk (WRLD group -> persistent cell, GRUP type 8).

`load:<name>` loads `docs/My Games/FalloutNV/Saves/<name>.fos` from the main menu and arrives once the player has been
in a cell for 3 s (no opening, no DLC message boxes). `FNV_SAVE=<name>[,s]` makes a scripted start `save <name>` once
it has been there `s` seconds (default 45) with no message box for 5 s. **Device graphics benchmark: `gfxrun.sh`
(scripts/device) loads `porch.fos` by default** (made with the DLC plugins.txt by
`END=130 gfxrun.sh mksave FNV_START=quick FNV_SAVE=porch,45`) and averages 10..40 s after arrival: 100 s a run, 21.47
fps (quick start, 30..60 s after the porch: 21.4-21.8). Scripted starts still auto-dismiss message boxes (a save
loaded with a different plugin list warns).

### Frame limiter

`BSTimer::Update` (0x00aa4ee0) sleeps the rest of 10 ms after any shorter frame (about 100 fps, millisecond
timer, so 100-112 measured) and counts a frame longer than 166 ms as 166 ms (slow motion below 6 fps). `fClamp`
(`iFPSClamp`) replaces it with a fixed step. No 60 fps cap; the physics problems above 60 fps are Havok's step size.
Irrelevant on the device (34-38 ms frames); the bench PC hits it at full clock, hence its 2.2 GHz cap.

### Hidden Xbox 360 threading settings (absent from the PC INIs; set with `FNV_INI`)

- `bTaskletActorSceneGraphUpdates`, `bTaskletActorAnimMovementUpdates`, `bTaskletActorHavokSync`,
  `bTaskletCellTransformsUpdate`, `bTaskletTempEffectsUpdate` (all `:General`): Xbox parallel paths still in the PC
  exe. All five on: device 19.24 → **19.94 fps**, bench PC 77.1 → 79.6, no faults. Keep four on; **`bTaskletTempEffectsUpdate` must
  stay 0**: its parallel path skips `BSTempEffect::Detach`, which caused the endless impact smoke (see below).
- `bMTRendering:Display` **revived** (recomp hook on `BSShaderAccumulator` ctor 0x00b660d0, `port/recomp/fnv_hooks.cpp`):
  runs, same draws/prims per frame as without, culling on main 13.2% → 7.0%, but stage waits (2.7%) and the second
  batch renderer per accumulator (+3.7% render-batch time) cancel it: device 19.97 → 19.67, bench PC 79.3 → 76.6.
  Opt-in only. To make it pay: overlap more (main does other work between `AddAccumTask` and its wait), or cheaper
  batch merging. Original notes follow.
- `bMTRendering:Display`: Bethesda's multithreaded renderer (render thread does culling/accumulation in "stages",
  `MTRenderingSystem_*`). **Dormant on PC**: crashes on the render thread in `ProcessCommands` (0x00b64020) because
  per-thread batch-renderer groups (`m_apGroups[6]`, indexed by `g_tlsData.m_uiThreadIndex`) are never created:
  every `BSShaderAccumulator` constructor call passes batch-renderer count 1 (0x00b660d0). Making it work is a
  reverse-engineering project; it targets the culling + submission blocks (the biggest).
- **`iNumHWThreads:General`** selects the engine's threading layout (checked in ~40 places). Compiled-in 1, but
  WinMain sets it to GetSystemInfo's processor count (PAL: 4), minimum 2, before the INIs are read; an INI value
  wins. So we always ran with 4 (>2: two AI linear threads). Device, porch, tasklets: hw2 25.90/25.72, hw3
  26.17/25.90, default(4) 25.77-26.02: no gain; hw2 only merges the two AI threads into one (thread sample: main
  99% either way). The community's "placebo" is right.
- **`BSParallelTaskManager`** (0x01202df4, created when iNumHWThreads > 1): the engine's parallel-for (RunTask: workers
  and the caller take items via InterlockedIncrement). Users: per-actor animation scene graph
  (ParallelUpdateAnimationScenegraph), Havok sync, deferred cell anim, temp effects, actor updates (the bTasklet
  paths). **PC build has 1 worker compiled in** (ctor/StartThreads/WaitForThreads/dtor loops `cmp i, 1`; Xbox had
  more). Now run-time: `FNV_PTM_WORKERS=n` (tools/recomp.py RUNTIME_IMM). The per-thread table 0x011af714[i] is
  only valid at i=0 but feeds only the thread name and the empty PC SetSchedulingPriority. Main-thread share on the
  bench PC profile: ~6.6% in RunTask with 1 worker.
- `bUseThreadedParticleSystem`, `bUseThreadedMorpher`, `bUseThreadedTempEffects`: **never read** (only their static
  ctor and a data table reference them): pure placebo. `bUseThreadedAI` is read only in `AITaskManager::UpdateTasks`,
  which runs in the iNumHWThreads == 1 layout; with 4 the AI runs on the two AI linear-task threads (each ~99% in
  `RunLinearTasks`, ~20% of main's time each): not on main either way.
- Main thread split (bench PC fp profile): 67% guest code, 33% host code: register sync at calls/returns ~15%
  (`FnvLocal`, `fnv_in_call_k`, `fnv_out_call`), dispatch ~7% (`fnv_dispatch` incl. COM/D3D calls 4%,
  `fnv_dispatch_fast` 2.9%, `fnv_iat_call` 2.6%). The D3D shim itself is small: render's 61% is the engine's own
  culling/batching/shader-setup code, not our layer, so moving the shim to the render thread would not pay.
- ModelLoader::ProcessQueuedTasks (0x00448cc0, IOManager::UpdateQueue on main): walks every bucket of the queued-task
  LockFreeMap (bucket count at map+8, lock at +0x20, per-bucket interface objects from an allocator) every frame,
  4.8% of main. Stats hook (`FNV_HOOK_STATS=1`) to size a fix; no item counter found in the map.
- Also present: `iHWThread1-6`, `iRenderingThread1/2HWThread`, `bDecalMultithreaded:Decals`,
  `bBackgroundPathing`, `iPostProcessMilliseconds:BackgroundLoad` (model-loader budget per frame), and the known
  `bUseThreaded*` ones (no gain, as the community found).

### Finding new work to parallelise (plan)

1. Inclusive per-function time on the main thread: frame-pointer build + `perf record -g` on the bench PC (every
   guest call is a host call, so host stacks are guest stacks), names from the decomp's `// pdb:` lines.
2. For the top subtrees, read the decomp for shared state (global caches, refcounts, scratch buffers) and decide:
   move into the engine's own task systems (tasklets, AITaskManager, AILinearTaskThreadManager,
   NiParallelUpdateTaskManager) first, host-side parallel loops through hooks second.
3. Each change: stress on the bench PC (SSP/x87 check builds), then device A/B.

## Related projects

- [pedroh77/MacBeth](https://github.com/pedroh77/MacBeth): x86 PC-exe recomp (Ghidra P-code → C) of FO3, FNV, Oblivion,
  Skyrim LE for macOS arm64, D3D9 → Metal via mtld3d. Has precomputed symbol maps (`symbols/fnv-steam/`), flag
  liveness between calls (`flaglive.py`), x87 as double. No threading/MT-render work, no perf numbers.

- [thetheoryofR/Fallout-NV-MacOS](https://github.com/thetheoryofR/Fallout-NV-MacOS): a separate static recomp to
  Apple Silicon (Ghidra P-code → C, Unicorn fallback, D3D9 → Metal with SM1-3 shaders translated to MSL at run time).
  Ideas worth borrowing:
  - Its 64-bit host model (a reserved 4 GB guest region, 32-bit offsets): the route to an aarch64 build here.
  - x87 TOP tracked statically per push/pop: the same idea as planned item 4.
  - `difftest.py`: run each function natively and under Unicorn from the same random state and compare. Useful to
    validate risky optimizations like the x87 and register changes.
  - Runtime shader translation, as an alternative to offline translation.
  Its README claims full play at 84 fps on Apple Silicon. Its own DESIGN.md does not mark the later milestones done.

## Planned (CPU, in rough order)

**Milestone (user, 2026-12-07):** keep optimizing the CPU side until the headless porch benchmark reaches **30 fps**
on the device, then bring up rendering on the device (GLES front end) and measure what graphics cost.

Benchmark scenes (user, 2026-12-07): `house` (best case), `quick` (porch, typical), `strip` (worst case in play):
all three exist now, plus `at:` for any spot (see "Benchmark scenes" above). MT renderer compared in the house: still
a loss.

**Where it stands (2026-12-08, device, headless, `qbest`: Thumb-2 + SSP + direct import calls + 3 parallel task
workers + queue-walk skip + tasklets in the device INI + profile-ordered link): porch 28.8-29.1 (six runs, median
~29.0), house 31.1-31.3 (past 30), Strip 36.4.** About 1 fps (3.4%) left to 30 on the porch.

- **The link order file matters more than expected**: `qthumb` was linked with `profiles/porch_armhf.order`
  (`lld --symbol-ordering-file`, hot functions first); rebuilding the same sources *without* it read 28.2-28.3, with
  it 28.6-28.8 — **+1.6%**. An earlier same-day A/B of a fresh order file read "no gain" only because the control
  already had ordering. `recomp_build_linux.py` now applies `profiles/porch_armhf.order` by default (`FNV_ORDER=0`
  off, `FNV_ORDER=<file>` another); regenerate it from a device profile with `scripts/make_order.py`. The file lists
  mangled names; stale entries are ignored by lld, so it degrades gracefully.
- Tasklets are now written into the device's `Fallout.ini` and `Fallout_default.ini` (`bTasklet*=1` in `[General]`,
  four keys; `bTaskletTempEffectsUpdate=0` since 2026-12-08), so they are the default without `FNV_INI` (verified: porch 28.80 from the file alone).
- **Particle queue is a dead end** (measured with temporary hooks, since removed): `RunQueuedParticleUpdates` drains
  **at most 1 item per frame** (avg 1.00, max 1; ~50% of drains non-empty), all `UpdateParticlesOnly` calls on the
  main thread. The stack profile's "5.4%" was partly misattributed; the real cost is ~2.2% (770 us/drain average) —
  one particle system's update, not a queue to parallelise. `UpdateParticlesOnly` also runs from `TaskUnpackFunc`
  (0x0087b990, the packed-task path).
- **Thread picture corrected** (perf per-TID, porch): main ~99% busy (critical path), two AI/physics threads ~20-30%
  each (Havok: `hkSolveConstraints`, `hkAgent1nMachine_Process`, collision), three PTM workers ~4.5% each (actor
  scenegraph). ~1.6 of 4 cores busy. The earlier "99.6% Main" reading was `perf` grouping same-named threads
  (the engine names several threads "Main"). No safe big block to move: render submission is a serial D3D command
  stream, culling shares accumulator state (bMTRendering, re-tested on the current build: still a loss, 28.45).
- `UpdateLowList` (`UpdateLowProcesses`, 0x0096b050): per-actor AI package updates mutating shared quest/global
  state, with a time budget and a rebuild list — **not parallelised** (corruption risk, the engine keeps AI serial).
- `TESWaterSystem::UpdatePlaceableWater`: serial pass setup for visible water (real work where water is in view),
  not a lever. `fnv_dispatch` already checks the host-import range before the hash probe (old plan item 2: done).
- Measured and rejected on the current build (porch, A/B vs control): ThinLTO 28.61/28.58 (no gain);
  `INLINE_MAX=48` 28.43/28.35 (text +2.7%, icache — keep 24, now `FNV_INLINE_MAX`); THP on the guest mappings
  28.25/28.22 + RSS +30 MB (`FNV_THP=1`, off by default); INI toggles all flat (shadows off 28.63, uGrids 3 28.63,
  grass off 28.60, far 500 28.73, imagespace off 28.91, refraction off 28.62) — and `bDoSpecularPass=0;
  bDoAmbientPass=0` *regresses* to 21.8 (the engine's fallback path is slower; reproducible).
- **PGO**: clang ships `libclang_rt.profile` only for x86_64/i386 and will *not* fall back to GCC's libgcov (verified:
  `-fprofile-generate` and `--coverage` both demand their own runtime even with `-rtlib=libgcc`). The **aarch64**
  runtime is now available: extracted `libclang_rt.profile.a` (aarch64) from the official LLVM 23.1.5 Linux ARM64
  release (version-matched to clang; `dl/LLVM-23.1.5-Linux-ARM64.tar.zst`, a 1 GiB-window zstd → list/extract with
  `zstd --long=30`) into the resource-dir overlay `toolchains/aarch64-clang-rt` (builtin headers symlinked to the
  system's). `recomp_build_linux.py` takes `FNV_PGO=generate` / `FNV_PGO=use[=/path/merged.profdata]` (aarch64/armhf;
  adds `-resource-dir` + the profile flag). Instrument+link verified (valid instrumented aarch64 binary). Full flow
  once the port runs: instrumented build → run on the device with `LLVM_PROFILE_FILE` → `llvm-profdata merge -sparse`
  → rebuild with `use`. **armhf PGO is now available too**: LLVM 23 publishes no ARM 32-bit release (armv7 binaries
  were dropped), so the armhf runtime was *built from source* — compiler-rt's `profile` + `builtins` for
  `arm-none-linux-gnueabihf` via the runtimes cmake cross-build (host clang + Arm sysroot + `--gcc-toolchain`,
  `-fuse-ld=lld`, and critically `COMPILER_RT_DEFAULT_TARGET_ONLY=ON -DCOMPILER_RT_DEFAULT_TARGET_ARCH=armhf` or the
  builtins arch probe comes up empty). Source `dl/llvm-project-23.1.5.src.tar.xz`, extracted/built under
  `<a scratch folder>/`; installed into `toolchains/armhf-clang-rt` (same overlay layout). Gotcha:
  cmake baked a bogus relative `llvm-ar` path into the archive rules, so the two `.a`s were archived by hand with
  `/usr/bin/llvm-ar qc` + `llvm-ranlib` from the compiled objects. The profile runtime has no external atomic libcalls
  (builtins included anyway). Instrument+link verified (valid armhf ELF), **but the instrumented armhf game then crashes
  at boot on the device** (SIGILL — a corrupted jump during a `std::string` copy; the `.a`s link fine, so the self-built
  runtime misbehaves at run time in a way the aarch64 official-release runtime does not). **armhf PGO is blocked until
  that runtime is fixed/rebuilt.** No qemu on the build PC, so the instrumented binary must run on the device to profile.
- The porch profile is flat and cache-bound (top symbol 2%, IPC 0.42, 18 L1i misses/1k instr): no single hotspot
  left; the remaining levers were the register-sync lifter project and aarch64 (since done: aarch64 + PGO, 29.4).

**Independent review of the above (2026-12-08, second agent):**
- Confirmed from the decomp: `UpdateLowList` (0x0096b050) runs `MobileObject::Update` + the object's script per low
  actor and removes disabled/deleted ones afterwards, so it is not parallel-safe. Missed above: it is **time-sliced**
  (stops after `iLowProcessingMilliseconds`, a GMST not in the ESM, so the exe default of **2 ms** applies, and resumes
  from a cursor next frame). Measured on the porch (aarch64 `a64mfs`, `FNV_CONSOLE=setgs ...`): 0 ms 29.47, default
  29.56-29.66, 10 ms 29.53, so it is **not a lever** either way. The particle queue's only producer is
  `TESObjectCELL::UpdateManagedNodes`; the code fits the "1 item per frame" finding (count not re-measured).
  `fnv_dispatch` checking the import range first, and the tasklet keys in `[General]` of both device INIs, are confirmed.
- **The aarch64+PGO builds were linked with the armhf order file** (the build applied `porch_armhf.order` by default
  to every target). An explicit `--symbol-ordering-file` makes lld turn off its call-graph-profile sort, which uses
  the `.llvm.call-graph-profile` sections PGO emits. Relinking the same `a64pgo` objects without the file: **29.65 /
  29.68 vs 29.44 / 29.48 (+0.7%)**. `recomp_build_linux.py` now skips the default order file for aarch64 and PGO
  builds. `-fsplit-machine-functions` (works on aarch64 with PGO; `-Wl,-z,keep-text-section-prefix` gives 2.3 MB
  `.text.hot`, 14 MB split or unlikely) measured 29.66 / 29.56: no gain beyond the call-graph sort, not kept.
- aarch64 Strip (a64pgo): **36.98** (armhf 36.4). Arena flat at 470 MB from the porch through the cell change; brk
  660-678 MB of the 1024 MB available below the arena.
- aarch64 memory-layout fixes: `map_aligned` now reuses blocks freed by `VirtualFree` (first-fit, coalesced;
  previously a bump allocator that never reused). (A 4 GB guard in `heap_alloc` was added
  here and later replaced by the low heap below.) `FNV_CONSOLE="a;b"` runs console
  lines on arrival, so GMST and INI experiments need no rebuild.
- **Fixed (2026-12-08): low heap for guest-visible host memory.** `pal.h` `low_alloc`/`low_calloc`/`low_free` (plain
  malloc on 32-bit hosts; on aarch64 size classes over 1 MB arena chunks, big blocks mapped whole, `pal_kernel.cpp`).
  Everything the guest can address goes through it: HeapAlloc/LocalAlloc/GlobalAlloc, COM objects and vtables, D3D
  buffer/lock/declaration/shader/ring memory, DirectSound buffers, CRITICAL_SECTION mutexes, mmio, CoTaskMemAlloc,
  console script objects. COM objects keep their host pointer split across slots +4/+12, so host C++ objects may live
  anywhere. `M_MMAP_MAX=0` is gone: glibc and the GL driver allocate normally (brk 568 MB, host-only, at the porch).
  Porch 29.38/29.43 (vs 29.68 control): the allocator itself does not show in a profile (<0.01%); likely stale PGO
  data for the edited PAL files: re-collect the profile.

Next candidates, by expected gain per effort:
- Register sync at calls/returns (~11-15% of main): the big single-thread lever, but a lifter project. Scoped
  2026-12-08: the caller side is already minimal (keep calls skip storing/reloading ebx/esi/edi/ebp; flags off at
  calls; x87 static). The remaining reducible part is the *callee's* `in()`/`out()` of the callee-saved registers:
  for a callee whose every call site is RCALLK, that is never address-taken, and that provably preserves
  ebx/esi/edi/ebp (value at each `ret` == value loaded at entry), the `out()` stores are no-ops (they write back
  the loaded stale value) and could be skipped — worth ~1%, needs a per-function preservation dataflow proof and
  the poison/check validation. The `in()` loads cannot be skipped (the prologue `push` reads them; SEH unwind uses
  the guest stack). Not attempted: ~1% at high correctness risk does not close the 3.4% gap alone.
- PGO: **aarch64** and **armhf** profiling runtimes are both now available (above). armhf PGO can be A/B'd on the
  current build right now (instrument → run on the device with `LLVM_PROFILE_FILE` → `llvm-profdata merge` → rebuild
  with `FNV_PGO=use`). *Outcome:* aarch64 PGO is done and shipping (27.2 -> 29.4 headless); armhf PGO is blocked by
  the self-built runtime crashing at boot. AutoFDO from device perf remains a fallback that needs no runtime.
- Re-check the order file after any hot-code change (`scripts/make_order.py` + a `devprof.sh` run); the hot set is
  converged (a qbest-profile regeneration is near-identical to the committed one).
- The porch gap to 30 is not closable with the remaining safe single-thread levers (they sum to ~1-1.5%); it needs
  the aarch64 build (*since done*: 29.4 with PGO) or a render-submission/culling parallelisation that bMTRendering
  has not found.

1. Done (2026-12-08): baseline re-measured; tasklets + 3 workers are the device defaults (INI file); house 31.1-31.3.
2. Done: `fnv_dispatch` checks the host-import range before the hash probe.
3. After direct calls and indirect calls, don't reload callee-saved ebx/esi/edi/ebp. Exception: the CRT helpers that
   change them on purpose (`__SEH_prolog4`/`__SEH_epilog4`, `_EH_prolog*`/`_EH_epilog*`, setjmp/longjmp). Needs a
   lifter change in `recomp.py` and a list of helper addresses.
4. Done: x87 locals, then static depth (above). Left: redundant `s.c.depth` stores before calls (track the stored
   depth), the 50 game bodies that merge at different depths.
5. Done (2026-12-08): `-O3`/fast-math (older), ThinLTO (no gain on Thumb), `-mthumb` (kept), `INLINE_MAX` (24 best).
   PGO/AutoFDO: armhf + aarch64 profiling runtimes now available (built/extracted, see above); AutoFDO needs no runtime.
6. Done (2026-12-08): INI tuning measured — all flat or worse (see above); the default INI stays.
7. **Done (2026-12-08): aarch64 build, now the shipping build.** The 64-bit port works:
    `host_linux.cpp` keeps every guest-accessed block below 4 GB (the guest holds host pointers in u32s): exe at
    0x400000, binary linked low at 0x20000000, the fixed-address area mapped explicitly at 0xa7000000 (the game's
    baked-in probes), and `map_aligned` bump-allocates stacks/TEBs/VirtualAlloc from a low guest arena
    [0x40000000, 0xa7000000) (~1.6 GB; ~478 MB used at the porch). `mallopt(M_MMAP_MAX=0)` keeps host mallocs
    (COM vtables, heap_alloc) in the low brk. **brk ASLR was the blocker**: `randomize_va_space=2` floats the heap
    to ~1.1-1.5 GB (colliding with the arena), so the binary re-execs itself once with `personality(ADDR_NO_RANDOMIZE)`
    to pin brk right after bss (no setarch on the device; busybox `arch` ignores -R). First porch bench: **27.2 fps**
    (armhf qbest 28.8-29.1) — *slower*, because `.text` is 45 MB vs Thumb-2's 33 MB (+42%) and the porch is icache-bound
    (L1i 23.7/1k vs armhf's 18/1k; IPC 0.43 ≈ armhf's 0.42). **PGO flipped it: aarch64+PGO = 29.4 fps** (two runs
    29.43/29.45), now *above* armhf qbest — profile-guided inlining + block layout beat the code-size penalty (.text
    barely moved, 45.2→44.9 MB; the win is locality, not size). PGO flow (using the aarch64 runtime above):
    `FNV_PGO=generate` build → run on the device with `LLVM_PROFILE_FILE` + `FNV_BENCH=90` (porch-biased profile:
    33801 functions, 6.05B counts) → `llvm-profdata merge -sparse` → rebuild with `FNV_PGO=use=<merged>`. Boot is
    faster on aarch64 (porch arrival ~40 s vs ~55 s). Tried armhf+PGO next, but the self-built armhf runtime crashes the
    instrumented game at boot (above) — armhf PGO is blocked, so aarch64+PGO (29.4) is the best build now. A porch-pure
    PGO profile (reset counters at porch arrival: 7224 functions vs 33801 for boot+porch) gave 29.35 — no gain, so
    aarch64+PGO plateaus ~29.4. Gap to 30 is ~2%; remaining aarch64 levers are thin (order file: see the review above, call-graph sort +0.7% → 29.67), and
    the reliable 30+ path would be fixing the armhf runtime (armhf 29 + PGO ~8% → ~31), blocked on that compiler-rt bug.

## Graphics bring-up (2026-12-08, aarch64, device)

**The game draws on the device**: `FNV_GFX=1 FNV_TARGET=aarch64` builds a native front end, and the porch shows up
on screen (Goodsprings, the HUD), untextured: 11.2 fps at the porch, ~900 draws/frame, headless was 29.4.
- `host_linux_gfx.cpp`: SDL2 window (Wayland under Sway; EmulationStation stopped, Sway keeps running), GLES 3 context,
  renderer thread consuming the D3D9 ring (as `renderer.js` does). `FNV_HEADLESS=1` turns it off, `FNV_VSYNC`.
- `gfx_gles.cpp`: the GLES backend: textures (format mapping, BGRA swap, CPU DXT decode, `FNV_TEX_SKIP` top-mip drop),
  buffers, declarations/FVF, programs per VS/PS pair, render states, render-target FBOs, StretchRect/ColorFill blits,
  Present letterboxes the back buffer onto the window. Y is flipped in the vertex shader so images stay top-row-first;
  **D3D's front face is `GL_CCW` after the flip** (`GL_CW` culled every draw: the first black screens).
- `gfx_d3dbc.cpp`: run-time D3D9 bytecode → GLSL ES 3.00 (vs_1_1–3_0, ps_2_x–3_0: arithmetic, matrix ops, texld
  variants, flow control, subroutines, relative addressing). All 1003 shaders in `shaderpackage013.sdp` translate and
  pass `glslangValidator` (host harness: build `gfx_d3dbc.cpp` with a small main over the unpacked package). Stage-
  prefixed constants (`vc`/`pc`, `vci`/`pci`, `vcb`/`pcb`): same-named uniforms in two stages must match in GLSL.
  The offline vkd3d/SPIRV-Cross plan is not needed.
- New ring packets: `OP_SHADER_CONST_I`/`_B` (33/34); `renderer.js` ignores them.
- Device GL: the Mali blob (`libGLESv2` → `libmali-hook` → `libmali`, GLES 3.2), not Mesa. The build links `-lmali`
  (`sysroot-aarch64/`: the device's SDL2/EGL/GLESv2/mali libraries + host headers; git-ignored).
- *(Superseded: textures now come from the ETC2 pack, see "Textured" below.)* Textures were off at first
  (`FNV_GFX_NOTEX=1`, samples white): with RGBA8-decoded DXT the device swapped
  420 MB and ran 0.4-9 fps. Untextured: swap ~170 MB, RSS ~540 MB. Next: 16-bit decode (RGB5_A1/RGBA4), drop more
  mips, or transcode to ETC2 (the blob has ETC2/ASTC); and free the PAL's CPU copies of uploaded managed textures.
- Debugging: `FNV_GFX_SNAP=N` writes the back buffer to `/tmp/fnv_bb_<frame>.ppm` every N frames; `FNV_GFX_DEBUG`
  bits: 1 magenta pixels + no depth test (+ per-packet `glGetError`, a draw/target summary of frame 1000), 2 no
  culling, 4 no scissor, 8 full-screen triangle positions. `scripts/device/devgfx.sh <tag> <binary> "<secs>"` runs
  with a window and takes `grim` screenshots.
- **Frame rate with graphics (2026-12-08, porch, untextured): 11.3 → 21.5 fps by default.** The renderer thread is the
  bottleneck and it waits on the GPU (Mali-G31 pinned at 648 MHz); the game itself would do ~31 with the low preset.
  Measured with the renderer's own split (`[gfx] renderer:` every 300 frames: idle / present+swap / packets) and
  `FNV_GFX_DEBUG` bits 32 (rasterizer discard), 64 (no draw calls), 128 (trivial pixel shader), 256 (1-pixel scissor):
  vertex work and the CPU side are cheap (no draws: 8 ms/frame; rasterizer discard: 11 ms); pixel shading is the cost.
  | Change | Porch fps |
  |---|---|
  | Bring-up | 11.3 |
  | No alpha-test `discard` unless the game enables alpha testing (a separate program variant; a `discard` in every shader turned off Mali's early-Z / forward pixel kill) | 12.8 |
  | + `mediump` pixel shaders (default; `FNV_GFX_MEDIUMP=0` off) | 14.8 |
  | + image-space effects/HDR, refraction, blur off | 16.1 |
  | + lower geometry (3x3 cells, no water reflections, no actor/canopy shadows, sparse grass, shorter LOD fades) and 480x360 | **21.5** |
  The last two rows are the graphics front end's default preset (`kLowPreset` in `host_linux_gfx.cpp`, set as `FNV_INI`
  when that is unset; `FNV_GFX_PRESET=none` off; headless runs are unaffected). 400x300 gives 23.3. Rejected: RGBA8
  instead of RGBA16F for the HDR target (`FNV_GFX_HDR8`, +4%, noise), 320x240 alone (+43% but ugly), shader temps as
  locals instead of globals (no change; kept). Ceiling with this preset: trivial pixel shaders 26.4, no draws 30.9
  (then the game's CPU and core contention with the renderer and Mali driver threads limit).
- **Strip with graphics (default preset): 28.9 fps**, cheaper for the GPU than the porch (the renderer waits for the
  game ~10 ms/frame there). One Strip run (with PFTP) crashed 9 s after `player.moveto` (SIGSEGV, null, worker thread,
  guest stack 00cb55fa/00cf8e85/0057239c); the rerun with the same setup did not: an intermittent Strip-start crash.
- **Mods (user-supplied, 2026-12-08, `~/Downloads/fo3mods/`; never commit them):** plugins load from
  `docs/FalloutNV/plugins.txt` (SHGetFolderPath answers the docs folder; verified with `FNV_FS_TRACE`). At first the
  device had no DLC, so Performance of the Titans/Gods and the Interior Optimization Project (DLC masters) cannot load until the
  user's DLC files are copied over. **PFTP (occlusion planes, `PFTP - Merged.esm`, FalloutNV.esm only): no gain**
  (porch 21.4 vs 21.5, Strip 28.6 vs 28.9; the GPU cost is pixel shading, and the planes cull little from these views).
  Left installed in `Data/` but disabled (`plugins.txt.pftp`).
  **With the user's DLC copied over (all five, `plugins.txt` now lists them), porch, default preset** (`mods.sh`):
  DLC baseline 21.43, Performance of the Titans 21.50, Performance of the Gods 21.97 (+2.5%, the only possible gain,
  within ~2x noise), FNV Optimization 21.27, NVMIM (meshes + its loose files, `bInvalidateOlderFiles`) 20.78 (more
  triangles: 1.03M vs 0.94M), all together incl. PFTP 21.29. **None is worth keeping for frame rate**; the frame is
  pixel shading. Mods left in `Data/` but disabled; NVMIM's loose folders are renamed `*.nvmim` when unused.
- **xNVSE**: its engine hooks are correctness fixes (script expression-parser overflow, locale, automatic-weapon
  ForceFireWeapon); no performance or occlusion fixes (occlusion appears only as type declarations). Performance
  fixes live in separate plugins (NVTF, JIP LN, lStewieAl's Tweaks); any of them would have to be ported as recomp
  hooks (`fnv_hooks.txt`), fix by fix.
- **Vulkan backend: not worth it now.** Measured: the renderer's CPU side is ~6.5 ms/frame without draw calls; the
  frame is GPU pixel shading (trivial shaders: 21.5 -> 26.4). Vulkan runs the same shaders on the same GPU; it would
  only cut driver CPU (core contention: ceiling 26.4 -> at most ~30.9) and bandwidth via explicit load/store ops
  (also reachable in GL with glInvalidateFramebuffer). Estimated 0-10% for a new backend on the Mali blob's Vulkan.
- **Textured (2026-12-08): 19.3 fps at the porch** (untextured 21.5) with the full pack (`work/texpack/textures.etc2pack`,
  1.77 GB: base + Update + all DLC + Titans + NVMIM textures, top mip dropped >=512; copied to the device next to the
  binary): every level from the pack, nothing encoded at run time; 731 textures at the porch; rss 517 MB + swap 212 MB.
  Looks right (screenshot check). D3DX-loaded textures now upload straight from the file without keeping a CPU copy
  for the texture's life (`pal_d3d_fill_level`; `FNV_TEX_SHADOW=1` keeps it). Planned: mip streaming from the pack
  with a fixed budget (small mips resident, top mips on demand, LRU), see the conversation notes of 2026-12-08.
- **Controller**: the Linux front end opens the first SDL game controller (mappings from
  `/usr/config/SDL-GameControllerDB/gamecontrollerdb.txt`, built-in H700 fallback) and feeds XInput pad 0
  (`fnv_gamepad`, same path as the browser build); the preset sets `bUse Joystick:Controls=1`, so the game's own pad
  support (prompts, analog movement, rumble via XInputSetState -> SDL rumble) works. **Face buttons follow the device's
  labels** (user report: positional mapping had A/B swapped; A right, B bottom, X top, Y left);
  `FNV_PAD_LAYOUT=position` for SDL's positional layout. Guide (Menu) held 2 s quits.
- **Playing on the device**: `Fallout New Vegas.sh` in the ports menu (`scripts/device/`, copied to
  `/storage/roms/ports/`) starts `play.sh` as the systemd unit `fnv-play` (it stops EmulationStation, 183 MB, which
  would otherwise kill the launcher), runs from the main menu, then restarts EmulationStation. Log `fnv/play.log`.
- **Menus, stalls and shaders (2026-12-08)**: menus did open (`FNV_MENU_LOG=1` logs menu ids shown/hidden and the
  player's disabled-controls flags) but froze the game for seconds: the Pip-Boy 17 s. Causes, measured with
  `FNV_GFX_SLOW` (slow frames split into uploads/pack reads/draws/other) and slow-draw logs: the Mali compiler (~0.2 s
  a program, 65 new programs for the Pip-Boy) and the driver's one-time work on a program's first draws, on the
  renderer thread. Fixes: **program binary cache** (`shadercache/`, `glGetProgramBinary`, keyed by both sources and
  the driver version; `FNV_SHADER_CACHE=none` off) and **async programs** (shared EGL context on a `gfx-shaders`
  thread; draws whose program is pending are skipped; `FNV_SHADER_ASYNC=0` off): Pip-Boy open with a cold cache 41
  fps over the next 5 s (was 1.6). Also the traversal stutter source: programs grew to 132 in a 6-minute session.
  **With a controller connected the game ignores the keyboard in gameplay** (Tab/Esc tests did nothing; use
  `FNV_INPUT_SCRIPT` pad steps, e.g. `70000:p2000` = B (Pip-Boy), `p0010` = Start, or `FNV_PAD=0`).
  Bugs then: the Pip-Boy screen blank, the pause/menu backdrop washed out. **Fixed** (recomp `14bf9e7`): the game
  draws them only in its image-space pass, which the preset had turned off; image space now runs in menus
  (`FNV_IMAGESPACE`, Settings > Display > Image Space), render targets are cleared on creation.
- **FPS overlay** (top centre; Settings > Display > FPS Counter or `FNV_FPS=0` off): FPS and "CPU", the game thread's own rate (frame time minus waits on
  the renderer). Porch: 20.8 FPS, CPU 22.4: with graphics the game thread itself is ~44 ms/frame (headless ~34):
  suspected shared memory bandwidth (the device is the **DDR3 variant**), clock drop, or the D3D9 emulation cost.
- Memory at the porch (smaps): anonymous (guest arena, game heap) 287 MB + 98 MB swap, libc heap 37 MB, the binary's
  resident code 13.7 MB, libmali 4 MB (another ~250 MB of RSS not attributed yet). A 32-bit build would save ~10-20 MB.
  Swap is zram.
- **Mesa Panfrost vs the Mali blob (2026-12-08)**: ROCKNIX switches with `gpudriver panfrost|libmali` + reboot
  (`gpu.driver` in `/storage/.config/system/configs/system.cfg`). Build `FNV_VARIANT=a64pan` against
  `sysroot-aarch64-panfrost/` (Mesa/glvnd libEGL/libGLESv2/libGLdispatch copied from the device, gitignored).
  Mesa 26.2.4, GLES 3.1, program compiles ~65 ms (blob ~210). Porch (image space on): first 2.8 fps, 81% of the
  renderer in Mesa's CPU index min/max scan (`u_vbuf_get_minmax_index`) -> draws now use `glDrawRangeElements` with
  D3D's MinIndex/NumVertices (base vertex is already in the attribute offsets; `FNV_GFX_RANGE=0` off; harmless on
  the blob): **11.4 fps** (blob ~19.7). `PAN_MESA_DEBUG=perf` shows RGBA16F targets blend through blend shaders
  (gone with `FNV_GFX_HDR8=1`, 11.7) and ~4 "flush everything due to Blit" per frame; overlay off: no change. GPU at
  its top clock (648 MHz); the renderer thread is CPU-bound, ~78 us/draw, over half of it in the kernel (submit:
  BO lookups, fences, plus zram reclaim; Panfrost swaps ~260 MB). Not worth more work now: **the blob stays**.
  **Re-measured 2026-12-09 with the current code** (fresh `fnv_a64pan` vs `fnv_a64gfx`, same day, each scene run twice
  and the second kept, `drv3.sh`-style: gfxrun from saves, god mode): wall (firetest) **11.8 vs 21.6**, Saloon **9.3 vs
  24.4**, user's Mojave save **16.6 vs 26.3**. Panfrost's renderer thread is 100% busy in every scene (0 ms idle;
  wall 82 ms of packets/frame vs the blob's 25); fewer draws helped both drivers equally. The blob stays.
  Pitfall: `perf record -t ''` fails silently and `perf report` then rereads the previous perf.data.
- **Firing a gun froze or crashed the game (fixed 2026-12-08)**: crash = `dispatch to an address with no function at
  00000000` from 0x00c44de2 (RunWorkItems calling the task record's function on a worker); freeze = every thread in
  futex_wait. Cause: `BSParallelTaskManager::RunTask` (0x00c44c40, the one global manager at *0x01202df4) is called
  from three threads: main (ParallelUpdateAnimationScenegraph, UpdateTempEffectsParallel), the AI linear-task threads
  (ParallelActorAnimationMovementUpdates) and the task-queue thread (TaskUnpackFunc, after a shot's models load).
  Overlapping calls overwrite the manager's argument and steal each other's completion semaphores: one caller
  returns early (worker reads its dead stack record -> null call) or waits forever. Hook (fnv_hooks.cpp): try_lock;
  a caller finding it busy runs all its items inline (items come from the record's counter, nothing waits, no
  deadlock). Firing test: `FNV_START=load:firetest` (copy of the user's save with a gun drawn) and
  `FNV_INPUT_SCRIPT=70000:pff000000,1500:pff000000,...` (pad steps: the word is wButtons | LT << 16 | RT << 24);
  `FNV_HOOK_LOG=1` logs the inline runs (22 in 50 s of firing, none before). devgfx.sh now SIGKILLs a game that
  ignores SIGTERM (a deadlocked one held the bench lock).
- **Memory / zram (2026-12-08, user's Goodsprings save `firetest`, image space in menus only)**. Device 975 MB.
  Game swap at ~100 s: 163 MB -> **22 MB**, same fps:
  - **Write-only buffers keep no CPU copy** (pal_d3d9.cpp `buf_drops`: D3DUSAGE_WRITEONLY and not DYNAMIC: freed after
    the upload, a later Lock gets a fresh zeroed copy; `FNV_BUF_SHADOW=1` old behaviour): PAL buffers 77 -> 5 MB,
    swap 163 -> 60. No read-only lock of such a buffer was seen (it would be logged).
  - **Mali blob page pools** capped to 1024 pages (4 MB) each in play.sh/devgfx.sh
    (`/sys/class/misc/mali0/device/mempool/max_size`, `ctx_default_max_size`; driver default 16384 = 64 MB each, the
    device pool stayed full after the game exited; `MALI_POOL=` overrides): swap 60 -> 22.
  - Logs: `[mem]` every 5 s (PAL pools: heap, CPU texture copies, buffers, vorbis, sound) and `[gfx] memory` every 300
    frames (GL textures/render targets/buffers estimate and counts). Driver total: `/sys/kernel/debug/mali0/gpu_memory`
    (pages), per context `ctx/<pid>_<n>/mem_allocs`, `mem_pool_size`.
  - Mali total ~250 MB vs ~120 MB of GL objects (textures 32 MB, 25 of it ETC2; render targets 10; buffers 77 in 2404).
    With draws skipped (`FNV_GFX_DEBUG=64`) or the rasterizer discarded (32): ~152 MB. So ~100 MB is the driver's
    per-frame geometry memory (varyings / polygon lists for ~1.4 M primitives, ~1050 draws a frame) and scales with
    what is drawn. Whole-buffer uploads as glBufferData (orphan) instead of SubData: no change (reverted).
    Terrain LOD distances (fSplitDistanceMult, fBlockLevel*Distance): no change in primitives.
  - **Culling** (user question: the save mostly faces a wall yet draws 1.4 M primitives): the frame (FNV_GFX_DEBUG=512)
    is 1012 draws into the 480x360 view + 37 and 6 into two 512x512 targets. The game creates only 2 occlusion queries
    (type 9, from 0x00c4ed34, ~2 GetData a frame: a sun/glare test; `FNV_QUERY_LOG=1` counts them). Geometry occlusion
    queries (console `ToggleOcclusion`, flag byte 0x011f9181) are dead on PC: the flag is only written (cleared at
    renderer init and when AtiQueryMgpuCount > 1), never read. Culling is the vanilla CPU path (frustum, fade
    distances, occlusion planes); nothing in the port disables it. Hidden geometry behind walls is drawn on PC too.
- **Occlusion culling (ours, 2026-12-08; default on in the Linux graphics build, `FNV_OCCLUSION=0` off)**, design in
  `port/recomp/pal_occlusion.h`. Measured first with `FNV_GFX_DEBUG=2048` (each draw of FNV_GFX_DEBUG_FRAME in a GPU
  occlusion query): at the user's Goodsprings wall 671 of 1012 main-view draws (57% of indices) produced no visible
  sample. Renderer: at the main view's depth-only clear (before the first-person pass) or Present, a shader reduces the
  depth texture to the farthest D3D depth per 4x4 block (120x90, 24 bits in RGB8), glReadPixels into a PBO ring,
  collected when its fence has signalled (no waits), published with its frame number (`g_pal_hiz`, seqlock). Game:
  hooks on NiCullingProcess::Process(camera, scene, set) (0x00c4f070: the first pass of the frame with the main camera
  `*(*0x011deb7c + 0xac)`, the "WorldRoot Node" pass; records the camera's m_aafWorldToCam +0x9c and near/far
  +0xdc+16/+20 per frame) and BSCullingProcess::Process(NiAVObject*) (0x00c4ee90: tests the world bound at +0x20 with
  the camera of the map's frame against a max pyramid; skips the object and subtree). Never culled: the pass root,
  ShadowSceneNode (vtable 0x010adcf8) and any bound at the origin or r <= 1.5 (unmaintained: culling ShadowSceneNode
  blanked whole frames at the porch = the flicker the user saw), anything near the camera, (partly) off-screen in the
  map's frame, or touching sky; map older than 8 frames: no culling. The camera's z row is D3D [0,1] with near 5, far
  353840 (|w row| = 1: w is view depth). Pitfall: a depth texture sampled without comparison needs NEAREST filters
  (own sampler) or it is incomplete and reads 0. Results: wall 17.4 -> 22.5 fps (1050 -> 460 draws, 1.37 -> 0.90 M
  prims); porch (open view) 20.7, unchanged (157 of 3616 tested objects culled). Cost: objects revealed from behind
  an occluder can appear a few frames late (map lag 3-7 frames). `FNV_OCC_LOG=1`: passes, culled objects (name, bound,
  depths), stats every 150 frames; `FNV_OCC_DUMP=<frame>`: the map as /tmp/occ_<frame>.pgm.
- **Flat faces (fixed 2026-12-08)**: caused by dropping write-only buffer copies, not culling. FaceGen relocks a
  head's write-only vertex buffer without DISCARD and rewrites positions in place; the dropped copy came back zeroed,
  so texture coordinates were 0 (one texel over the face). Now such a lock reads the buffer back from the renderer
  (`OP_READ_BUFFER`, renderer maps the GL buffer; only when the renderer sets `g_pal_buf_readback`) and the buffer
  keeps its copy. Test save: `Saves/facetest.fos` (Sunny Smiles, Goodsprings).
- **Endless impact smoke (root cause found 2026-12-08)**: caused by our own INI change, `bTaskletTempEffectsUpdate=1`
  (hidden Xbox setting, see "Hidden Xbox 360 threading settings"). With it, `ProcessLists::UpdateTempEffectsParallel`
  (0x009746c0) hands finished temp effects to the garbage collector **without** calling `BSTempEffect::Detach` (vtable
  +0x90; `BSTempEffectParticle::Detach` 0x006896c0 calls `TESObjectREFR_RemoveMasterParticleAddonNodes` 0x00578170).
  The serial path (0x00974420, PC default) calls Detach. Impact effects attach a model from TES's temporary particle
  cache (filled once by 0x0045a750 from the 8 `s*Particle*Default` INI models; same object in the stock game), whose
  AddOnNode emitters `AttachModel` registers with the shared BSMasterParticleSystems (0x00578060); without Detach they
  stay registered (refcount 2: parent + master) and `ClearUnreferencedEmitters` never drops them, so smoke loops at
  the first hit forever. Fix: `bTaskletTempEffectsUpdate=0` in the device's `Fallout_default.ini` and `Fallout.ini`
  (the earlier symptom hook on 0x00c5e080 was removed). Device check (firetest, 5 shots, `FNV_OBJ_DUMP=1700`): stuck
  emitters 2-4 -> 0, Detach 0 -> 5 calls. Compared against the stock exe under Wine with `tools/winprobe` (see
  below). Diagnostics still in: `FNV_OBJ_DUMP=<frame>,...` (objects of the main culling pass, master systems with
  emitter lists), `FNV_TEMPFX_LOG`, `FNV_TEX_LOG`. The grey haze on the firetest wall is in the stock game too.
- **Stock game under Wine (`tools/winprobe`)**: `steam_api.dll` stub (all calls return 0, like the port) plus probes
  patched into the stock exe at load (AttachModel cache/master branch, cache adds, ClearUnreferencedEmitters emitter
  lists, hit counters every 2 s) logging to `probe.log` in the run folder. Run folder `game/wine/` (Steamless exe,
  INIs, symlinks to the Steam install's Data/binkw32/libvorbis*; not tracked), prefix `wineprefix/` (Fallout.ini from
  Fallout_default.ini with intros off, FalloutPrefs.ini 1280x720 windowed with `sD3DDevice="ATI Radeon HD 5600
  Series"` = Wine's adapter name, else the exe tries to start the launcher; `plugins.txt` = FalloutNV.esm only).
  `WINEDLLOVERRIDES=steam_api=n wine FalloutNV.exe`. Build: `i686-w64-mingw32-gcc -O1 -shared -o steam_api.dll probe.c
  steam_api.def -static-libgcc`. xdotool clicks do not reach the game on the Wayland desktop: the user clicks.
  The game's process shows as `Main` (not `FalloutNV.exe`): kill by pid, or the next start hits "already running".
- **Settings > Display > "Image Space" (2026-12-08, user request)**: hook on `StartMenu::CreateMenuElements`
  (0x007cc6e0) appends an Off/On entry to the game's Display page (option object 0x30 bytes, variadic ctor 0x007d6350,
  list 0x011dab50; callback registered with `fnv_host_register`, applies when StartMenu flag 0x20 is set, else loads
  the value into option +0x14). On = image space everywhere, Off = in menus only (default). Saved as
  `imagespace=on|menus` in `docs/My Games/FalloutNV/port.ini`; `FNV_IMAGESPACE` still overrides, the preset now only
  sets `FNV_IMAGESPACE_DEFAULT=menus`. Verified on the device: the entry is added at startup and the Display page
  opens; toggling left to the user (scripted pad navigation of menus is slow and fragile: pause menu is Continue, Save,
  Load, Settings, Help, Quit; Settings is Gameplay, Display, Audio, Controls).
- **Light-heavy interior: Prospector Saloon (user save `saloon.fos`, 2026-12-08)**: 16.2 fps, 1537 draws / 770k
  prims, renderer thread 100% busy (61 ms), GPU 80%, game thread alone ~21-23 fps (debug 64, no draws: 23.5).
  Occlusion culls only 116/1048 (open room). Trivial pixel shaders (debug 128): 19.7. **Cause: multi-pass lighting.**
  `FNV_PASS_LOG=<frame>` (hook on `BSBatchRenderer::RenderPassImmediately` 0x00b994f0; names from
  `BSShaderManager::GetPassName` 0x00b4f9d0, which fails for ids >= 278: the decomp's switch in
  `bsshader/bsshadermanager.cpp` has them) gave 1426 passes for 485 geometries: 273 draw once, 212 draw 3-12 times.
  Single-pass `AddPass_Opt` (ADT10/ADTS10/ADT4/ADTS2/ADT2) ~210; the SM2 chain ~850: AD3 (112), DIFFUSEPT2/3 (151),
  TEXTURE(_Vc) (116), 2x_SPECULARDIR/PT/PT2/PT3 (300), 2x_ENVMAP (108), FOG(_A/_S) (212). The choice is in
  `BSShaderPPLightingProperty::GetRenderPasses_2x` (0x00bdf790): single pass only with <= ~6 active non-shadow lights
  (`extraPass + 5`, fewer with ambient/specular variants) and no flags 0x800/0x40000/special/castA/value; more lights
  -> the chain. Lights per property: list at +0x60 (node next +0, ShadowSceneLight +8); a light is inactive when
  `+0x110` (u16) == 0xff, NiLight(+0xf8) flags & 1, or `+0xec` (casts shadow) (0x00b70600/700/7d0).
  `bAllow30Shaders` is never read; the GPU class comes from the adapter's driver name (`atiumdag.dll` -> "ati") and
  a caps word (0x00b4f710); package 017 is loaded; `ClarifyShader` (0x00b68880) moves only a few materials to
  Lighting30ShaderProperty. Shorter light fade: no change. Profile (perf, 30 s): game thread ~50% render submission
  (BSShader pass setup 29%, NiDX9 21%), pal_d3d9 6%, ring mutex ~7%; renderer thread: `occ_collect` ~10% (byte loads
  from the uncached PBO mapping). Fixed both (bulk copy; ring spinlock `RingLock`): 16.2 -> **17.7 fps**.
- **Interior Lighting option (Settings > Display, Fast/Full, 2026-12-08)**: hook on `GetRenderPasses_2x` (0x00bdf790)
  cuts the property's light list (+0x60) to its 2 most significant lights for the call (score: dimmer x diffuse
  luminance x (1 - distance to bound / radius)^2; radius = NiLight +0xe0, specular red, Bethesda convention; position
  NiAVObject +0x8c) unless that drops > 30% of the object's light (`FNV_LIGHT_LOSS`), then relinks. The single pass
  then applies. Why 2: with the ambient term the single pass takes only `extraPass + 2` lights; cap 3: 1265 passes,
  19.8 fps; cap 6: no change. Saloon: Full 17.8 fps / 1535 draws, Fast 25.0 / 925 (all objects capped: 27.4 but
  visibly darker). Capped objects lose specular sheen (ADT4/ADT10 single-pass shaders; the specular ADTS variant is
  not allowed with ambient). Outdoors unchanged (firetest 22.4). Saved as `lighting=fast|full` in port.ini (now a
  key=value store shared with `imagespace`); `FNV_MAX_LIGHTS=0` off. Pass lists are cached per object: a change
  shows as objects are rebuilt (next load at the latest). Diagnostics: `FNV_PASS_LOG=<frame>` also prints the
  builder inputs (flags +0x20/+0x24, active lights) of geometries with >= 5 passes; `FNV_LIGHT_DUMP=1` the light
  fields of the first capped lists. GetPassName crashes for ids >= 278 when called from a hook: names come from the
  decomp's switch instead.
- **Audio (2026-12-08)**: the DirectSound PAL (`pal_dsound.cpp`) already had a software mixer writing a 48 kHz stereo
  float ring (`pal_sound.h`) for the web build; the Linux host now enables it (`pal_sound_enable(16384, 4096)` in
  `fnv_linux_frontend_start`, before the game) and drains it with an SDL audio callback (`open_audio` in
  `host_linux_gfx.cpp`, 1024-frame device buffer; on the device SDL picks `pulseaudio` = PipeWire's pulse shim; needs
  `XDG_RUNTIME_DIR`, which play.sh sets). `[audio]` logs L/R peaks, underruns and the queue every 5 s. `FNV_AUDIO=0`
  off. Mixer improvements: listener orientation (`SetOrientation` was ignored) and equal-power 3D left/right panning
  (0.8 width), linear interpolation instead of nearest-sample, a soft knee above 0.8 instead of a hard clip (gunshots
  hit 1.0). Cost at the firetest wall: 22.3 -> 21.5 fps (mixer thread ~3%, PulseAudio client ~5% of a core; Havok's two
  workers are the other busy threads).
- **Music (2026-12-08)**: the game opens each track (Data/Music/*.mp3) with CreateFile, then builds a DirectShow graph
  (`pal_dshow.cpp`); the graph's sink commands (play from position, pause, stop, volume, seek) now go to a native
  player when `pal_dshow_enable_sink()` is called (Linux host, with audio): libmpg123 loaded with `dlopen`
  ("libmpg123.so.0", on the device in /usr/lib; missing = silent music, logged) decodes into the DirectSound mixer
  (`pal_sound_set_music`), linear resampling, gain ramp; the decoded length becomes the graph's duration so track
  changes line up. `[music] play ...` logs each track. The device now has `Data/Music` (539 MB copied from the Steam
  install; not tracked). Checked: main menu theme, Goodsprings desert exploration (fades in from volume -10000).
- **Compiler re-check with graphics (2026-12-08, aarch64, device, gfxrun 30 s windows, one run each; wall = firetest,
  saloon = saloon.fos with Fast lighting)**: clang -O2 + PGO (current) wall 20.98 / saloon 23.90; -O3 + PGO 20.98 /
  24.06 (+0.7%, noise); -O3 -ffast-math + PGO 21.11 / 23.81 (noise; fast-math risks x87 NaN/compare semantics);
  clang -O2 no PGO 20.03 / 23.18; **GCC 15.2 -O2** (`FNV_CC=gcc` now also for aarch64; no PGO: clang profiles) 19.70 /
  22.72: 2% behind clang without PGO, 6% behind the shipping build, text 55.4 vs 52 MB, build 159 vs 85 s. Kept clang
  -O2 + PGO. With graphics the wall is GPU-bound, so the compiler moves it little.
- **Renderer thread profile (Saloon, Fast lighting, 2026-12-08)**: the gfx thread is 100% busy, 41 ms of packets for
  925 draws (~45 us per draw). perf: libmali 64%, our backend 22%, libc 10%. With call stacks (`perf record --call-graph
  dwarf -t <gfx tid>`): `glDrawRangeElements` 52% of the thread, `glUniform4fv` 9%, buffer binds + attribute pointers
  ~10%, texture binds 4%; inside the draw the time is spread over many unsymbolized driver functions (no hotspot):
  Mali builds a full descriptor set per draw. Added a vertex-input cache (attribute pointers + element buffer,
  `FNV_GFX_ATTR_CACHE=0` off; only 18% of attribute setups repeat, meshes use different offsets), per-program constant
  shadows that send only the changed register range (`FNV_GFX_CONST_DIFF=0` off; ~23 registers per draw), and an
  active-texture-unit cache: **no measurable change** (saloon 23.56 vs 23.54, wall 21.20 vs 21.26). Diagnosis switch
  `FNV_GFX_EXP` (renders wrong): 1 = never update constants 23.27 -> 24.39, 2 = never change textures 24.48. So the
  per-draw cost is mostly fixed: the lever is fewer draws (light cap, pass merging, culling), not cheaper GL calls.
  `[gfx] per frame:` logs attribute and constant counts every 300 frames.
- **New-game audio bugs (fixed 2026-12-08, user report)**: (1) the title theme played on to its end over the game's
  music: the game *releases* the theme's DirectShow graph without calling Stop (Windows stops a destroyed graph), and
  the graph's AddRef/Release were the no-op COM defaults. `pal_dshow.cpp` now counts references across the graph's six
  interfaces and stops/forgets the track on the last Release (`[music] stop` logged). (2) No voices at all on Linux:
  `ov_open_callbacks` only had the browser decoder, so every line answered OV_ENOTVORBIS and was skipped. Native
  decoder in `pal_user.cpp` (`ovn`): libvorbisfile.so.3 via dlopen (device /usr/lib), whole stream decoded at its
  own rate to 16-bit PCM in low memory (pcm and vorbis_info are read through 32-bit guest pointers). Checked with a
  real New Game through the menus (`FNV_START=` empty + `FNV_INPUT_SCRIPT=50000:p0002,2000:p1000,3000:p1000`: Down,
  A on New, A on the overwrite-autosave prompt): theme stops on confirm, intro narration and Doc Mitchell decode
  (~18-20 voice streams held, 3-5 MB). Note: `FNV_START=quick` skips the opening by console, so it never hit this.
- **Memory growth over a play session (user report, 2026-12-08; read from the running game only)**: stable for ~11 min
  (RSS ~500 MB, swap 2 MB), then one heavy exterior (928k prims) took GL buffers 10 -> 76 MB, brk +44 MB, guest arena
  +24 MB, and swap 2 -> ~230 MB, which stayed after leaving (zram pages only come back when touched or freed). Mali
  driver memory for the context: 232 MB (`/sys/kernel/debug/mali0/gpu_memory`, pages; `ctx/<pid>_*/mem_allocs`):
  it is file-backed RSS and cannot be swapped, so its growth pushes the game's own pages to zram. Our own GL tally
  (`[gfx] memory`) is ~127 MB of it. Suspected main cause: the exterior **cell buffer** (cache of recently visited
  cells) is sized at start-up from the *default* uGridsToLoad, (5+1)^2 = 36 cells (initializer 0x00f38328;
  interior 3), while the preset loads 3x3. Tried `uExterior Cell Buffer:General=16` ((3+1)^2): **no memory gain,
  reverted**. Route test (`FNV_ROUTE`, below) from the user's save, 12 map markers 40 s apart, god mode: RSS + swap
  flat at ~650-720 MB in both (36: 634/684/681/661 MB at ~220/260/300/340 s; 16: 704/700/694/723), i.e. no port
  leak; *(later, see "Memory census": the game's MemoryManager pools grow to a high-water mark because its reclaim GC
  never runs here; now triggered)*: the working set is larger than the device (game data ~360 MB anon, host heap ~100 MB, Mali 200-230 MB
  unswappable, on 975 MB). The 16 run crashed once at stop 8 (null in Havok `hkpWorldOperationUtil` 0x00cb3f90 from an
  AI linear-task thread, 0x0087ab39 / ProcessLists, during a cell change); not reproduced.
- **Voices stream** (2026-12-09): native ov_* now keep only the compressed Ogg and decode in `ov_read` (the game keeps
  ~35 lines open in the world: 20-30 MB of decoded PCM before, ~1 MB now).
- **Teleport (travel route) test: `scripts/device/route.sh`** (copied to the device folder). On the device:
  `[BIN=fnv_a64gfx] [SAVE=route] sh route.sh <tag> [ENV=value ...]`, e.g. an A/B:
  `sh route.sh a FNV_INI_EXTRA=...; sh route.sh b; systemctl start essway.service`. It loads `Saves/<SAVE>.fos`, turns on
  god mode, moves the player to 12 map markers 40 s apart (~10 min a run, screen on, takes the bench lock) and writes
  `/tmp/mem_<tag>.txt` every 10 s: seconds, RSS MB, swap MB, Mali driver MB, memory pressure `full avg10`. Compare
  RSS + swap at the same times between runs (single samples swing by ~50 MB), check `grep -c '\[route\]'` = 12 and
  `grep -c 'signal 11'` = 0 in `/tmp/fnv_<tag>.log`. `route.fos` is a copy of the user's "Save 11" (Courier, Mojave
  Wasteland, past character creation); the user watches the screen and reports stalls (menus, deaths).
- `FNV_ROUTE="secs:line;..."` (pal_start.cpp): console lines queued at those seconds after arrival, logged `[route]`.
  Map markers (persistent REFRs, FalloutNV.esm): Goodsprings CDF51, Primm CDF46, Nipton CDF13, Novac 9289B, Boulder
  City CDF06, Sloan E62DF, Mojave Outpost CDF4F, Red Rock Canyon CDF53, Jacobstown CDF57, Bitter Springs CDF0A, Black
  Mountain CDEFB, Goodsprings Source E3938. Avoid Quarry Junction CDF17 (deathclaws; use `FNV_CONSOLE=tgm` anyway).
  Starting from a `FNV_START=quick` save, leaving Goodsprings opens the character-creation name menu (the scripted
  opening skips it): use a save made after a real character creation (`route.fos`, the user's).
- **Static scene from the user's save (2026-12-09, fnv_a64mem, gfxrun 30 s)**: base 25.16 fps / 536k prims;
  `uGridDistantCount=10` 25.16 / 532k (no effect); **FOV 50** (`fov 50`) 27.38 fps / 398k prims (+9%, narrower view).
- **Overlay GPU %**: Mali DVFS counters `/sys/kernel/debug/mali0/dvfs_utilization` (busy/idle, cumulative), per 0.5 s.
  The firetest wall without culling: GPU 100%.
- **Startup time** (user asked to skip intro logos): no movies play (BinkOpen fails); 0-21 s splash while the master
  files load, main menu at ~21 s but loading continues (RSS 290 -> 540 MB) until the player exists (~49 s); a
  scripted `load` can only start then. Not yet profiled.
- **Rumble off by default** (user request: the motor could be left running and damage the device): `FNV_RUMBLE=1`
  enables it; the pad's motors are stopped when it opens.
- Known gaps: fixed-function draws are skipped (none seen at the porch), sRGB, fog, fill mode, D3D's half-
  pixel offset, unorm16 uploads.

## Optimization options left (inventory, 2026-12-09)

Where each scene is limited (device, aarch64 + PGO + graphics, default preset, Fast interior lighting):
- **Open exteriors** (user's wall/route saves, 20-25 fps): **GPU-bound** (Mali-G31, 2 cores, 648 MHz top clock; GPU
  94-100%) on pixel shading, plus the driver's per-primitive geometry memory.
- **Light-heavy interiors** (Saloon, ~24 fps): the **renderer thread** is 100% busy (~45 us per draw, 52% of it inside
  the driver's `glDrawRangeElements`), and the game thread spends ~half its time on render submission.
- **Headless game logic** ceiling: ~29.4 fps at the porch (A53 in-order, IPC ~0.43, icache-bound, 45 MB text).
- **Memory**: working set ~650-720 MB (game data ~360 MB anon, host heap ~100 MB, Mali 200-230 MB unswappable) on
  975 MB: zram swapping, ~10% full memory-stall pressure while roaming.

Estimates are rough; "measured" means a number exists in this file.

### GPU (exteriors)
| Option | Expected | Cost / risk | Notes |
|---|---|---|---|
| FOV 50 (console `fov 50`, or a Settings option) | +9% measured, -26% prims | narrower view | User's taste; also cuts Mali geometry memory. |
| Render resolution 400x300 | +8% measured (23.3 vs 21.5 porch) | blurrier | 480x360 now. |
| **Dynamic resolution** (scale the 3D view between e.g. 360p and 480x360 by GPU time) | keeps fps steady in heavy views | moderate (render-target resize, HUD stays native) | Best quality/fps trade for a GPU-bound device. |
| Screen-size culling (`FNV_SCREEN_CULL=<px>`, done, off by default) | 4 px: -8% draws, -0.4% prims, fps unchanged (measured) | none visible | Prims barely move, so little GPU or Mali-memory gain. |
| Occlusion culling extensions | wall 17.4 -> 22.5 already measured | moderate | Cull shadow/reflection/other passes too; a same-frame occluder pre-pass (large static meshes) to cut the 3-7 frame map lag. |
| Shorter object/actor/item fades (`fLODFadeOutMult*`), sparser or no grass | unmeasured, likely a few % | visible | `uGridDistantCount` 20 -> 10: no effect (measured); terrain LOD distances: no change in prims. |
| Cheaper shaders per material | unmeasured | moderate | e.g. drop specular/env-map terms beyond a distance, fog per vertex; `gfx_d3dbc.cpp` can rewrite per shader hash. Trivial pixel shaders = upper bound (+23% at the porch). |
| HDR target RGBA16F -> R11G11B10F / RGB10A2 | +4% measured with RGBA8 (noise) | low | Bandwidth only. |
| GPU clock above 648 MHz | proportional | hardware/thermal risk; system change | Check the DVFS table/governor first; needs the user's OK. |

### Renderer thread and draw count (interiors)
| Option | Expected | Cost / risk | Notes |
|---|---|---|---|
| **Single-pass lighting shader** for `BSShaderPPLightingProperty` (replace the SM2 chain AD3 + DIFFUSEPT + TEXTURE + 2x_SPECULAR + ENVMAP + FOG with one GLSL pass, up to ~8 lights) | Saloon ~1500 -> ~500 draws, faster than Fast lighting at Full quality | contained but must match the original lighting math (decomp `bsshader/` is the reference) | Hook point: `GetRenderPasses_2x` 0x00bdf790 (the light cap's hook). Biggest interior lever. |
| Constant uploads through a UBO ring | <= 5% (FNV_GFX_EXP=1 upper bound) | moderate | Driver snapshot of uniforms per draw. |
| Fewer texture binds (sort/bind arrays) | <= 5% (FNV_GFX_EXP=2) | moderate | |
| Vulkan backend (blob Vulkan 1.3, 64-bit) | lower per-draw CPU | large; DXVK needs patches for the G31 | See "Planned after CPU". |
| Per-call GL caches (done) | none measured | - | Vertex-input cache, changed-range constants, active unit: no change; the per-draw cost is mostly fixed. |
| Native GL renderer replacing the D3D9 layer | ~20-25% of the renderer thread at best | months | Not recommended: the driver's per-draw cost stays. |

### Game thread (CPU)
| Option | Expected | Cost / risk | Notes |
|---|---|---|---|
| **Refresh the PGO profile** with the graphics build in real play (exteriors, interiors, combat, menus) | a few %? | low | Current profile is headless porch; render submission code paths are barely in it. |
| Cut render-submission overhead in `pal_d3d9.cpp` (packet encoding, redundant SetRenderState/SetTexture filtering before the ring) | unmeasured; submission is ~50% of the game thread in interiors | low-moderate | Profile the game thread in the Saloon first (BSShader pass setup 29%, NiDX9 21% earlier). |
| Callee-saved `out()` elision in the lifter | ~1% | correctness risk | See "Planned (CPU)". |
| Regenerated order file for the aarch64 graphics build | <1% | low | lld call-graph sort with PGO measured +0.7%. |
| More parallel work (tasklets on; Havok workers; `bMTRendering` measured a loss) | unclear | high | See "Finding new work to parallelise". |
| Audio mixer outside its lock; larger PulseAudio period | ~0.5 fps (audio costs ~0.7-1 fps total) | low | Mixer thread ~3%, PulseAudio client ~5% of a core. |

### Memory
| Option | Expected | Cost / risk | Notes |
|---|---|---|---|
| Fewer primitives (FOV, culling, fades) | Mali geometry memory scales with prims (~100 MB of its total) | as above | Unswappable: every MB here is a MB less zram. |
| Mali driver tuning | unknown | unknown | Page pools already capped to 4 MB each; look for blob env/sysfs knobs for the tiler/heap growth; check `mem_allocs` by flags. |
| Find the host heap's ~100 MB (brk) | tens of MB? | low to investigate | libmali CPU allocations, our program/shader caches, GLSL strings, PAL pools (`[mem]`). heaptrack or malloc stats on the device. |
| Sound buffers (22-35 MB of DirectSound PCM) | ~10-20 MB | moderate | Share duplicated buffers, or keep effects compressed/ADPCM; sound effects are already halved in rate. |
| Game geometry CPU copies (NiGeometryData kept after upload) | possibly large | high (the game and Havok may read them) | Needs a census of the guest heap first. |
| `iPreloadSizeLimit` (25 MB now) lower | small | low | Preload cache. |
| zram: lz4 -> zstd (better ratio, more CPU), swappiness | more effective RAM | system change on the user's device: ask | zram 1 GB lz4 now. |
| Exterior cell buffer 36 -> 16 | **none measured** (route test), reverted | - | One Havok crash in that run (see the memory note). |
| Voices streamed (done) | 20-30 MB saved | - | |
| **Memory-reclaim GC trigger (done)** | swap <=112 MB on the route (was 200+), arena stops growing | - | `FNV_MEM_GC_MB` (default 700): signal 6 to `MemoryManager::ProcessMemoryProblem` (drops the oldest buffered cell, frees unused pool pages). Tune the threshold, or trigger earlier passes. |
| Command ring 64 -> 32 MB (done) | -38 MB arena | - | `FNV_RING_MB`. |
| BMEM fixed area | 0 resident (census) | - | The 1280 MB reservation is unused address space, not memory. |

### Stability items found on the way
- Intermittent null-pointer crash in Havok `hkpWorldOperationUtil` (0x00cb3f90 / 0x00cb55fa / 0x00cf8e85) on an AI or
  worker thread during cell changes: seen at a Strip start and in three route runs. **Root cause** (memory-growth
  notes): the island-sort comparator of `cleanupDirtyIslands` dereferences islands that a cell change emptied; a
  comparator guard only moves the fault (tried, reverted). **Fixed (2026-12-11, `FNV_HAVOK_STRIP`, default on):** a
  validity filter on `cleanupDirtyIslands` (0x00cb55d0) drops corrupt islands (dangling `entities.data`/`data[0]`) from
  the dirty list before the sort - 0 crashes / 8 runs with the scene-graph tasklet on, vs 3/4 with the filter off.
- Inert engine features worth reviving: `Lighting30ShaderProperty` single-pass lighting (see "Dormant-optimization
  scan"); the same lever as the single-pass lighting hook above.
- **Crash root-caused (2026-12-09):** the fault is `worldOperationUtil_less_hkSimulationIslandPtr` (0x00cb3f90), the
  quicksort comparator of `hkpWorldOperationUtil::cleanupDirtyIslands`; it null-checks the island pointers but then
  dereferences `entities.data[0]->m_uid` (island `entities.data` at +0x48), assuming no island is empty. A cell change
  detaches entities from islands while a worker sorts them, so an emptied island faults. **A comparator hook does not
  fix it:** guarding the comparator (skip / return a consistent order for empty islands) only moves the fault into the
  quicksort (`hkAlgorithm_quickSortRecursive`, 0x00dd7d00) or the cleanup loop, which deref the same island elsewhere -
  the freed/empty island is touched in several places. Tried and reverted (two builds crashed at load/teleport with the
  guard in). **Fixed (2026-12-11):** a validity filter on `cleanupDirtyIslands` (`FNV_HAVOK_STRIP`, default on)
  validates each dirty island (pointer, `entities.data`, count, `data[0]` must be plausible guest-heap addresses) and
  drops corrupt ones before the sort, neutralising the comparator/quicksort/merge derefs at once. A serialising mutex on
  `TES_LockHavokUpdateMT` (`FNV_HAVOK_SERIALISE`) reduced but did not eliminate the crash (scene-graph tasklet workers
  bypass that lock); the filter is the fix. With it, `bTaskletActorSceneGraphUpdates` can be re-enabled safely.

## Memory census and asset residency (2026-12-09)

The user reported the game running out of memory and crashing during world traversal. Measured with a new
address-range census (`scripts/device/census.sh`: splits RSS/swap into guest-exe / recomp-bin / glibc-heap /
guest arena [0x40000000,0xa7000000) / BMEM fixed area [0xa7000000,0xf7000000) / libs / anon, every 20 s) during
a `route.sh` travel run (shipping `fnv_a64gfx`, `route.fos`, 12 Mojave markers):

- **The BMEM fixed area is empty** (0 resident pages at every sample): the game's MemoryManager pools are
  VirtualAlloc'd into the *guest arena*, not the fixed reservation; the 1280 MB fixed area is unused address space.
- **The arena is the bulk of the working set**: ~290-350 MB total (RSS 180-290 + zram swap 100-175) from the porch
  through traversal; it grows with each cell change (more cell types load) and its cold pages go to zram.
- **glibc heap** ~90 MB total (RSS 40-68 + swap 31-53); **Mali** 170-221 MB, file-backed and unswappable, growing
  with the view's geometry.
- **Swap peaks at 243 MB**, PSI full avg10 4.57 during traversal: the working set (~470 MB anon + ~200 MB Mali)
  exceeds what the device keeps resident, so the game thrashes zram. That is the "runs out of memory" the user sees
  - pressure/thrash, not an OOM kill (no OOM entries in dmesg).
- The run **crashed at teleport 8** with the known Havok race (null in `hkpWorldOperationUtil`
  0x00cb55fa/0x00cf8e85, AI/worker thread, guest stack through ProcessLists 0x0087ab39, during a cell change) -
  the third occurrence; memory pressure widens its race window (see "Stability items").
- Guest asset residency is **not** controllable from the port: the game's MemoryManager pools grow to a high-water
  mark and are never returned (no allocator hook exists). The port's own retention is small (PAL pools: sound
  16-26 MB, textures ~6, buffers ~5) because CPU texture/buffer copies are already dropped and the ETC2 pack is
  pread per level - "stream more aggressively from the SD card" is already true port-side; the residency is guest
  BMEM. The INI cache knobs (`iPreloadSizeLimit=25 MB`, `sEssential/UnessentialFileCacheList`, audio cache 2 MB)
  are marginal against the arena.

Changes made and measured (variant `fnv_a64stream`, env-gated; shipping defaults unchanged until confirmed):
- **`FNV_RING_MB`** (default **32** since recomp `b8688a3`, was 64): the D3D command ring is `low_calloc`'d (zero-filled, fully resident) guest-arena
  memory whose write pointer sweeps all of it within minutes. 32 MB is 8x the largest packet (a 2048 DXT5 level,
  4 MB). gfxrun porch A/B at the same timepoint: **arena 552 -> 514 MB (-38)**, draws/prims/fps unchanged, no
  upload drops. Route validation: 12/12 teleports, no drops; now the default.
- **`FNV_SCREEN_CULL=<px>`** (default 0=off): culls objects whose projected bounds are under a pixel diagonal
  (`occ::tiny`, fnv_hooks.cpp), on top of occlusion culling. At 4 px: **604 -> 555 draws (-8%)** but prims
  915K -> 911K (-0.4%) and fps unchanged (the porch is GPU-bound); screenshots identical (sub-4px objects are
  invisible). Modest: prims are the main Mali geometry cost and they barely move. Kept as an off-by-default option.
- `census.sh` dumps the Mali `mem_allocs` every 3rd sample for driver-memory analysis.
- **Memory-reclaim GC trigger (2026-12-09):** the guest BMEM pool only grows (high-water, never returned), which is the
  "keeps growing" the user saw. The game already has its own reclaim - `MemoryManager::ProcessMemoryProblem` passes,
  where pass 5 drops the oldest buffered cell and pass 6 frees unused pool pages - but only runs it when the
  MemoryManager signal at +0x134 is set, and nothing sets it here (allocations never fail, so the game's low-memory
  path never fires). The port now sets that signal: a hook on `GetMainThreadMemoryProblemPassSignal` (0x00878110,
  thiscall, ecx = the manager) writes signal 6 when the status thread sees rss+swap over `FNV_MEM_GC_MB` (default 700),
  at most about every 100 frames; `[mem] gc` logs each trigger. Route A/B: swap held at <=112 MB where the untriggered
  build climbed past 200 MB, and the arena stops growing. The intermittent Havok island race (see Stability items) is
  unrelated and still occurs on cell changes.

Not yet done: host-heap breakdown (the ~90 MB glibc heap; needs heaptrack/mtrace on the device), Mali
mem_allocs during traversal (now captured by census.sh), iPreloadSizeLimit (marginal), zram lz4->zstd (system
change, needs the user's OK).

## Dormant-optimization scan and texture streaming (2026-12-09)

Scanned the decomp + port for engine features that are compiled in but disabled or never fire here - the same pattern
as the memory GC, which only ran on allocation failure. Findings:

- **Texture streaming is already in place (enabled; not a new change):** texture levels are read on demand from the
  ETC2 pack (`textures.etc2pack`) - `upload_block` hashes the uploaded level and `pread`s just that level's ETC2 bytes
  (gfx_gles.cpp); only the pack index is held in memory. The PAL keeps no CPU copy of an uploaded level
  (`pal_d3d_fill_level`; `FNV_TEX_SHADOW=1` to keep one) and drops the top mip(s) (`FNV_TEX_SKIP`, default 1). So
  "stream from the SD card, don't hold" is already true port-side. Still open: a budgeted LRU mip-streaming (small mips
  resident, top mips on demand) to cap resident texture memory.
- **SM3 single-pass lighting (`Lighting30ShaderProperty`) is inert on PC:** `Renderer::bAllow30Shaders` is never read
  and `ClarifyShader` (0x00b68880) moves only a few materials, so the engine's cheaper single-pass path barely runs.
  This is the same lever as the planned single-pass-lighting hook (the biggest interior win); enabling it broadly is an
  RE project, not a flag flip.
- **No texture/mip-streaming system exists in the engine** - there is nothing to enable there; the pack + mip-skip
  above is the only streaming lever.
- The other dormant mechanisms are catalogued and not worth enabling: `bMTRendering` (dormant on PC, crashes; re-tested
  a loss) and the placebo `bUseThreaded*` INI keys (never read). Everything cheap that was dormant is now on: tasklets,
  3 PTM workers, the memory-reclaim GC trigger, ring 32, fast interior lighting, image space in menus.

## Planned after CPU

- GLES 3 renderer: **done** (see "Graphics bring-up" above).
- DXT textures: Mali-G31 lacks BC (confirmed: Vulkan `textureCompressionBC = false`). **Done**: offline ETC2 pack
  (`work/texpack/`), etcpak for textures missing from it.
- Vulkan alternative (asked 2026-12-07): the device has the Mali blob Vulkan 1.3.303 (conformant) and PanVK, both
  also in /usr/lib32. dxvk-native would be the shortest path (forward D3D9 calls to its device; it does shaders and
  a submit thread), but the G31 lacks `robustBufferAccess2` (DXVK 2.x requires it), BC textures, `depthClamp`,
  `fillModeNonSolid`: DXVK needs patches. Own D3D9->Vulkan backend = lower per-draw CPU than GLES (~900 draws per
  frame on an A53). Before choosing: build dxvk-native for armhf and see what fails on the blob; microbenchmark
  per-draw CPU cost GLES vs Vulkan.
- **Steam's Fossilize shader cache (checked 2026-12-09)**: `SteamLibrary/steamapps/shadercache/22380/fozpipelinesv6/
  steam_pipeline_cache.foz`, 2.7 GB, DXVK output aggregated from many users (92 app records, many DXVK versions; entry
  key = 24 hex tag + 16 hex hash, JSON or varint-packed SPIR-V payloads): 138,605 shader modules, 587,793 graphics
  pipelines, 594 render passes, 869 samplers. **No use for precompiling here**: Vulkan SPIR-V, not GLSL; no D3D9
  bytecode to map back to our shaders; those PCs ran other shader packages; any driver binaries are desktop GPUs.
  Our own `shadercache/` already persists program binaries (only first encounters compile); for those, a warm-up of
  the VS/PS pairs seen in our own sessions would be the fix. **For a Vulkan backend** DXVK's source is the reference;
  the archive could serve as a compile test corpus (fossilize-replay on the device's Mali Vulkan) before starting
  one. Every record requires `robustBufferAccess2` and null descriptors, which the G31 lacks (the known DXVK gap).
- Input (SDL game controller -> XInput pad 0), audio (DirectSound mixer -> SDL, music via libmpg123, voices via
  libvorbisfile), device launcher (`Fallout New Vegas.sh` in `/storage/roms/ports`): **done**.
- **One binary for both GPU drivers (2026-12-09, user request: ROCKNIX normally ships Panfrost)**: aarch64 graphics
  builds now link against `sysroot-aarch64-panfrost` (Mesa glvnd `libEGL.so.1` / `libGLESv2.so.2`; no `-lmali`). The
  blob's libraries have the same sonames and no symbol versions; on the blob the gl* references resolve at run time
  through its `libGLESv2` -> `libmali-hook` -> `libmali`. Measured: the Mesa-linked binary on the blob 25.8 fps vs the
  blob-linked 26.3 (user's Mojave save, noise). So `fnv_a64gfx` runs on whichever driver is active (`gpudriver`); the
  shader cache keys programs by driver version, so each driver keeps its own entries. `FNV_GFX_SYSROOT=sysroot-aarch64`
  still builds the old blob-only binary.
- **Draw Distance (2026-12-09, user request)**: the engine has no all-geometry distance limit (per-category fades,
  distant LOD, a far plane at ~354k units). Added in the main culling pass hook (`BSCullingProcess::Process`
  0x00c4ee90, set up in the `NiCullingProcess::Process` hook 0x00c4f070, independent of occlusion): skip any object
  whose bounding sphere lies wholly beyond the distance from the camera (not the pass root, ShadowSceneNode, or
  unmaintained origin bounds). Settings > Display > **Draw Distance**: Full (off, default) / Far 40000 / Medium 20000
  / Near 10000 units, saved as `drawdist=` in port.ini, applies at once; `FNV_DRAW_DIST=<units>` overrides,
  `FNV_DRAW_LOG=1` logs tested/culled per 150 frames. User's Mojave save: Full 25.75 fps / 533k prims, Far 26.72 /
  488k, Medium 28.13 / 417k, Near 29.12 / 398k (645 of ~2550 objects). Far looks unchanged; Medium drops the far
  mountain ranges (open sky); Near also the middle distance. `add_display_option` now takes 2-4 value labels.
- **FPS Cap / FPS Counter (2026-12-09, user request)**: Settings > Display > **FPS Cap** 20/30/60 (default 60,
  `fpscap=` in port.ini) and **FPS Counter** Off/On (default on, `fpscounter=`), both apply at once (`fpsopt` in
  `fnv_hooks.cpp`). The cap paces the game thread's `dv_Present` (pal_d3d9.cpp: sleep until the frame's slot, a late
  frame restarts the schedule; the sleep counts as waiting, so the overlay's "CPU" stays the game's own rate).
  `FNV_FPS_CAP=<n>` overrides (0 = none); `FNV_BENCH` runs are uncapped. Benchmarks below 60 fps are unaffected by the
  default. Checked from the sky save: cap 20 -> 19.99 fps, 30 -> 29.98, counter off -> no overlay (screenshots).
- **Where a sky-only frame goes (2026-12-09, user's Save 14 copied to `Saves/sky.fos`, looking straight up)**: 39-43
  fps, 74 draws / 36k prims, GPU 18%, renderer thread idle 19-21 of 24 ms: **purely game-thread bound**, rendering
  submission is negligible. Main thread (`FNV_STACK_PROFILE`, 34 s; inclusive shares of the main thread's time):
  | Share | What |
  | --- | --- |
  | 16.1% | **Waiting for the AI linear task threads** (`AILinearTaskThreadManager_WaitForThreads`). The thread it waits for (45% of a core) runs `NavMeshObstacleManager` (obstacle AABBs from Havok `hkPackedNiTriStripsShape_getAabb` 11%, `setTransformedPos`, obstacle maps, `ProcessNewReferences`, `UpdateObstacleBounds`); the second AI thread (32%) runs the Havok step (agents, constraint solver, 3-axis sweep, ray casts) and `UpdateSelectedDownwardPass` |
  | 14.5% | Culling (`BSShaderUtil_AccumulateScene` -> `BSCullingProcess_Process`, 12.9% under `ShadowSceneNode_OnVisible`): the loaded grid's hierarchy is still walked node by node with frustum plane tests (`WhichSide`, `NiPlane::Distance`) although nothing passes |
  | ~13% | Particles nobody sees: `TESObjectCELL_RunQueuedParticleUpdates` 8.4% (`NiParticleSystem::UpdateSystem`, modifiers, colour) + `NiPSysBombModifier::Update` 4.6% under the player update (one `sqrt` per particle per frame) |
  | 10% | `NiAVObject_Update` / `UpdateDownwardPass` / `UpdateWorldBound` (scenegraph transforms; 3 tasklet threads at ~6% each do the actor part) |
  | 5.7% | `ProcessLists_ParallelUpdateAnimationScenegraph` (actor animation, parallel) |
  | 4.5% | Scripts (`TES_RunScripts`) |
  | 4.2% | `PackedTaskQueueProcessor` spinning in `BSAtomicCompareExchange` (MobileObject message queue TryPop) |
  | 3.8% | HUD/menu rendering (`InterfaceManager_DrawInterface_Screen`) |
  So the remaining cost of an empty view is simulation (AI/Havok/obstacles, particles, scripts) plus the culling walk;
  ideas: skip off-screen particle system updates (the game's own `bCullParticles`-style flags not yet checked), cheaper
  rejection high in the culling tree, look into why `NavMeshObstacleManager` re-derives obstacle AABBs every frame.
- **Display settings are saved (2026-12-09, user report: LOD sliders reset every run)**: `WritePrivateProfileStringA`
  used to drop every write, and the graphics preset answered before any file. Now writes go to the named INI and to
  `<file>.port` (only what the game itself saved), and lookups go: `FNV_INI` / `FNV_INI_EXTRA` (explicit overrides) ->
  `<file>.port` (the player's choices) -> `FNV_INI_PRESET` (the low preset, set by the front end) -> the file. The game
  writes nothing at start-up (checked: no `[ini] saved` lines to the porch), so the preset still applies until the
  player changes a setting. `[ini] saved [Section] key=value in <file>` logs each write.
- **zram (user request 2026-12-09)**: ROCKNIX's "zstd" option keeps lz4 as the primary and only recompresses pages idle
  10-20 min with zstd (timer `rocknix-memory-recompress`, every 10 min; `/usr/bin/rocknix-memory-manager`, config
  `/storage/.config/swap.conf`). Now: zstd is the primary (`/storage/.config/zram-zstd.sh`, run by the drop-in
  `/storage/.config/system.d/rocknix-memory-manager.service.d/zram-zstd.conf` after the manager's setup: swapoff,
  reset, `comp_algorithm=zstd`, same disksize, mem_limit half of RAM, swapon) and the timer and its service are
  masked (symlinks to /dev/null in `/storage/.config/system.d`). Verified after a reboot. Undo: delete those three
  files and reboot. Changing zram options in EmulationStation reloads through the manager (back to lz4 until reboot).
- Open: mip streaming from the texture pack (fixed budget, LRU), Bink video (intro movie), the Courier's Stash
  textures are not in the ETC2 pack (encoded at run time by etcpak), Brightness slider is dead (`SetGammaRamp` no-op).

## Sync from the development tree (2026-12-17)
- **Gate pathing fix:** the lifter now honours the x87 control word: `fldcw` stores a per-thread value
  (`fnv_fpucw()` in fnv_recomp.h), `fnstcw` returns it, and `frndint` / `fist` / `fistp` round with its RC bits
  (`fnv_x87_round`). Before, the CRT's `floor()` rounded to nearest, NavMeshGrid::GetTriangleData picked the wrong
  cell, and NPCs arriving at the Freeside/Strip gate started their paths on the wrong navmesh and piled up.
- **Parallel scene culling on by default (`FNV_PCULL=3`, `0` off):** the game thread and two workers split the main
  culling pass (items below ObjectLODRoot; interiors: portal-graph rooms, each worker with its own copy of the room's
  compound frustum; NPC heads culled on workers with their accumulator group calls replayed in order). The results are
  registered in the serial order, so the draw lists are the same as without it.
- **Vulkan on both device profiles** (`T_GFX_API=vulkan`); the code's default is Vulkan where the Mali blob's ICD
  exists, GLES otherwise. `FNV_GFX_DEBUG=64` skips draw calls in both backends (CPU-only measurements).
- Native-resolution interface with a lower world resolution (menu Resolution), FXAA option, Strip Draw Distance
  option, texture streaming, on by default (`gfx_stream.h`; build.sh step 4 writes the v2 pack with mip chains up to
  1024 px plus the streamed `_s` texture archives; pool = Settings > Texture Size, Small 32 MB recommended), worker repacking of skinned meshes
  (`FNV_PACK_MT`), and the diagnostics used for the above (`FNV_PCULL_LOG`, `FNV_PCULL_DIAG`, `FNV_MOVE_TRACE`,
  `FNV_SUBMIT_AUDIT`).
- ArkOS: the ports entry falls back to a system unit (`T_DETACH_FALLBACK`) when there is no user systemd manager.
- Verified: `FNV_SKIP_DATA=1 ./build.sh --device rg35xxpro --distro rocknix` lifts and builds cleanly with the PGO
  profile. Known risk: on the H700 under Vulkan the Mali driver can fail to map GPU memory on the Strip (once it lost
  the device); `FNV_GFX_API=gles` switches back.

## Sync from the development tree (2026-12-19)
- **Vulkan suballocator: the menu-churn ratchet fix (`FNV_VK_ALLOC` bits 7+8, built-in default 384).** Each renaming
  buffer keeps up to 3 private standby ranges (a rename claims its own matured standby and bypasses the shared hole
  pool), and dead buffer ranges enter per-size-class reserves that creates claim first. Under continuous menu
  open/close this keeps committed memory flat (59 MB over 15 min, zero new blocks after the loading phase) instead of
  ratcheting toward an OOM kill (~17-24 min before); Mali driver pages plateau instead of growing 63k->143k. The
  allocator's bottleneck was maturity latency (the GPU must finish drawing from a range before reuse), not size
  diversity -- power-of-2 size-class rounding (bit 9, `FNV_VK_ALLOC=512`) measured worse and stays gated off.
  Diagnostics: `[vk]` block/reserve/alloc-size stats (`FNV_VK_ATTR=1`). This also removes the memory-pressure trigger
  of the occasional Mali device loss at the Strip under Vulkan.
- **Memory-reclaim GC trigger reworked:** wall-clock gating replaces a 100-present-frame gate that could not re-fire
  during stalls -- kernel pressure (`PSI`, else MemAvailable+swap): at most every `FNV_MEM_GC_SECS`=6 s; proactive soft
  floor: when the process's rss+swap exceeds `FNV_MEM_SOFT_MB`=650 MB, at most every `FNV_MEM_EVERY`=45 s. A travel
  route A/B: memory-neutral in end totals (retention, not scheduling, is the binding constraint), zero cost, no
  crashes; repeated pass-5 cell drops are survivable. The engine's reclaim machinery is signal-gated and dormant on
  PC (nothing ever sets the MemoryManager signal), so this injection is what makes it run at all.
- **Working-set census + reclaim knobs, all env-gated and default-neutral.** `FNV_MEM_CENSUS=<s>` logs the arena split
  every n seconds: BMEM pool committed totals and how much sits in fully-empty pages (what reclaim pass 6 can free;
  pools are walked via `DAT_011f67b8`, member offsets +0x40/+0x48/+0x4C/+0x50/+0x58), per-heap stats via
  `MemoryManager::GetHeapStats` (the manager pointer is captured from the signal getter hook), the texture-palette
  purge budget/flag state, and rss/swap. A new hook on `GarbageCollector::Update` (0x00868850) drives `FNV_GC_DRAIN=k`
  (k-1 extra drain calls per frame; the engine deletes only 10-20 queued items per frame), `FNV_TEXPURGE_SECS`/`N`
  (periodic `BSTexturePalette::PurgeUnusedTextures` with a temporary budget write -- the engine's own per-frame purge
  never fires because its "partially purged" flag is never set at runtime), plus gated `malloc_trim(0)` under kernel
  pressure (`FNV_MALLOC_TRIM`) and translated-shader-cache size logging in both renderers. Measured on device over a
  full travel route: pools stay flat at 67-77 MB with zero fully-empty pages, the main heap plateaus at 144 MB
  committed / ~90-100 live (interior fragmentation is never decommitted), so no large reclaimable term exists and all
  three knobs measure neutral -- kept for future sessions, defaults off.
- **Launcher: command ring 32 -> 16 MB** (`FNV_RING_MB`, in `scripts/device/play.sh`): the ring is zero-filled at
  startup so all of it is resident; ~15-16 MB less rss+swap, validated with no cost (two interleaved porch pairs, a
  full travel route, and a Strip A/B with identical fps).
- **Resolution option: on-screen notice.** Changing Settings > Display > Resolution now raises the base game's
  restart-style dialog (the same call shape as StartMenu_SaveSettings' ShowButtonDialog ->
  `Interface_CreateMessageMenu` 0x00703e80: text, warning context 0x12, button label) reading "Resolution <name> --
  applies at the next start."; the change itself still applies at the next start. `FNV_MSGTEST` fires it in-world for
  testing without menu navigation.
- Test harness: `FNV_WALK=<max>` auto-walks while the stick sits at its rest point (manual steering still works);
  input-script steps gained a hold-key form (`ms:H<hex>`).
- Verified: `FNV_SKIP_DATA=1 ./build.sh --device rg35xxpro --distro rocknix` lifts and builds cleanly with the PGO
  profile.
