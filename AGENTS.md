# FNV on a handheld: contributor notes

Fallout: New Vegas (your own Steam or GOG copy), and with the same runtime Fallout 3 and Skyrim (2011), running natively
on an **Anbernic RG35XX Pro** and on R36S-style clones. It uses the static recompilation from [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp),
built on [momusdigital/fnv_decomp](https://github.com/momusdigital/fnv_decomp). The goal is to see how far it can be
pushed on a 1 GB Mali-G31 handheld; "potato" quality is expected.

**To build, follow README.md** (`build.sh`, or `build.bat` on Windows). This file is for contributors: layout,
building by hand, architecture gotchas, test harnesses, and what is known / planned. Nothing here is needed to
install or play the game.

## Current state

Playable from the Ports menu on both devices: base game and all DLC, sound effects, voices, music, radio, controller
with rumble. No video playback (Bink is skipped).

- Renderer: chosen per device profile (`T_GFX_API`, Skyrim `T_GFX_API_TES5`; the launchers pass it as
  `FNV_GFX_API_DEFAULT`): **Vulkan** where the Mali blob's Vulkan ICD exists, except Skyrim on the RG35XX Pro (GLES);
  GLES on Mesa/Panfrost. Each game's Settings > Display > **Renderer** (port.ini `renderer=`, next start) overrides the
  default; an explicit `FNV_GFX_API=gles|vulkan` overrides both. Vulkan skips depth/stencil loads and stores a pass
  does not need (`VK_KHR_load_store_op_none`; `FNV_VK_DEPTH_NONE=0` off). ETC2 texture pack with **texture streaming by default**: mip chains up to 1024 px loaded into a
  fixed pool (Settings > Texture Size; Small = 32 MB is the recommended default on 1 GB devices).
- Vulkan buffer pool (gfx_vk.cpp, 2027-01-01, all games): a freed range is merged only with neighbouring holes that are
  still young, so a long-free hole keeps its age instead of being re-stamped young by a small free next to it; free
  space now matures and is reused instead of new 4 MB blocks being opened
  (the H700 grew to 51 blocks, 204 MB of driver memory, for 35 MB live). H700 New Vegas: 216-236 -> 80 MB committed,
  swap 152-179 -> 0 MB; Fallout 3 102 -> 66 MB; fps unchanged. `FNV_VK_ATTR=1` logs block opens.
- Loading screens run uncapped (pal_d3d9.cpp, all games; `FNV_LOAD_CAP=1` keeps the cap): the cap is skipped while the
  game's LoadingMenu is up (`fnv_loading_screen()` per game: NV 0x011da0c0, FO3 0x0123a938, Skyrim memgc's menu from the
  constructor 0x0086f010 and accessor 0x0086f290) and the last frame drew < 100 draws. Clone, cap 20, start to world:
  FO3 71 / 56 -> 41 / 41 s, NV 78 / 66 -> 62 / 63 s. `[fpscap]` log lines.
- Texture streaming in both renderers: `FNV_TEX_PRIORITY=1` (asks served largest-on-screen first) and
  `FNV_TEX_EVICT_ALL=1` (textures unused for `FNV_TEX_MIN_AGE` frames drop to their tails every frame); the FO3 and
  Skyrim launchers set both (they did before the code was public: until 2027-01-02 public builds ignored them).
  `[gfx] texture reloads` every 300 frames counts what drops cost.
  Skyrim sends OP_WORLD (pal_d3d9.h 44) from tes5_hooks.cpp drawdist::begin when the world is drawn; with it seen, the
  renderers skip that eviction on a frame after one without the world, so the pause menu / journal no longer drop every
  world texture (which then all streamed back in). NV/FO3 do not send it (unchanged).
- Vulkan (gfx_vk.cpp upload_buffer): a buffer renamed for a D3DLOCK_DISCARD write no longer copies its old contents
  (undefined in D3D; GLES orphans), `FNV_VK_DISCARD=0` restores. The copy read uncached memory: Skyrim's 4 MB dynamic
  buffer, discarded twice a frame during a dart trap's effect, cost ~40 ms a copy on the H700. H700, all three games,
  same binary on/off x2: neutral (NV Strip 15.2, firetest 28.0, FO3 Megaton 21.3, Skyrim Helgen 20.5); Skyrim trap
  lowest 10-12 -> 19 fps; 10-minute soaks clean. The `[vk]` stats line counts renames without a copy.
- Skyrim book text (recomp/tools/mobile_archives.py `kept()`, Skyrim only): the Book menu sizes the page render target
  the text is drawn into from the game-side page texture, and streamed textures keep their <= 64 px archive copy on the
  game side, so every book's text was a 64x64 smudge. Book/note diffuse textures (`\clutter\books\`, DLC folders too)
  are now kept whole in the streamed archives (Skyrim - Textures_s.bsa 62 -> 69 MB); page targets 512x512. build.sh
  remakes an existing work/tes5/mobile_s once (marker `.books`).
- Input scripts: `ms:p<hex>/<hold ms>` holds pad buttons for that long (default 300 ms; a 300 ms A grabs Skyrim items).
- On-screen keyboard (host_linux_gfx.cpp `kb_handle`, one panel renderer `pal_kb_render` for both backends): a typed key
  is held ~60 ms and released by a later pad poll (it used to sleep the poll). PAL low heap (pal_kernel.cpp): size
  classes with eight steps per power of two, per-thread caches up to 2 KB, chunks returned when empty.
- Skyrim mesh region (tes5_hooks.cpp `meshcold`, `FNV_MESH_COLD`, default 2; 1 = MADV_COLD, 0 = off): after
  NiTriShapeData::LoadBinary 0x00ac3290 the five arrays move into one 256 MB region (fnv_host_low_map, own size-class
  allocator) and the engine copies are freed; DoHeapFree 0x00a487b0 routes region blocks back, and the MemoryManager size
  query 0x00a48640 answers for them (Reallocate 0x00a48f60 asks it; never hit in a 20-minute teleport route, 20k meshes,
  90k frees). Every `FNV_MESH_COLD_SECS` (20) the used part gets MADV_PAGEOUT. Region use levels off (~90 MB for 20-65 MB
  live). H700 GLES Save 47: RSS 638 -> 589 MB, fps 20.38 vs 20.46; clone: RSS 752 -> 641-670 MB, fps unchanged.
  Kernels without MADV_PAGEOUT (< 5.4) refuse it harmlessly (the log line says "madvise failed").
- New Vegas's preset (host_linux_gfx.cpp kLowPreset) sets `bTaskletActorSceneGraphUpdates=1` (stock 0): the ~15%
  actor skeleton update moves onto the tasklet threads; R36S clone Strip save 17.07 / 17.12 -> 18.51 / 18.55 fps
  (+8.5%). The Havok island filter (`FNV_HAVOK_STRIP`, default on) covers the cell-change race it once exposed.
- **Parallel scene culling on by default** (`FNV_PCULL=3`): the game thread plus two workers split the main culling
  pass, including interior portal rooms and NPC heads.
- Native-resolution interface (640x480) with a lower world resolution (menu Resolution, 480x360 default), FXAA,
  8-bit HDR targets on the H700 launcher, command ring 16 MB (`FNV_RING_MB=16`).
- Shipping build: **aarch64 + PGO + graphics** (`fnv_a64gfx`). armhf and i686 builds still work for experiments.
- Typical frame rates with saved settings (2026-12-20, 320x240 world to isolate the CPU): H700 GLES Strip ~14, gate
  ~24.6, Ultra-Luxe ~19; clone Vulkan Strip ~13.4, Ultra-Luxe ~14.5, saloon ~23.6. Both devices are mostly
  game-thread-bound once the renderer uses Vulkan.
- A `[sys]` log line every 5 s: CPU clock (average and share at its cap), system and game CPU use, GPU / memory-bus
  clock and load where the kernel exposes them, temperatures, each averaged over the interval (`FNV_SYS_LOG=0` off).
  Check it before blaming code for an fps change: the R36S throttles under load.
- Pixel shaders run at half precision (mediump) except those that square an interpolated vector (normalize it, or
  dot it with itself), which overflow fp16 past ~256 units: the water "disc seam" and pale far water.
  `FNV_HIGHP_RULE=2` restores the broader 2026-12-20 rule (it also covered the common lit surface shaders: -3.5% on
  the H700 Strip), `FNV_HIGHP_FORCE=<hash>,...` forces single shaders (the logs print each flagged shader's hash).
- Known issues: an intermittent Havok island-sort race on cell changes (mitigated by the `FNV_HAVOK_STRIP` island
  filter, default on); occasional NPC ground bobbing; the R6025 abort with a full PC `FalloutPrefs.ini`; dashed lines
  across the sky at Novac (image space on); Skyrim's world map under Vulkan: pale, terrain under fog/sky colour, ~14x12 px
  black holes from the depth-of-field pass (GLES correct; not the depth elision or occlusion; to debug); Skyrim's
  Interior Lighting Fast darkens the loading-screen models while the player is in an interior (to fix later).
- Skyrim Interior Lighting (pal_d3d9.cpp lightcap_map, tes5_hooks.cpp intlight, port.ini `lighting=fast|full`, default
  fast): lighting pixel shaders with > 2 point lights get a 2-light twin from Skyrim - Shaders.bsa (constants and
  samplers renumbered by CTAB name), bound in interiors with Fast; Fast keeps each object's two most significant lights
  (`FNV_LC_SELECT`, default on; 0 = the first two of the game's list). `FNV_PS_LIGHTCAP=N` (diagnosis) uses the N-light
  variant everywhere; `FNV_LIGHT_LOG=1` logs switches.
- Skyrim Specular (Display entry 10, port.ini `specular=on|off`, default on): Off binds each lighting pixel shader with
  technique bit 0x400 to its twin without it (built lazily from the same map). Texture Size (entry 9, port.ini
  `texsize=`, default small = 32 MB) sets the streaming pool; the launcher no longer pins FNV_TEX_BUDGET_MB.
- gfx_d3dbc.cpp: a `rep` with a `defi` count becomes a literal `for` bound (the Mali blob unrolls it; Skyrim +15% in a
  lit interior). Skyrim GLES keeps pixel constants `highp` under mediump shaders, as Vulkan does (soft-particle depth
  terms overflowed fp16: Flames, dragon fire and other effect particles were invisible on GLES); `FNV_PC_HIGHP=0` off.

## Layout

| Path | What it is |
| --- | --- |
| `recomp/` | The recompiler and all port code (plain folder here). Port code is in `recomp/port/recomp/`. |
| `recomp/port/recomp/host_linux.cpp` | **The Linux host**: maps the exe at 0x00400000, guest memory from anonymous mmaps, imports go to the PAL, crash handler, Fallout.ini seeding, boot/memory/fps log, `FNV_BENCH`. |
| `recomp/tools/recomp_build_linux.py` | **Build**: `FNV_TARGET=armhf` (default), `aarch64` (shipping) or `i686`. `FNV_GFX=1` adds the SDL2/GLES front end (`host_linux_gfx.cpp`, `gfx_gles.cpp`, `gfx_d3dbc.cpp`), `FNV_PGO=generate\|use=<profdata>`, `FNV_CC=gcc`, `FNV_OPT`, `FNV_CFLAGS`, `FNV_LDFLAGS`, `FNV_LTO=1`, `FNV_ORDER`; `FNV_VARIANT=name` builds in `out/recomp/linux_<arch>_<name>/`. |
| `recomp/port/recomp/` | Port code: `host_linux*.cpp` (host, front end), `gfx_*` (GLES/Vulkan renderers, shader translator, texture streaming), `pal_*` (Win32/D3D9/DirectSound/DirectShow/XInput/Vorbis emulation), `fnv_hooks.cpp` + `fnv_hooks.txt` (hooks on game functions: light cap, menu options, occlusion, ...), `pal_start.cpp` (scripted starts, console lines). |
| `recomp/out/recomp/` | Generated, git-ignored: `recomp_NN.cpp` (64 shards of lifted C++, about 308 MB), `import_table.inc`, `com_tables.inc`, `d3d9_caps.inc`, builds. |
| `recomp/out/cache/` | Lifter caches (whole-.text disassembly). **If a lifter run dies, delete them**: an empty `.dis` is trusted and makes the next run crawl. |
| `fnv_decomp/` | Clone of the decompilation (names, `build/units.json`, `build/image_check.json`), not tracked. |
| `toolchains/`, `sysroot-aarch64*/`, `dl/`, `venv/`, `wineprefix/` | Downloaded tools / sysroots / caches, not tracked. `build.sh` fetches what it needs. |
| `setup/targets/<device>-<distro>.sh` | One profile per device/distribution pair (`T_*` variables; see `setup/targets/README.md`). The profile is copied to `fnv/target.conf` and read by the launcher on the device. |
| `scripts/` | `build_deploy.sh`, `remote_bench.sh`, `symprof.py`, `stack_profile.py`, `make_order.py`. `device/`: `play.sh` + `Fallout New Vegas.sh` (ports-menu launcher; Fallout 3's in `device/fo3/`, Skyrim's in `device/tes5/`) and test scripts (`devgfx.sh`, `gfxrun.sh`, `devbench.sh`, `devprof.sh`, `route.sh`, `sky.sh`, `census.sh`, ...). `tes5/patch_journal.py`: Skyrim's Display options. |
| `profiles/` | PGO profiles as text (`a64gfx.proftext` New Vegas, `fo3.proftext` Fallout 3, `tes5.proftext` Skyrim; paths written as `@ROOT@`), `<game>.glprograms.txt` / `<game>.vkpipelines.txt` for fnv, fo3 and tes5 (GLES program / Vulkan pipeline warm-up lists: shader hashes and pipeline state only; build.sh copies them as `glprograms.txt` / `vkpipelines.txt`; fnv 173 / 905 and fo3 212 / 1275 from a PC cell tour of the base game + all DLC and H700/R36S play records), link order files. |

The device folder (`fnv/`) holds `fnv_a64gfx` (the play build, stripped), `FalloutNV.exe`, the INIs, `play.sh`,
`textures.etc2pack`, `shadercache/`, `docs/` (the game's My Games folder: saves, `Fallout.ini`, `port.ini` with the
port's own options, `plugins.txt`), a bundled glibc runtime (`glibc/`, on distros without a new enough system glibc),
and `Data/` (esm/bsa archives, shrunk Textures/Textures2/Sound, `Shaders/`, `Sound/`, `Music/`, DLC). Not copied:
`Video/` (Bink is not supported).

## Fallout 3

The same recompiler and runtime build Fallout 3 (Steam GOTY, `Fallout3.exe` of 2021, Visual Studio 2019; no DRM
wrapper, sha256 c3f97c22... pinned in `build.sh`). Everything game-specific is selected by `FNV_GAME=fo3`
(`recomp/tools/game.py`): the hooks `recomp/port/recomp/fo3_hooks.cpp` + `fo3_hooks.txt`, the lifted output and caches
`recomp/out/recomp_fo3/` and `out/cache_fo3/`, and `-DFNV_GAME_FO3` for game-specific runtime code. New Vegas's lifted
output does not change with it. `build.sh` asks for the game first (`--game fnv|fo3`, env `FNV_BUILD_GAME`, or the
game folder passed tells it) and keeps the two apart: `game/fo3/`, `work/fo3/` (texture pack, streamed
`Fallout - Textures.bsa`; the sound archive is copied unchanged), `output/fo3/` + `output/Fallout 3.sh`, the device
binary `fo3_a64gfx`, launchers `scripts/device/fo3/`, starting settings `setup/targets/<target>.fo3.settings/`.
Fallout 3 builds at -O2 with PGO from `profiles/fo3.proftext` (2026-12-30: H700 GLES + clone Vulkan teleport sessions, base game + DLC; A/B on a CPU-bound save at 320x240, ABBA x2: H700 37.02 -> 39.41 fps +6.5%, clone 26.27 -> 29.38 +11.8%). Plugins: Fallout3 + the five DLC in the official
order. Fallout 3 notes: the exe is SSE2 (New Vegas is x87), ~13,400 lock-prefixed instructions, no decompilation
(functions come from relocations and calls).
Profile refreshed 2027-01-01 after the water work (the old one no longer matched 45 runtime functions, among them the
hottest, though an A/B of the two showed no fps difference: H700 43.48 vs 43.43, clone 36.54 vs 36.52); same sessions,
with Simple water + SSR and the simplified meshes. An IR profile's mismatches show as `function control flow change
detected (hash mismatch)` (-Wbackend-plugin), which the build's `-w` hides: compile without `-w` to count them.
- **Water** (Settings > Display > Water, port.ini `water=full|simple|fastest`, default simple; fo3_hooks.cpp
  `wateropt`): Simple answers `bUseWaterShader=0` (no reflection pass) and rewrites the water pixel shader
  (gfx_d3dbc.cpp `d3dbc_water_look`: flat colour from the sky constant, depth map read as a constant, alpha 0.8, the
  wave normals kept; `FNV_WATER_*` overrides for experiments). On Vulkan Simple also draws a quarter-resolution
  screen-space planar reflection (gfx_vk.cpp `ssr2_*`: at the first water draw the pass breaks, a compute scatter
  mirrors half-res scene points about the water height, a resolve fills 2-cell holes and fades the last 2.5% of the
  border; bound as the reflection map). Fastest = Simple without it. Full keeps the game's water, with its reflection
  pass skipped when the previous frames' occlusion queries around the water draws counted fewer than
  `FNV_WATER_QUERY` (64) pixels (needs precise queries). R36S clone, a river save: Full 17.3, Simple 27.2-28.3,
  Fastest 28.4-29.0. `TESWaterSystem::IsWaterNodeVisible` 0x007bd590 also tests the water against the occlusion map.
- **Simplified meshes**: build.sh makes `Fallout - Meshes.bsa` (and Skyrim's) again through `recomp/tools/nifdec`
  (meshoptimizer, dl/meshoptimizer 67a14bf4, built as work/meshopt/libmeshopt.so): unskinned NiTriShape/NiTriStrips
  data simplified to 1/4 within 1% of the mesh size, open edges locked, vertex cache + fetch order; strips become
  lists (BS 34). 749 -> 635 MB, triangles 10.1 M -> 5.9 M, ~15 s. Clone +3.3..4.7% (GPU-bound). `FNV_NO_DECIMATE=1`
  keeps the original. Skyrim (`FNV_NIFDEC_KEEP_STRIPS=1`: its few BS 34 strip files stay as they are): 1521 ->
  1268 MB; H700 GLES Save 47 19.2 -> 20.5 fps (+6.9%), RSS -25 MB.

## Skyrim

- 2027-01-01: the pose throttle (tes5_hooks.cpp `posethr`, hook 0x00bb1b70, job 23's per-graph pose generate) is on by
  default: a graph more than `FNV_POSE_NEAR` (1000) from the player whose root was off screen, or is past
  `FNV_POSE_FADE` (0.5) x the actor fade distance (the engine's test 0x00c6b680), gets the full generate at most
  `FNV_POSE_THROTTLE` (10) times a second; a cut frame swaps the gate's pose buffers back and returns (the cheap path
  wrote T-poses). R36S clone 13.08 / 13.05 -> 13.78 / 13.82 fps (+5.7%); H700 Helgen Keep (GPU-bound) neutral.
  `FNV_POSE_THROTTLE=0` off, `FNV_POSE_LOG=0/1/2`. New Vegas has the same idea as an opt-in prototype
  (fnv_hooks.cpp `posethr`, `FNV_POSE_THROTTLE=<Hz>`: no gain on the clone's Strip, off by default).

Skyrim 2011 (`TESV.exe` 1.9.32.0.8, Steam; SE/AE are a different game) builds with `FNV_GAME=tes5`: hooks
`recomp/port/recomp/tes5_hooks.cpp` + `tes5_hooks.txt`, `-DFNV_GAME_TES5`, outputs `recomp/out/recomp_tes5/`,
`game/tes5/`, `work/tes5/`, `output/skyrim/` + `output/Skyrim.sh`, binary `tes5_a64gfx`, launchers
`scripts/device/tes5/`. `build.sh` (game 3 / `--game tes5`) runs Steamless (sha256 pinned before and after),
builds -O2 with PGO from `profiles/tes5.proftext` (an RG35XX Pro GLES session and an R36S Vulkan session, merged), cuts `Skyrim - Textures.bsa` to its
small levels (`Skyrim - Textures_s.bsa`, the rest streams from the ETC2 pack), patches the Journal menu
(`scripts/tes5/patch_journal.py` -> `Data/Interface/quest_journal.swf`: the Display options) and copies
`profiles/tes5.glprograms.txt` as `glprograms.txt` (GLES program warm-up list, 2721) and `profiles/tes5.vkpipelines.txt`
as `vkpipelines.txt` (Vulkan pipeline warm-up list, 6162: shader hashes + pipeline state; the runtime skips records
whose shaders it cannot resolve) — the game's shader hashes from a cell tour, an every-item tour and play, no game
data. Per-target renderer for Skyrim: `T_GFX_API_TES5` (else `T_GFX_API`). Skyrim lifts fold
small displacements into guest loads/stores (`recomp/tools/recomp.py` ea_fold, `FNV_EA` in fnv_recomp.h; New Vegas's
output is unchanged; `FNV_EA_FOLD=0` off) and use inline atomics on aarch64; the HUD compass update runs every 2nd
frame (`FNV_COMPASS_EVERY`); the UI job can run on a helper thread (Display > Extra Worker Thread, port.ini `worker=`,
switched per job phase; `FNV_JOB_OFFLOAD=<mode>` overrides): no gain measured on the RG35XX Pro or the R36S, off by
default. The Journal patch adds Resolution, Interface Size, FPS Limit, FPS Counter, Draw Distance, Renderer and Extra
Worker Thread (IDs 1000-1006 in tes5_hooks.cpp `dispopt`; movies patched by older builds lack the newer entries, which
are then skipped; every build regenerates the movie). PGO profile writes
replace the file (they used to stack snapshots); the presets keep the stock 5x5 loaded cells. The native
DLC fix for the performance plugins: they were made against Skyrim.esm/Update.esm, so the merge (and each separate
ESP) put back the pre-DLC version of records a DLC changed: Hearthfire's house plot cells (BYOHHouse1-3Exterior) lost
their locations (XLCN) -- with Live Another Life Windstad Manor got built at Lakeview (Steam comments on Declutter:
Outdoor Decorative Plants) --, Dawnguard/Dragonborn cells too (Dimhollow, Redwater Den, Throat of the World...),
region lists, water heights, a Hearthfire basket's script. `scripts/tes5/forward_dlc.py <Data> <out.esp>
<plugins...>` writes Performance_DLC_Fix.esp at build time from the user's masters: for each record a later official
master also changes, that master's version with the plugin's own edits (fields changed against its master's version)
on top; FULL/RNAM/DESC never forwarded (masters localized, plugins not); DLC-own form IDs remapped to the patch's
master indexes. Master-flagged when an input is (the merge is), so it loads right after it. 116 records for the merge,
149 for the 24 separate ESPs. build.sh enables it after Merged_Performance.esp (`.dlc-fix-v1` for existing installs).
Fewer guards: `scripts/tes5/thin_guards.py --master <Data> <out.esp> mods/tes5/Merged_Performance.esp` writes
Fewer_Guards.esp at build time from the user's masters (town guards = placed actors in IsGuardFaction through templates /
leveled lists; kept: every guard a quest alias, dialogue condition, scene, package, form list or script names, the
DLC's included, jail/gate/commander/museum guards, then others up to 1/3 per enable-parent group, spread over the town
and day/night; the rest initially disabled with enable parent = player, opposite). It copies the cells and worlds its
actors sit in (from the merge), so it is master-flagged (with ONAM) and loads Merged -> Fewer_Guards -> DLC fix, and
forward_dlc.py gets it as a second input: as a plain .esp it loaded after the master-flagged DLC fix and put back the
pre-DLC version of 24 cells (Hearthfire, Dawnguard, Dragonborn edits). The DLC fix has no ACHR records, so it stays valid
when the user removes Fewer_Guards. build.sh enables it after Merged_Performance.esp (`.guards-v1` for existing installs).
473 guards, 89 named, 206 kept, 267 disabled. Not played through: arrests, civil-war garrison quests.
Fewer critter spawners: `scripts/tes5/thin_critters.py --master <Data> <out.esp> mods/tes5/Merged_Performance.esp` writes
Fewer_Critters.esp at build time (activators with the critterSpawn script, 1,818 placed in Skyrim.esm; left alone: an
enable parent (Hearthfire), own script values, named by a quest/scene/package/form list/script/linked ref, or changed by
a DLC/plugin; of the rest a third per worldspace/interior and spawner type kept, farthest first; 1,085 initially
disabled). Each loaded spawner runs a Papyrus wait loop; a disabled one loads no 3D and never starts it. Load order
Merged -> Fewer_Guards -> Fewer_Critters -> DLC fix (all master-flagged), forward_dlc.py gets all three (128 records).
RG35XX Pro: +12.3% / +10.4% fps at two spots with many spawners, -10..14 MB. In the game (PC): 100-135 of ~190-230
loaded spawners disabled near those spots, critters still present. `.critters-v1` for existing installs.
patch_journal.py runs main() only as a script now (thin_guards/thin_critters import bsa_file from it).
Live Another Life: never in the repo (license), but build.sh copies the user's own copy from their Data folder and
enables it last (`.lal-v1`). Its old crash was a test setup listing only LAL (its DLC masters then load without their
BSAs and their strings: the game's unchecked strings open at 0x46887d); with the normal list it reaches its start.
Skyrim navmesh search cap (tes5_hooks.cpp `pathcap`, hooks 0x60f010 / 0x60d670 / 0x6134e0 / 0x6c5810 / 0x616fb0):
repeat-only, defaults FNV_PATH_CAP=2048 open-list inserts, FNV_PATH_REPEAT_S=30; an actor's closest-point searches are
capped only within 30 s of one of its full searches that flooded; unidentified searchers are never capped. Measured
on an R36S clone (Save 32, a stuck world-encounter Thief): 17.6 -> 23.8 fps; normal saves: no searches capped.

Intro ride skip (issue #4): `scripts/tes5/skip_ride.py <Skyrim Data> <out Data>` (with `pexlib.py`, a full .pex
reader/writer, and `esplib.py`) writes `Skip_Intro_Ride.esp` + `Scripts/FNVSkipRideScript.pex` from the user's
Skyrim.esm on every build. The plugin files both carts in Helgen's exterior cell (0x982B persistent group: an override
in Tamriel's persistent cell 0xD74 leaves a ref with no cell and no 3D), places carts/horses/start markers around the
parked horse positions with the editor spacing, and points the horse packages at their parking markers; world/cell
records come from the last official master. Its start-game quest's script waits for MQ101 stage 15 and sets 20, 22,
25, 26, 30, 32, 35, 37, 40 (never 99: its stage-60 package wins; without 32, set by the ledge trigger on a real ride,
MQ101TorriLedgeScene stays in phase 0 holding Torri and Torolf, so MQ101AlduinAttackScene1 cannot start at stage 100:
Alduin circles, the headsman waits; a late console `setstage MQ101 32` does not take, such saves need a new game), and stops at once if stage 70 is done (old saves).
Listed right after the last .esm; Merged_Performance.esp is master-flagged, so it loads before every .esp anyway (the
skip plugin's world/cell records, from the last official master, win over the merge's: those differ only in
encoding). build.sh enables it once on existing installs (`.skip-ride-v1` marker). With Live Another Life the script
stops when MQ101 70 is set (LAL's "escaped Helgen" start), skips the ride after LAL's vanilla start (it sets MQ101 10),
and polls every 2 s instead of 0.1 s while MQ101 is not running (LAL's other starts).
(LAL + skip paths not tested in the game: automated LAL character creation failed on the PC; plain new game and an
existing save are tested.) Papyrus starts the script 70-90 s late on the handhelds, so the ride's dialogue
plays in the parked cart first. Tested new games to character creation: PC, RG35XX Pro, R36S clone. MoveTo of hitched
carts and alias overrides to new carts (stops at the main menu) were dead ends.

Android app (Skyrim only) lives in the private tree and is not part of this repository yet.

By hand: as below with `FNV_GAME=fo3` exported and `--exe $P/game/fo3/Fallout3.exe`; outputs under `out/recomp_fo3/`.

## Device profiles

`setup/targets/` has one profile per device/distribution pair. Two things are handled there rather than in code:

- **glibc**: the binary is built against glibc 2.42. On distros with an older system glibc, `setup/fetch_glibc.sh`
  stages a bundled runtime into `fnv/glibc/` and the profile links the binary against it (a `$ORIGIN/glibc` RUNPATH,
  `-static-libstdc++` for exFAT cards). `play.sh` runs the game through the bundled loader with the bundle first in
  `LD_LIBRARY_PATH`, because system libraries would otherwise pull the old `libpthread` against the new libc.
- **Ports folder**: the install prefers `/roms2/ports` when a second SD card is inserted and falls back to
  `/roms/ports` (always present). The front end is stopped around the run and restarted afterwards; the game runs in
  a separate systemd unit so it survives the front end being stopped.

## Building by hand

`build.sh` does all of this. To reproduce its steps manually (e.g. for a debug build):

```sh
P=<repo>; cd $P/recomp; export FNV_DECOMP=$P/fnv_decomp
$P/venv/bin/python -B tools/recomp.py --exe $P/game/FalloutNV.exe --shards 64     # 65-90 s cold, 8 workers
# (FNV_LIFT_JOBS, default FNV_JOBS, else the CPU count limited by free memory; output identical to FNV_LIFT_JOBS=1:
#  lifted in parallel rounds, then put back in the serial order, which the x87 pass depends on)
$P/venv/bin/python -B tools/gen_import_table.py --exe $P/game/FalloutNV.exe
$P/venv/bin/python -B tools/gen_com_tables.py                                     # Wine headers
# d3d9_caps.inc: i686-w64-mingw32-g++ -O1 -static tools/d3d9_caps_dump.cpp -ld3d9, run under Wine > out/recomp/d3d9_caps.inc
python3 -B tools/recomp_build_linux.py                 # armhf, ~70-80 s on 16 threads
FNV_TARGET=i686 python3 -B tools/recomp_build_linux.py # x86 debug/bench build
# the shipping build (aarch64 + PGO + graphics), installed as fnv_a64gfx:
FNV_JOBS=8 FNV_TARGET=aarch64 FNV_GFX=1 \
  FNV_PGO=use=$PWD/out/recomp/merged_a64pgo.profdata FNV_VARIANT=a64gfx \
  systemd-run --user --scope -q -p MemoryMax=12G -p MemorySwapMax=0 python3 tools/recomp_build_linux.py
llvm-objcopy --strip-debug out/recomp/linux_aarch64_a64gfx/fnv_linux /tmp/fnv && rsync -t --no-perms /tmp/fnv <device>:/path/to/fnv/fnv_a64gfx
```

Run on the device: `play.sh` (what the ports menu runs), or `devgfx.sh <tag> ./fnv_a64gfx "<screenshot seconds>"
[ENV=..]` for tests. Headless: `./fnv_<variant> --exe <dir>/FalloutNV.exe --docs <dir>/docs --log /tmp/x.log` with
`FNV_HEADLESS=1`.

Host environment variables:

- `FNV_START=quick|house|strip|at:<ref>[,x,y,z[,a]]|load:<save>`: scripted starts (empty: plain main menu).
  `quick` skips the opening by console, so its saves get the character-creation name menu when leaving Goodsprings.
- `FNV_CONSOLE="line;line"`: console lines on arrival (e.g. `tgm`, `fov 50`). `FNV_ROUTE="secs:line;..."`: timed
  console lines after arrival. `FNV_SAVE=<name>[,s]`. `FNV_INPUT_SCRIPT="ms:p<hex>,..."`: pad/key steps.
- `FNV_INI="key:Section=value;..."` (the graphics preset sets it), `FNV_INI_EXTRA` (on top; last entry wins),
  `FNV_GFX_PRESET=none`.
- Graphics: `FNV_HEADLESS=1`, `FNV_IMAGESPACE=on|menus|off`, `FNV_MAX_LIGHTS` (interior light cap), `FNV_OCCLUSION=0`,
  `FNV_FPS=0` (overlay), `FNV_FPS_CAP=<n>` (0 = uncapped; overrides the menu), `FNV_SHADER_CACHE`, `FNV_SHADER_ASYNC`,
  `FNV_GFX_DEBUG` bits, `FNV_GFX_SNAP`.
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
  without ASLR). Anything the game reads through a pointer (decoded audio, COM objects, vorbis_info) must come from
  `low_alloc`/`low_calloc`, not plain malloc/mmap.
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
- The lifter honours the x87 control word: `fldcw` stores a per-thread value, `frndint`/`fist`/`fistp` round with its
  RC bits. Ignoring it made the CRT's `floor()` round to nearest, which picked the wrong navmesh cell and piled NPCs
  up at the Freeside/Strip gate.

## Tests and benchmarks

Every kind of test used so far, how to run it, and how to read it.

**Hygiene:** one game at a time (device runs take `flock /tmp/devbench.lock` and stop the front end, restarting it
afterwards). Prefer A/B with **one binary and an env switch** (same code layout). Noise: headless porch runs agree
within ~0.3%; graphics runs ~1-3% (repeat anything under 3%); memory samples swing ~50 MB (compare series, not points).

### Saves and scenes

No saves are in this repository (they are game data). Saves go in `fnv/docs/My Games/FalloutNV/Saves/` on the
device; `FNV_START=load:<name>` loads `Saves/<name>.fos`.

Starts that need no save:

| Name | What |
| --- | --- |
| `FNV_START=quick` | scripted new game, out to Doc Mitchell's porch (opening skipped by console) |
| `house`, `strip`, `at:<ref>[,x,y,z[,angle]]` | Doc's interior, Lucky 38 plaza, any persistent ref |

Saves the scripts can make themselves (`FNV_SAVE=<name>[,seconds]` saves once a scripted start has been there that
long):

| Save | Make it with | Used for |
| --- | --- | --- |
| `porch.fos` | `END=130 sh gfxrun.sh mksave FNV_START=quick FNV_SAVE=porch,45` | `gfxrun.sh` default |

Saves you must make by playing (copy them to the name given):

| Save | What it must show | Used for |
| --- | --- | --- |
| `sky.fos` | outdoors, camera pointing straight up at the sky (no geometry in view) | `sky.sh`: frame cost without rendering |
| `route.fos` | anywhere in the Mojave **past character creation** (a `quick`-start save gets the name menu on leaving Goodsprings and stalls the run); or pass `SAVE=<name>` | `route.sh`: travel route, open-world fps/memory |
| optional, any name | e.g. facing a wall with a gun drawn (GPU-bound), the Prospector Saloon (many lights), a close-up of an NPC's face | one-off measurements: `sh devgfx.sh <tag> ./fnv_a64gfx <end_s> FNV_START=load:<name>` |

### CPU (game thread)

- **Headless porch bench**: `scripts/build_deploy.sh <variant> --bench` or on the device
  `sh devbench.sh <tag> ./fnv_<variant> [ENV=..]`: quick start, `FNV_BENCH=60`, prints the `[bench]` line (fps,
  swap; swap > 0 means two runs overlapped). aarch64 + graphics builds: add `FNV_HEADLESS=1`.
  **devbench draws nothing on the GPU** (it stops the compositor and sets no Wayland display): CPU-side numbers only.
  For GPU-side A/Bs (shaders, blending, precision) use `devgfx.sh <tag> ./bin "300" FNV_BENCH=60 ...`: the game
  exits after its `[bench]` line.
- **i686 bench**: `scripts/remote_bench.sh <variant> [runs]` builds static i686 and runs it on another machine
  (full clock hits the game's ~100 fps limiter: use a capped-clock number).
- **Profiles**: `devprof.sh <tag> ./bin` (perf stat counters for 20 s + perf record 40 s on the porch),
  `scripts/symprof.py` to symbolize; `FNV_STACK_PROFILE` + `scripts/stack_profile.py` (main-thread phases from guest
  stacks); frame-pointer i686 build (`FNV_VARIANT=fp`, `perf record -g`) for inclusive call graphs.
- **Per-thread profile from a save**: `sky.sh <tag> 140` loads `sky.fos` and records every thread; aggregate
  `/tmp/perf_<tag>.txt` per tid and name `f_XXXXXXXX` from `fnv_decomp/build/units.json`.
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
  `FNV_CONSOLE="tgm;fov 50"`.
- **Renderer diagnostics** (read the `[gfx] renderer:` split: idle / present+swap / packets): `FNV_GFX_DEBUG` bits 32
  (rasterizer discard), 64 (no draw calls), 128 (trivial pixel shader), 256 (1-pixel scissor), 512/1024 (trace frame,
  per-op GPU time), 2048 (occlusion query per draw); `FNV_GFX_EXP` 1/2 (freeze constants/textures: upper bounds);
  `FNV_GFX_SLOW`, `FNV_GFX_FINISH`; `[gfx] per frame:` attribute/constant counts. Game side: `FNV_PASS_LOG=<frame>`
  (passes per geometry, builder inputs), `FNV_LIGHT_DUMP=1`, `FNV_OCC_LOG=1` / `FNV_OCC_DUMP=<frame>`.
- **Stock game under Wine** (`tools/winprobe`) to check whether a visual bug is ours.

### Memory

- **Travel route**: `route.sh`: 12 map markers, god mode, `/tmp/mem_<tag>.txt` every 10 s.
- **Memory census**: `census.sh` splits RSS/swap by address range (guest exe, binary, glibc heap, guest arena,
  BMEM fixed area, libraries, anon) every 20 s during a run, and dumps Mali `mem_allocs` every 3rd sample.
  GC trigger A/B: `FNV_MEM_GC_MB=100000` disables it; `[mem] gc` lines log each trigger.
- **Static scene**: `gfxrun.sh` from `route.fos`; the last `[boot] stage` line has RSS/swap/draws/prims.
- **Inspecting a running game (read-only)**: `/proc/<pid>/status` (VmRSS, RssAnon, RssFile, VmSwap), `memmap.sh`
  or `/proc/<pid>/smaps` grouped by mapping (guest arena = big `[anon]` at 0x40000000.., host heap = `[heap]`),
  `free -m`, `/proc/pressure/memory` (full avg10 = time all tasks stalled on memory),
  `/sys/kernel/debug/mali0/gpu_memory` (driver pages per context; unswappable, counted as RssFile) and
  `ctx/<pid>_<n>/mem_allocs`; logs: `[boot] stage` (rss, swap, brk, arena), `[mem]` (PAL pools: textures, buffers,
  vorbis, sound), `[gfx] memory` (GL objects).

### Functional tests

- **New game through the menus**: `FNV_START=` (empty) + `FNV_INPUT_SCRIPT=50000:p0002,2000:p1000,3000:p1000` (Down,
  A on New, A on the overwrite-autosave prompt); screenshots every ~15 s. Checks the opening (title theme stops,
  narration and Doc Mitchell's voice), overwrites the device's autosave.
- **Firing**: `FNV_START=load:firetest` + `FNV_INPUT_SCRIPT=70000:pff000000,1500:pff000000,...` (pad word = buttons |
  LT << 16 | RT << 24); `FNV_HOOK_LOG=1` logs task-manager inline runs; `FNV_OBJ_DUMP=<frame>` for stuck smoke.
- **Pip-Boy / menus**: pad steps `p2000` (B, Pip-Boy), `p0010` (Start); `FNV_MENU_LOG=1`. With a controller the game
  ignores the keyboard (`FNV_PAD=0` to use keys).
- **Audio**: `[audio]` every 5 s (L/R peaks, underruns, queue), `[music] play/stop`, `[vorbis]` first stream;
  peaks that stay flat while dialogue should play = something is missing.
- **Shader translation**: build `gfx_d3dbc.cpp` with a small main over the unpacked shader package and run
  `glslangValidator` on every output (all 1003 of package 013 pass).

## Status

Done:

1. Toolchain, Steamless unpack, lift, Linux host, armhf + i686 builds, data on the device.
2. Headless milestone: main menu at ~23 s, Goodsprings porch at ~52-58 s, RSS about 300-380 MB; draw calls dropped
   (no renderer yet).
3. CPU optimization (headless porch 11.6 -> 29.4 fps): flags no longer cross call/ret, callee-saved registers kept,
   x87 state in locals with static depth tracking, leaf inliner, direct import calls, Thumb-2, stack slot promotion,
   tasklets + 3 parallel task workers, queue-walk skip, aarch64 + PGO.
4. Graphics bring-up: SDL2/GLES front end, run-time D3D9 bytecode -> GLSL ES 3.00 translation (all 1003 shaders in
   `shaderpackage013.sdp` translate and pass `glslangValidator`), ETC2 texture pack, program binary cache + async
   programs, controller (SDL game controller -> XInput pad 0), DirectSound mixer, music via libmpg123, voices via
   libvorbisfile.
5. Vulkan backend behind the same packet interface (SPIR-V cached on disk), default where the Mali blob's ICD exists.
6. Occlusion culling from a HiZ depth map (`FNV_OCCLUSION`), interior light cap (Settings > Display: Fast/Full),
   Draw Distance option (Full/Far/Medium/Near/Very Near), FPS cap/counter, Image Space and Resolution options.
7. Texture streaming with mip chains and a fixed pool budget; memory-reclaim GC trigger (wall-clock gated, proactive
   soft floor at 650 MB rss+swap); Vulkan suballocator menu-churn ratchet fix (`FNV_VK_ALLOC` bits 7+8).
8. Parallel culling (`FNV_PCULL=3`, default), native math leaves (`FNV_FASTMATH`), radius-tiered small-object cull
   (`FNV_SMALL_DIST`, default 3500), Strip Draw Distance option, async Vulkan shader compilation, the
   NavMeshObstacleManager shape-AABB cache (`FNV_OBS_AABB_CACHE=1` in play.sh; entries dropped when Havok frees the
   shape, fingerprint-checked; +8% CPU-side where the obstacle manager is busy), working occlusion queries (sun glare),
   half-precision shaders except the squaring ones (+3.5% on the H700 Strip), Vulkan pipeline list + warm-up (below).
9. Public build: Steam and GOG exes (GOG is copied directly, no Steamless), bundled glibc runtime for distros
   without a new enough system glibc, `update.sh`/`update.bat` for updating a clone or zip install (choices saved in
   `.fnv-update.conf`), `build.bat`/`update.bat` pick an Ubuntu/Debian WSL distribution by name
   (`setup/wsl_distro.bat`, `FNV_WSL_DISTRO` overrides); their `wsl.sh` calls go through `setup/wsl_run.bat`, which
   retries up to 3 times when WSL fails before `wsl.sh` started (no `FNV_WSL_MARK` marker; WSL_E_DISTRO_NOT_FOUND
   race, issue #2).

**Vulkan pipeline list and warm-up** (after FNV-nx's shipped pipeline list; `gfx_vk.cpp`): every pipeline a session
creates is appended to `<cache>/pipelines.txt` (`vkshaders/` by default) as a text record naming the shaders by the
game's own bytecode hash plus the render state, so records stay valid when our shader translation changes. At start a
low-priority worker builds the listed pipelines during the menu and loading screens and destroys them again, which
fills the driver's pipeline cache: a first use then costs ~0.3 ms instead of a ~70 ms compile, and nothing is kept in
memory (`FNV_VK_PREWARM`: 2 default, 1 keeps them, ~0.16 MB each, 0 off). `vkpipelines.txt` next to the game (or
`FNV_VK_PIPELIST=a,b`) adds lists recorded elsewhere. `FNV_VK_PIPE_ASYNC=1` builds an unlisted pipeline on the worker
and skips its draws meanwhile (no stall, the object is missing for a few frames). H700: combat save without a
pipeline cache, 75 pipelines 5.4 s on the renderer -> 21 ms with the list (warm-up done at 13 s, in the menu); porch
after a shader change (old cache), 114 pipelines 4.8 s -> 55 ms. `FNV_VK_VARY_MEDIUMP=1` (16-bit vertex outputs for
half-precision pixel shaders) measured no difference on the Strip and stays off.

**"Compiling shaders" screen and pipeline store** (`gfx_vk.cpp`, `gfx_gles.cpp`; `FNV_PRECOMPILE`, default 1): before
the renderer reads its first packet, both renderers compile what `vkpipelines.txt` / `glprograms.txt` name and is not
done yet, on every core but one, under a full-screen count and ETA; B or Escape skips (the rest goes to the menu-time
warm-up). Nothing is drawn under 0.5 s. Done records go to `vkshaders/precompiled.txt` under the driver's
pipeline-cache UUID + version (a driver update compiles again). Vulkan keeps the driver-cache data per shader pair in
an append-only `vkshaders/p_<stamp>.pack` + `.idx` (`FNV_VK_PIPESTORE`, default 1) instead of one shared
`pipelines.bin` held in memory; Skyrim's lighting shaders follow the drawn set (pal_d3d9.cpp, the rules of `ps_bind_id()`): for the current
Interior Lighting / Specular settings, `pal_ps_variants()` maps a record's lighting shader (the game's, or a variant
recorded under other settings) to the shaders drawn in its place, `pal_ps_variant_unused()` marks those never drawn
(their records are left out), `pal_lightcap_twin()` gives a variant's bytecode. A change in the Display menu emits
`OP_SHADER_SETTINGS`; after the next Present the host (`host_linux_gfx.cpp`) reloads the renderer's lists and runs
the screen again for what is new (`vk_settings_recompile` / `gles_settings_recompile`; the shader-file scan
`shsrc_start` can run again). PC, Vulkan: defaults 6528 pipelines, Fast + Specular Off 6218; Off -> On mid-session:
3394 more. `FNV_TEST_SPECULAR_FLIP=<s>` flips Specular once at s seconds (tests). Cold
compile, Skyrim: RG35XX Pro 241 s (Vulkan), R36S clone 499 s (Vulkan) / 688 s (GLES).

**Skyrim runtime fixes from the private tree (2026-12-31 sync):** IOManager try-insert (0x00af8870) writes the old
task state back with a CAS (`recomp/tools/recomp.py` TES5_AFTER 0xaf894c: a finished IO task put back to "running"
hung the game); Havok frame time 0x00d0db50 simulates the whole frame in up to `FNV_HAVOK_STEPS` (8) steps instead
of 3 steps and a debt; no actor/animation throttling while a cart is loaded (tether 0x00581690); native 0x00458550,
0x004c1570, 0x0064bbc0 and the spline helpers 0x00e06850 / 0x00e069d0 (bit-exact, `*_CHECK=1` compares with the
lifted code, `FNV_FAST_*=0` / `FNV_SPLINE_NATIVE=0` turn them off); XAudio2 mixes source voices in runs per buffer
(bit-identical; `FNV_XAUDIO_REF=1` the old path).

**GLES program list and warm-up** (the same idea for GL, `gfx_gles.cpp`): each linked program is appended to
`<shadercache>/programs.txt` (`G1 <vs sha> <ps sha> <flags>`: alpha test, occlusion count, blend drop). At start the
listed programs whose binaries are not cached are linked on the async shader context, behind the draws' own programs,
and deleted again (only the binary cache is wanted). `FNV_SHADER_PREWARM=0` turns it off. H700, porch quick start,
empty cache: blob 72 programs compiled around arrival (11.9 s) -> with the list 71 linked before the main menu, 71
loaded from cache in play; Panfrost (Mesa 26.2) compiles ~5x faster (72 in 2.2 s) and the list links them within ~1 s.

**Panfrost (`gpudriver panfrost` + reboot, 2026-12-22):** GLES 15.1 fps at the porch (blob 22.3). PanVK needs
`PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1` on the G31 (Bifrost v7) and offers Vulkan 1.0; without it the game now falls
back to GLES (it used to abort on the unchecked device list). PanVK: 13.6 fps, 104 pipelines in 2.8 s cold; Mesa's own
disk shader cache then makes rebuilds ~1 ms each, so the pipeline list matters mostly on the blob. Dynamic state on
PanVK: 114 -> 95 pipelines. The overlay shows no GPU % there: the 7.2 kernel's devfreq has no `load` file and the
blob's debugfs counters do not exist; the probe runs once at start and then stops (no cost).

Where the main thread's time goes (device, porch): ~31% render submission
(`BSShaderAccumulator_FinishAccumulating*` -> `RenderBatches` / `UpdateVisibility` -> `DrawGeometryPass`), 13.2%
culling (`BSShaderUtil_AccumulateScene` -> `BSCullingProcess_Process` -> `NiNode_OnVisible`), 6.5% actor animation
scenegraph, 6.5% `IOManager::UpdateQueue` -> model loader post-processing, 5.7% particles, 5.6% player update,
3.1% `PackedTaskQueueProcessor`. The port's own D3D9 layer is only ~2-4 ms of a frame; the cost is Gamebryo's own
per-object / per-draw work. Open exteriors are GPU-bound (Mali-G31, 2 cores); light-heavy interiors are
renderer-thread-bound (~45 us per draw in the driver).

## Planned

- **Single-pass lighting shader** for `BSShaderPPLightingProperty` (replace the SM2 pass chain with one GLSL pass,
  up to ~8 lights): the biggest interior lever. Hook point: `GetRenderPasses_2x` (0x00bdf790), already used by the
  light cap.
- **More draws removed**: draw count drives every stage (~13 us of game-thread CPU and ~35-45 us of renderer-thread
  time per draw). A precombine generator exists in the development tree: the 1:1 mode (only never-fading models
  merged) gives +1-2% / +2.5-7% on the Strip; merging fading objects too ("grouped", by fade bucket) ended with
  nearly one tile per object (0-7% fewer draws) and was dropped. An idea not started: 2D impostors (baked cards from
  one atlas, batched into one draw per cell) for static Strip objects past the Strip Low distance, which would keep
  the skyline that Strip Low drops; a placeholder-card test would show the ceiling first.
- **Cheaper per-draw renderer work**: on the Strip the renderer thread is the limit, and our own GLES/Vulkan
  backend is ~25% of it (the Mali blob ~63%). Profile it (`perf` on the renderer thread) and trim per-draw work:
  pipeline-key lookups, descriptor and constant uploads. Game-thread submission is flat (no lifted function above
  ~5%): single native rewrites give ~1% each.
- **Extended dynamic state tried** (`FNV_VK_EDS=1`, off): cull, depth, stencil, depth-bias enable and topology class
  set per draw. H700 Strip: 156 -> 118 pipelines, but Mali compiles each one slower (cold total 10.1 vs 9.9 s) and
  fps is equal, so no gain while the warm-up already moves compiles to the menu. A
  **shipped pipeline list** (`vkpipelines.txt`, recorded on a tour) would remove the first-session compile stalls
  for new installs; it names game shader hashes, as Skyrim's shipped GLES list (`profiles/tes5.glprograms.txt`) does.
- **Compressed sound buffers** (the Xbox 360 keeps its sounds as XMA in memory): the game's DirectSound buffers are
  PCM, 11-26 MB resident; storing them compressed (e.g. 4:1 ADPCM) and decoding in the mixer would free ~8-20 MB.
- **Dynamic resolution**: scale the 3D view between e.g. 360p and 480x360 by GPU time (HUD stays native). Best
  quality/fps trade for a GPU-bound device.
- Registration decision precompute and water visibility scan (AI/obstacle thread) need RE proof first.
- **`FNV_BLEND_DROP=1`** (off): blended draws skip fragments whose source term is exactly 0 (after NVForever). Not
  measured on the GPU yet; expect little on Mali (the drop is at the end of the shader, tile-memory blending).
- **Thermal auto-adjustment**: temporary FPS cap / cheaper world resolution while throttling, recovering after a cool
  period, without rewriting saved settings. Blocked on runtime world-resolution resize of the stand-in (Resolution
  is restart-only today).
- Parked: compute offload of culling/particles/animation (traversal/ordering bound; already tasklet-parallel),
  submission threading (single D3D9 device state, batch groups = 1), ASTC re-encoding (quality-per-byte only).

## Related projects

- [pedroh77/MacBeth](https://github.com/pedroh77/MacBeth): x86 PC-exe recomp (Ghidra P-code -> C) of FO3, FNV,
  Oblivion, Skyrim LE for macOS arm64, D3D9 -> Metal via mtld3d. Has precomputed symbol maps (`symbols/fnv-steam/`),
  flag liveness between calls (`flaglive.py`), x87 as double. No threading/MT-render work, no perf numbers.
- [thetheoryofR/Fallout-NV-MacOS](https://github.com/thetheoryofR/Fallout-NV-MacOS): a separate static recomp to
  Apple Silicon (Ghidra P-code -> C, Unicorn fallback, D3D9 -> Metal with SM1-3 shaders translated to MSL at run
  time). Ideas worth borrowing: the 64-bit host model (a reserved 4 GB guest region, 32-bit offsets), x87 TOP tracked
  statically per push/pop, `difftest.py` (run each function natively and under Unicorn from the same random state and
  compare).
- **NVForever / New Vitas / newvegas-smart-pro**: clean-room Rust reimplementations of the engine (Bevy/wgpu; Vita
  port on vitaGL/GXM). Borrowed: radius-tiered clutter cull, ABBA benchmark ordering, texture upload time budget,
  the blended-fragment drop (`FNV_BLEND_DROP`, unmeasured). Not applicable: generated distant LOD, physics
  interpolation, FSR/DLSS (no Mali G31 support), drawing terrain layers only where they paint (the original game
  draws each land quadrant in one pass with all its layers, `BSSM_LAND1O`..`LAND7O`).

- [CypherNoodle/FNV-nx](https://github.com/CypherNoodle/FNV-nx): a recompilation of the Xbox 360 build (PowerPC) for
  the Switch (GPL-3.0: ideas only, no code). Borrowed: the pipeline list warm-up. Confirmed by our own data: render
  transitions already never break passes here (`0 broken for texture layouts`); their finding that about half the
  game-code samples wait on memory applies even more to our in-order Cortex-A53/A35 cores (prefer changes that cut
  loads and cache misses over instruction count).

## Rules

- Never modify the Steam or GOG install. Work on copies.
- Never commit anything derived from the game: the exe, data, lifted C++ (`recomp/out/`), shaders, caps dumps.
  `.gitignore` enforces this. Never publish or share game files.
- Build on a PC with enough RAM (one heavy job at a time; `build.sh` limits jobs by memory). Benchmark on the
  device, never on the build PC: its numbers are unreliable while it is in use.

Launchers and vm.swappiness (2026-12-29): all three play.sh set swappiness 60 while the game runs and put the old value
back when the launcher ends (EXIT trap; after a TERM once the game has ended); `FNV_SWAPPINESS=<n>` picks the value,
`off` leaves it alone. Old launchers wrote 0 and never restored it: with zram the kernel then never swaps the game and
drops its code pages instead (R36S clone: 0.2 fps after three teleports). Clone A/B 25/60/100: all without stalls,
differences inside the run-order (thermal) effect. Skyrim's play.sh no longer sets iShaderPackageMemoryCap:Display=81920
(PS3 value, 10-20 MB less memory): with it, some ground (Riverwood's road) drew flat and untextured.
