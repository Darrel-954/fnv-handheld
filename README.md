# Fallout: New Vegas, Fallout 3 and Skyrim on ARM Linux handhelds (RG35XX Pro / H700 and R36S clones)

**This port was vibecoded: it was written with AI assistance, mainly by Claude (Anthropic), with some secondary work
by Qwen 4 A3B.**

A native port of three Bethesda games to ARM Linux handhelds running ROCKNIX, ArkOS, ZyperOS or andr36oid's dArkOS
session:

- **Fallout: New Vegas** (Steam or GOG), the most complete and most tested of the three;
- **Fallout 3** (Steam Game of the Year Edition);
- **The Elder Scrolls V: Skyrim** (the 2011 edition with its three DLC, not Special Edition), the newest and most
  experimental.

It runs as a **static recompilation**: your copy of the game's exe (`FalloutNV.exe`, `Fallout3.exe` or `TESV.exe`) is
translated to C++ on your PC and compiled for the handheld. Windows, Direct3D 9, DirectSound and the rest are replaced
by a small platform layer (SDL2, OpenGL ES 3 or Vulkan, the system's audio). It uses no emulator and no Wine on the
device. All three games share the same build script, runtime and launcher.

**This repository contains no part of any game.** You need your own copy. A script turns it into a folder you copy to
the SD card. Everything it generates stays on your machine.

| | |
| --- | --- |
| Tested devices | Anbernic RG35XX Pro (Allwinner H700, Mali-G31, 1 GB RAM) on ROCKNIX with its 64-bit userland; R36S-style clones (Rockchip RK3326, Mali-G31 MP2, 1 GB RAM) on ArkOS/dArkOS, ZyperOS and andr36oid's dArkOS session (see **R36S clones**) |
| Graphics driver (RG35XX Pro) | Mali blob (full speed, needs a custom ROCKNIX build, see "Graphics driver" below) or Mesa Panfrost (stock ROCKNIX, same binary, roughly half the frame rate) |
| Frame rate, New Vegas | RG35XX Pro (Mali blob): about 25 fps outdoors (Goodsprings), ~24 in busy interiors (Prospector Saloon), ~15 on the Strip, world at 480x360. ZyperOS on an R36S (GLES): ~15-16 fps in the open world (reported in issue #2) |
| Frame rate, Fallout 3 | RG35XX Pro: about 21-23 fps (Megaton, the Capital Wasteland); R36S clone (Vulkan): about 28 fps at a river with the default Water setting (Simple; 17 with Full) |
| Frame rate, Skyrim | RG35XX Pro: about 17-30 fps; R36S clone (Vulkan): 18-21 fps; world at 320x240 |
| Content | Base game and all DLC of each (New Vegas: Dead Money, Honest Hearts, Old World Blues, Lonesome Road, Gun Runners' Arsenal, Courier's Stash; Fallout 3: Operation: Anchorage, The Pitt, Broken Steel, Point Lookout, Mothership Zeta; Skyrim: Dawnguard, Hearthfire, Dragonborn), sound, voices, music, radio, controller with rumble |
| Missing | Video playback (Bink videos are skipped). Mods are untested (plugins only, no script extenders). |

## Installing: three steps

The port is installed like other PortMaster-style ports, except that you build its files yourself from your own copy
of the game. Nothing is downloaded to or installed on the device automatically.

Each game takes about 9-11 GB on the games partition. Other H700 devices (RG35XX Plus/H/SP/2024, RG40XX, RG CubeXX,
RG34XX) should work like the RG35XX Pro, but only the Pro has been tested.

1. **Build on your PC.** Run `./build.sh` (Linux) or `build.bat` (Windows, see [WINDOWS.md](WINDOWS.md)). It asks
   which game (Fallout: New Vegas, Fallout 3 or Skyrim), which device and distribution you have, then where your copy
   of the game is installed, and writes the finished files to `output/`.
2. **Copy to the SD card yourself.** Put the game's `.sh` file and folder from `output/` into the `roms/ports` folder of
   the device's games partition (or let `build.sh --deploy` copy them over ssh):

   | Game | Ports entry | Game folder |
   | --- | --- | --- |
   | Fallout: New Vegas | `Fallout New Vegas.sh` | `fnv/` |
   | Fallout 3 | `Fallout 3.sh` | `fo3/` |
   | Skyrim | `Skyrim.sh` | `skyrim/` |

3. **Play.** Start the game from the Ports menu.

Build each game you want separately; their files sit side by side in `output/` and in `roms/ports`.

Why the PC does the work: the game's x86 code has to be recompiled for ARM, which needs a compiler and several GB of
RAM. The recompiled binary is a translation of Bethesda's code, so it cannot be shared: everyone builds their own.

## 1. Build on your PC

### Requirements

- An x86-64 PC with **Linux**, or **Windows 10/11 with WSL** (all Windows steps are in [WINDOWS.md](WINDOWS.md)).
- **16 GB RAM** recommended (8 GB works, slower: the script runs one compile job per ~1.5 GB). ~25 GB free disk per
  game.
- Your copy of the game, installed and unmodified. The script checks the exe's hash before doing anything and stops
  on any other exe (except New Vegas, where it warns and goes on): the port's fixes are at that exact build's
  addresses.
  - **Fallout: New Vegas** from **Steam** or **GOG**, version 1.4.0.525. Steam copies are unpacked with Steamless; the
    GOG exe ships already unpacked and is used directly.
  - **Fallout 3 Game of the Year Edition from Steam** (the current `Fallout3.exe`, from 2021). It has no Steam DRM
    wrapper, so Steamless is not used. Older patches and GOG are not supported.
  - **Skyrim from Steam, the 2011 edition** (`TESV.exe` 1.9.32.0.8, the final patch; Legendary Edition is the same
    files) with Dawnguard, Hearthfire and Dragonborn. **Special Edition and Anniversary Edition do not work** (a
    different, 64-bit DirectX 11 game). Steamless removes the Steam DRM wrapper.

  If the hash does not match, verify the game files (in Steam: right-click the game > Properties > Installed Files >
  Verify integrity). All DLC you own are included automatically.
- Linux packages:
  - Arch: `clang lld llvm python git curl unzip xz wine zlib mingw-w64-crt`
  - Debian/Ubuntu: `clang lld llvm python3 python3-venv git curl unzip xz-utils wine zlib1g-dev gcc-mingw-w64-i686`
  - Fedora: `clang lld llvm python3 git curl unzip xz wine zlib-devel mingw32-crt`
- clang with C++17: tested with clang 18 (Ubuntu 24.04) and clang 23.
- **Wine with Wine Mono**, to run Steamless (a Windows .NET tool; New Vegas from Steam and Skyrim). A fresh Wine prefix
  asks to install Wine Mono the first time: accept. On Arch, the `wine-mono` package installs it system-wide.

The script downloads the rest into git-ignored folders: the Arm GNU toolchain 15.2,
[Steamless](https://github.com/atom0s/Steamless) 3.1.0.5, [fnv_decomp](https://github.com/momusdigital/fnv_decomp)
(New Vegas's function names), [etcpak](https://github.com/wolfpld/etcpak), Python's `capstone`, Debian's arm64
SDL2/EGL/GLES packages (for linking only; the device uses its own), the Khronos Vulkan headers, and Debian's arm64
glslang and SPIRV-Tools static libraries (the Vulkan renderer's shader compiler, linked into the binary). No containers
or virtual machines are involved.

### Run the build

```sh
git clone <this repository> fnv-handheld
cd fnv-handheld
./build.sh
```

It first asks which game you are building: 1) Fallout: New Vegas, 2) Fallout 3 or 3) Skyrim (`--game fnv` /
`--game fo3` / `--game tes5` answers without the menu).

It looks for the game in your Steam libraries and asks you to confirm, or to type the folder (in Steam: right-click
the game > Manage > Browse local files). You can also pass the folder, for example
`./build.sh "/path/to/Fallout New Vegas"` (the game is then known from the folder).

It then asks which device the files are for, and which distribution (operating system) runs on it. To answer
without the menu, pass them: `./build.sh --device rg35xxpro --distro rocknix`; `./build.sh --list` shows every
supported pair. Each pair is one small profile in [setup/targets/](setup/targets/README.md) (how the game is started,
the display, the controller database, the glibc); a distribution that is not listed yet can be added by copying the
closest profile.

It takes about 10-20 minutes on a typical 6-8 core PC (under 10 on a fast one; a hard disk or Windows' WSL makes it
slower), plus the downloads on the first run. A rerun skips the steps that are already done. The game data is the
same for every device: building for another device or distribution later only rebuilds the binary and rewrites the
launcher in `output/`.
The steps:

1. Downloads the tools listed above.
2. Copies the game's exe into `game/` (Fallout 3: `game/fo3/`, Skyrim: `game/tes5/`) and removes the Steam DRM wrapper
   from the copy with Steamless where there is one. Your game install is only read, never modified.
3. Recompiles the exe to C++ (`recomp/out/`) and compiles it for the handheld's ARM CPU.
4. Converts every texture to ETC2, a format the handheld's GPU reads natively, with all its mipmap levels up to
   1024 px (New Vegas's pack is about 4.2 GB, Fallout 3's and Skyrim's about 2.7 GB). The game then **streams
   textures**: each one starts at a small size and the renderer loads the larger levels the camera needs from this
   pack, into a memory pool of fixed size. It also makes cut-down copies of the base game's texture archives (only the
   small levels) and, for New Vegas, a smaller sound archive, so the game fits in 1 GB of RAM.
5. Writes `output/`: the Ports entry (`<game>.sh`) and the game folder (the binary, your game data, the texture pack,
   the launcher script and `target.conf`, the chosen profile, read by the launcher).

Options: a second argument sets another output folder; `--deploy USER@HOST` copies the result to the device over ssh
instead of by hand (into the profile's ports folder; it never overwrites the game folder's `docs/`, your settings and
saves); `FNV_JOBS=4 ./build.sh` limits the compile jobs; `FNV_SKIP_DATA=1` builds only the binary;
`FNV_NO_DECIMATE=1` keeps Fallout 3's and Skyrim's original mesh archive (see their sections).

New Vegas and Skyrim are built with profile-guided optimisation from `profiles/a64gfx.proftext` and
`profiles/tes5.proftext`: how often each function and branch ran while playing on an RG35XX Pro (New Vegas: the Strip,
a casino, Goodsprings, a teleport route and combat; Skyrim: towns, an inn and the open world, plus an R36S session). They
hold only function names and execution counts, no game code or data, and make the game a few percent faster on any
aarch64 handheld. If your `llvm-profdata` or clang cannot use them, the build says so and continues without;
`FNV_NO_PGO=1` turns PGO off. Fallout 3 uses `profiles/fo3.proftext` (play on an RG35XX Pro and an R36S, base game and
DLC): 6.5% faster on the RG35XX Pro and 12% on the R36S where the CPU is the limit.

Every game also gets two shader lists next to it, `glprograms.txt` (GLES) and `vkpipelines.txt` (Vulkan), from
`profiles/<game>.glprograms.txt` and `profiles/<game>.vkpipelines.txt`. They hold only the game's shader hashes and
pipeline settings (no game data), found by a teleport tour of every cell of the base game and all DLC plus handheld
play: New Vegas 173 programs / 905 pipelines, Fallout 3 212 / 1275. On the first start a "Compiling shaders" screen
prepares them before the main menu, on every core but one, and shows how many are left and about how long it takes;
B skips it (what is left is then prepared in the background from the main menu on). They are kept in `shadercache/`
and `vkshaders/`, so later starts skip the screen; a driver update prepares them again. `FNV_PRECOMPILE=0` turns the
screen off.

## 2. Copy to the SD card

Copy the game's two items from `output/` into the **`roms/ports`** folder of the device's games partition, the same
place as other ports. For New Vegas:

```
output/Fallout New Vegas.sh   ->  roms/ports/Fallout New Vegas.sh
output/fnv/                   ->  roms/ports/fnv/
```

and likewise `Fallout 3.sh` + `fo3/`, `Skyrim.sh` + `skyrim/`. Each folder must keep its name, next to its `.sh`
file. A game is 9-11 GB, so check the free space first.

- **Games on a second SD card** (exFAT): put the card in your PC and copy with your file manager. This works on
  Windows, macOS and Linux.
- **Games on the system card** (ROCKNIX's ext4 games partition): Linux can write it directly. Windows cannot: copy
  over Wi-Fi through the device's network share instead, see [WINDOWS.md](WINDOWS.md), "Copying to the SD card from
  Windows".

## 3. Play

Put the card back, restart the device (or update the game lists from EmulationStation's menu) and start the game from
**Ports**. The first start takes about a minute to reach the main menu. New areas are slower the first time while the
shader cache fills.

To update the port later:

1. Get the latest version and rebuild. On Linux run `./update.sh` in this folder (a shortcut for
   `./setup/update.sh`); on Windows double-click `update.bat`. It pulls the latest changes (a `git clone`) or
   downloads the latest source ZIP over this folder (a ZIP download), then runs the build again. The first time,
   pass your choices so it can remember them:
   `./update.sh --game fnv --device r36s --distro arkos "<game folder>"` (`./build.sh --list` shows the
   names); later runs need no arguments. Downloads and the texture pack are kept, so an update only recompiles the
   game (about 5-10 minutes, depending on the PC).
2. On the SD card, back up the game folder's `docs/` (for example `roms/ports/fnv/docs/`: your settings and saves),
   replace the two items, then put `docs/` back.

### Graphics driver (H700): Mali blob or Panfrost

Stock ROCKNIX for the H700 ships only the Mesa **Panfrost** driver. The port runs on it, but at about half the frame
rate (New Vegas, Prospector Saloon: 9.3 vs 24.4 fps). For full speed, install a ROCKNIX image from
**[rocknix-h700-mali](https://github.com/Darrel-954/rocknix-h700-mali)**: it makes Arm's **Mali blob** the default
driver and keeps Panfrost selectable in ROCKNIX's settings. Ready-made images (DDR3 and DDR4, or a `.tar` that updates
an existing install and keeps your games) are on its
[Releases page](https://github.com/Darrel-954/rocknix-h700-mali/releases/latest). The same build works with either
driver. If you stay on Panfrost, lower **Draw Distance** (Near) and **Resolution** (320x240) in the Display settings.

## Controls and settings

- The game's own controller support is used: prompts, analog movement and rumble. The face buttons follow the labels
  printed on the device.
- **Quit**: from the game's menu, or hold the Menu/guide button for 2 seconds.
- **On-screen keyboard** (naming your character or an item, the console): press **Select + Right Stick Click** to show
  it over the bottom of the screen. D-pad moves, A types the key, B deletes, X is Shift, Start is Enter; the same
  combination (or the KB key) hides it. While it is open the game gets no controller input.
- **Display settings** have options added by the port. In the Fallout games they are in **Settings > Display**; in
  Skyrim, in **System > Settings > Display**.

  | Option | New Vegas | Fallout 3 | Skyrim | What it does |
  | --- | :-: | :-: | :-: | --- |
  | Image Space | ✓ | ✓ | | Post-processing: On, Menus (menus only) or Off (Fallout 3: On or Menus). |
  | Interior Lighting | ✓ | ✓ | ✓ | Fast or Full. Fast caps the lights per object and gives +40% in lit interiors (Skyrim: +37% in a Riverwood house; each object keeps its two most significant lights, so lit rooms look close to Full). |
  | Draw Distance | ✓ | ✓ | ✓ | Full, Far, Medium, Near or Very Near. Very Near culls the most and is the biggest win on the weakest GPUs. |
  | Strip Draw Distance | ✓ | | | High (the regular draw distance) or Low (3000 units while you are on the Strip, its busiest area). |
  | FPS Cap (Skyrim: FPS Limit) | ✓ | ✓ | ✓ | Steps of 10 from 20 up to the display's refresh rate (vsync's limit: 20-60 on a 60 Hz screen, 20-80 on the R36S clone, which runs at 80 Hz), that rate itself when it is not a multiple of 10 (144 Hz: ... 140, 144), then Unlimited. Loading screens are never capped, so loads finish sooner (R36S clone at 20: Fallout 3 71 -> 41 s from start to the world). |
  | FPS Counter | ✓ | ✓ | ✓ | On or off. |
  | Resolution | ✓ | ✓ | ✓ | 640x480, 480x360, 400x300 or 320x240 (plus the display's own modes where it reports more). The world renders at this size and is scaled to the screen; menus, the HUD and text stay at the screen's full 640x480. Next start. |
  | Interface Size | | | ✓ | Normal or Large menus and HUD text. Next start. |
  | Anti-aliasing | ✓ | ✓ | | FXAA (default) or Off. |
  | Renderer | ✓ | ✓ | ✓ | OpenGL ES or Vulkan, next start. The default comes from the device profile (see **How it works**); `FNV_GFX_API=gles\|vulkan` before starting overrides both. |
  | Extra Worker Thread | | | ✓ | Runs the interface job on a helper thread. It measured no gain on either device and is off by default. |
  | Water | | ✓ | | Full, Simple (default) or Fastest. Full is the game's own water with its reflection pass (the scene drawn a second time). Simple skips that pass: flat-coloured water with its ripples, plus (Vulkan only) a quarter-resolution reflection of what is on screen; R36S clone at a river save: Full 17.3 fps, Simple 27-28, Fastest 28-29. Fastest is Simple without the on-screen reflection (with GLES, Simple and Fastest look the same). |
  | Specular | | | ✓ | On (default) or Off. Off drops the specular highlights of lit surfaces: +18% in a torch-lit Helgen Keep tunnel on the RG35XX Pro, at the cost of the faint glints on wet stone. |

  **Texture Size** (the Fallout games' own option) sets the streamed-texture pool: Small 32 MB (default), Medium 64 MB
  or Large 96 MB. It applies at once. On a 1 GB device keep Small: Large made the RG35XX Pro swap. Skyrim has the
  same choice as **Texture Size** in its Display menu (port.ini `texsize=`); `FNV_TEX_BUDGET_MB=<MB>` before starting
  overrides it in every game.
- **Starting settings**: a new install starts with the settings used on the tested device of its profile
  (`setup/targets/<profile>.settings/` for New Vegas, `<profile>.fo3.settings/` for Fallout 3):
  - RG35XX Pro: Draw Distance Near, FPS Cap 30, FPS counter on, Interior Lighting Fast, Resolution 480x360 (New Vegas
    also Strip Draw Distance High and Image Space on).
  - R36S clone: Draw Distance Very Near, FPS Cap 20 (Fallout 3: Resolution 480x360; New Vegas: Strip Draw Distance Low,
    Image Space on, and a shorter object fade, fewer decals, no depth of field and no anisotropic filtering).
  - Both: Texture Size Small (New Vegas also short specular and light fades, grass fade 0).
  - Skyrim: its INI files are made on the first start from `Skyrim_default.ini` and the port's low preset (world at
    320x240).
  A built-in low graphics preset fills in anything not set there. In New Vegas it also runs the NPC skeleton update
  on the game's worker threads (`bTaskletActorSceneGraphUpdates=1`, off in the stock INI): +8.5% on an R36S clone on
  the Strip.
- Settings and the port's options are saved in the game folder's `docs/My Games/<game>/` (`fnv/docs/My
  Games/FalloutNV/`, `fo3/docs/My Games/Fallout3/`, `skyrim/docs/My Games/Skyrim/`): the game's INI files and
  `port.ini`. Saves are in `Saves/` there. Updating the port keeps them (see step 3).
- Log files: `play.log` and `play.out` in the game folder.

## Memory

The games are tight on a 1 GB device: ROCKNIX's zram swap must stay enabled. The port runs the game's own memory
cleanup when the system runs short (the kernel's memory-pressure figure where it has one, else free memory and swap
use, plus a periodic cleanup above 650 MB) and stops EmulationStation while you play (it restarts when you quit).
In Skyrim the meshes' own copies of their vertex data (only read now and then after loading) sit in one block that is
handed to zram every 20 seconds: about 50 MB (RG35XX Pro) to 100 MB (R36S) less game memory in RAM, at no frame-rate
cost. `FNV_MESH_COLD=0` before starting turns it off.

## R36S clones (RK3326 / ArkOS)

All three games also run on **R36S-style clones**: Rockchip **RK3326** (4x Cortex-A35), **Mali-G31 MP2** on the same
Arm blob driver as the RG35XX Pro, 1 GB RAM, running **ArkOS** (or a derivative such as dArkOS) with EmulationStation
on a DRM/KMS console — there is no X or Wayland server. This install path is separate from the ROCKNIX flow above and
never touches it.

Two things make the clone different:

- **glibc.** ArkOS ships glibc 2.30, but the port's binary is built against the Arm toolchain's glibc 2.42. The build
  therefore bundles that runtime in the game folder (`glibc/`, reached through `$ORIGIN`), so the game runs on any
  aarch64 distribution — including debloated ones like dArkOSen that ship no `/opt/glibc-2.42`. The launcher runs the
  game through the bundled loader with the bundle first in the library path (an existing `/opt/glibc-2.42/64` comes
  after it; both are the same 2.42), so the whole glibc family (libc, libm, libpthread, ...) stays 2.42-consistent.
  The bundled files are unmodified glibc 2.42; the C++ runtime is linked statically so nothing in the bundle needs
  symlinks (SD-card filesystems have none). See `setup/glibc-NOTICE.md` for the licensing.
- **Display and front end.** The console display means SDL uses the `kmsdrm` video driver, and EmulationStation
  (`emulationstation.service`) holds the DRM master, so it is stopped around the run and the game runs in its own
  systemd unit.

### Installing on a clone

Run `./build.sh` as above and choose **R36S clone** and **ArkOS** (or `./build.sh --device r36s --distro arkos`). It
builds the binary linked against the bundled glibc 2.42 runtime and writes the ArkOS launcher. Copy `output/` to
`roms/ports` (`roms2/ports` on a second card) as above, or copy it over ssh:

```sh
./build.sh --game fnv --device r36s --distro arkos --deploy ark@<clone-ip>
```

which uses `/roms2/ports` if a second card is present, else `/roms/ports`. The clone's ssh user is typically `ark`.

### What the generated launcher handles

The launcher (the game folder's `play.sh` and the ports entry) reads the ArkOS profile (`target.conf` in the game
folder, a copy of `setup/targets/r36s-arkos.sh`), which sets up what the clone needs:

- `SDL_VIDEODRIVER=kmsdrm` — DRM/KMS console video (no Wayland on ArkOS).
- `LD_LIBRARY_PATH` with the bundled `glibc/` first (then `/opt/glibc-2.42/64/lib` where it exists) for the game
  only — the whole glibc family from one 2.42 runtime (the system's own programs keep the system glibc).
- `SDL_GAMECONTROLLERCONFIG_FILE` — points at ArkOS's PortMaster game-controller database so the "GO-Super Gamepad"
  maps correctly (A/B and Start/Select). Without it the pad comes up with swapped buttons.
- The ports entry runs the game in its own systemd unit, because EmulationStation is stopped around the run and would
  otherwise take a plain child process down with it. It is a system unit that runs as the same user
  (`sudo systemd-run --uid`, ArkOS's user has passwordless sudo), so no login session owns it. A user unit
  (`systemd-run --user`) is only the fallback: ArkOS's user systemd manager exists only while someone is logged in
  (over ssh, for example) and stops when the last login ends, which would close the game too.
- Graphics default to **Vulkan** here for all three games, with the system's multiarch folders (where the blob's
  Vulkan driver is) added after the glibc runtime. On the clone it is faster than GLES (New Vegas +3-32%, Skyrim about
  +13%: the RK3326's CPU pays more per GLES draw). Display > Renderer switches to GLES (next start).

Quit from the game menu, or hold the guide/menu button for 2 seconds. EmulationStation restarts when the game exits.

### ZyperOS on the R36S

Choose **R36S clone** and **ZyperOS** (`./build.sh --device r36s --distro zyperos`); copy `output/` to the card's
`Roms/Ports` and start the game from the Ports shelf. ZyperOS has glibc 2.42 itself (no bundled runtime), runs ports
as root in a session of their own with its launcher stopped (no sudo or systemd needed), and drives the GPU with Mesa's
Panfrost, so the renderer is GLES (its SDL2 has no Vulkan). The controller mapping comes from PortMaster's database
(`/roms/ports/PortMaster/gamecontrollerdb.txt`). Confirmed with New Vegas on a ZyperOS 1.1.2 R36S (issue #2: a clean
build reached the world, ~15-16 fps in the open world, 24 minutes without a crash); Fallout 3 and Skyrim are untested
there.

### andr36oid (DarkOs) on the R36S

andr36oid, the Android (LineageOS) build for the R36S, can start a dArkOS session (Debian 13 with EmulationStation)
at runtime; the game runs in that session. This is not a native Android version. Choose **R36S clone** and
**andr36oid (DarkOs)** (`./build.sh --device r36s --distro andr36oid-darkos`); copy `output/` to the card's `ports`
folder and start the game from Ports in the dArkOS session (if it is not listed, restart the session: it reads the
ports folder when it starts). The game carries its own glibc 2.42 (Debian 13 has 2.41). It asks for Vulkan and falls
back to GLES, which is what the session offers today (its SDL2 has no Vulkan and its Mali driver is GLES-only); a
session update with Vulkan is picked up without a rebuild. The session's controller mapping has no guide button, so
quit from the game's menu.

## Fallout 3

`./build.sh` (or `build.bat`) builds Fallout 3 when you answer **2** to the first question (or pass `--game fo3`, or
the Fallout 3 folder). What differs from New Vegas:

- **Your copy:** Fallout 3 **Game of the Year Edition from Steam** (see Requirements).
- **Content:** the base game and all five DLC, in the official load order.
- **Result:** `output/Fallout 3.sh` and `output/fo3/` (about 9 GB). Settings and saves are in
  `fo3/docs/My Games/Fallout3/`.
- **Build:** -O2 with profile-guided optimisation (`profiles/fo3.proftext`). The texture pack is about 2.7 GB.
  `Fallout - Meshes.bsa` is replaced by a copy with its static meshes simplified (about 60% of the triangles; the
  build makes it from your archive with meshoptimizer in ~15 s): +3 to +5% on an R36S clone, where Fallout 3 is
  GPU-bound; at 640x480 only small silhouette and shading differences show. `FNV_NO_DECIMATE=1 ./build.sh` keeps the
  original archive.
- **Water:** Settings > Display > Water (table above), Simple by default. With Full, the reflection pass is now
  skipped on frames where no water pixel was drawn (the game itself only checks whether water is in view, so water
  hidden behind terrain still cost the whole pass).
- **Status:** newer and less tested than New Vegas. Tested: the main menu, a new game through the vault, Megaton
  and VATS on the RG35XX Pro, and outdoor saves with all DLC on an R36S clone. Fallout 3 runs a little slower than New Vegas
  on the same device: its cost is pixel work on the GPU, so a lower Resolution helps most.

## Skyrim

`./build.sh` (or `build.bat`) builds Skyrim when you answer **3** to the first question (or pass `--game tes5`, or the
Skyrim folder). What differs from New Vegas:

- **Your copy:** Skyrim from Steam, the **2011 edition** with its three DLC (see Requirements).
- **Result:** `output/Skyrim.sh` and `output/skyrim/` (about 9 GB, voices included). Settings and saves are in
  `skyrim/docs/My Games/Skyrim/`.
- **Build:** -O2 with profile-guided optimisation (`profiles/tes5.proftext`). The texture pack is about 2.7 GB;
  `Skyrim - Textures.bsa` is cut to its small levels (`Skyrim - Textures_s.bsa`) and the rest streams from the pack
  with a 32 MB budget. The build also adds the port's options to System > Settings > Display by patching the Journal
  menu from your `Skyrim - Interface.bsa` into `Data/Interface/quest_journal.swf` (made again on every build and
  update, so new options arrive with an update). Two shader lists (the game's shader hashes and pipeline settings,
  found by a tour of every cell and of every item; no game data) go in next to the game: `glprograms.txt`
  (`profiles/tes5.glprograms.txt`, 2721 programs) for GLES and `vkpipelines.txt` (`profiles/tes5.vkpipelines.txt`,
  6162 pipelines) for Vulkan. The first start shows a "Compiling shaders" screen that prepares them before the main
  menu: about 4 minutes on the RG35XX Pro and 8 (Vulkan) to 11 (GLES) minutes on an R36S. It shows the count and the
  time left, and B skips it; whatever is left is then prepared in the background, and places not prepared yet stutter
  on their first visit. Later starts skip the screen. It is not a hang. Only the shaders your settings draw are
  prepared: Interior Lighting and Specular change which ones (their lighting variants are made by the port), so
  changing either in the Display menu shows the screen again for the shaders the new setting needs (a few minutes on
  the handhelds the first time; switching back later is instant).
- **Lock-up fix:** the game could freeze for good after a few minutes of play (the picture stops, the sound goes on):
  a texture load that had just finished was marked as still loading when the game re-queued it at the same moment,
  and the frame waited for it forever. The race is in the original game, but on the handhelds the timing makes it far
  more likely; the port now keeps the finished state.
- **Physics at low frame rates:** the game simulates at most 3 physics steps of 1/60 s a frame and leaves the rest
  for later, so below 20 fps everything physical ran in slow motion and caught up later. The port now simulates each
  frame's whole time (up to 8 steps, `FNV_HAVOK_STEPS`), and nothing near a cart is updated less often while a cart is
  loaded (the intro carts used to overturn).
- **Stuck NPCs:** an NPC stuck where it cannot reach (for example a random-encounter thief on a ledge outside
  Falkreath) can keep asking the game for the nearest point it could walk to, about ten times a second, and each answer
  searches the whole surrounding navmesh: on an R36S that took a third of the frame rate. The port lets each NPC's
  first search run in full, and caps the repeats of a search that covered everything (2048 steps, for 30 s at a time),
  so normal pathfinding is untouched (an R36S: 18 -> 24 fps on such a save). `FNV_PATH_CAP=0` turns it off.
- **Intro:** a new game skips the cart ride to Helgen (the carts used to overturn on the town's streets). The build
  makes `Data/Skip_Intro_Ride.esp` and its script from your `Skyrim.esm` and enables it, also on an existing install
  (once; remove it from `plugins.txt` to get the full ride back, saves already past the intro are not affected). You
  wake in the cart already parked in Helgen; on the handhelds Ralof's first lines play there for about a minute before
  the intro moves on to the roll call (the game starts the plugin's script late). Builds before this fix left the
  execution stuck (Alduin never lands, the headsman waits): rebuild and start a new game; saves made at the execution
  with the old script cannot be repaired.
- **DLC fix:** the shipped performance plugins were made before the DLC and undid some of their changes (Hearthfire's
  house plots, with Live Another Life, built Windstad Manor at Lakeview; some Dawnguard and Dragonborn places lost their
  locations). The build makes `Data/Performance_DLC_Fix.esp` from your own game files, which puts those changes back
  while keeping the plugins' edits, and enables it after `Merged_Performance.esp`.
- **Fewer town guards:** the build makes `Data/Fewer_Guards.esp` from your own game files and enables it: each town
  keeps about a third of its guards, plus every guard a quest, scene, script, jail or gate needs (473 -> 206); the rest
  start disabled, nothing is deleted. A guard-heavy town gives a few fps (RG35XX Pro: +3 to +9% in Whiterun, Solitude
  and Markarth). Remove it from `plugins.txt` to get all guards back. Arrests and the civil-war quests (which pick
  soldiers from the town) have not been played through with it.
- **Fewer critter spawners:** the build makes `Data/Fewer_Critters.esp` from your own game files and enables it: about a
  third of the spawners of butterflies, moths, dragonflies, fireflies, bees and fish stay (spread out, so they can still
  be found for alchemy), plus every one Hearthfire, a quest or a script uses; the rest start disabled. Each spawner near
  you runs a script all the time; at spots with many of them the RG35XX Pro gains 10-12% fps. Remove it from
  `plugins.txt` to get them all back.
- **Alternate Start - Live Another Life:** not included (its author does not allow redistributing it), but if you
  install it into your own Skyrim's `Data` folder, the build copies it and enables it last (tested: a new game reaches
  its starting cell). The intro skip is made to work with it (its "vanilla start" option should skip the cart ride
  too); that combination is not tested in the game yet.
- **Simplified meshes:** `Skyrim - Meshes.bsa` is replaced by a copy with its static meshes simplified (about half
  the triangles; made from your archive in under a minute): RG35XX Pro +7% in Helgen Keep, and 25 MB less memory.
  `FNV_NO_DECIMATE=1 ./build.sh` keeps the original.
- **Distant NPCs:** NPCs more than 1000 units away that are off screen, or beyond half their fade distance, update
  their animation pose at most 10 times a second instead of every frame: +5.7% on an R36S clone in town (their motion
  is choppier up close to that distance). `FNV_POSE_THROTTLE=0` before starting turns it off.
- **Renderer:** Vulkan on the R36S, GLES on the RG35XX Pro (Vulkan is GPU-bound there: ~19 vs ~24 fps in Riverwood).
- **Status:** a newer, experimental port, playable with the lowest settings: about 17-30 fps on the RG35XX Pro
  (Mali blob) and 18-21 fps on an R36S clone (dArkOS, Vulkan), 640x480 interface with the world at 320x240. The first
  start takes about a minute to the main menu (the game reading its plugins). Tested: the main menu, saves with all
  DLC, combat, shouts, the map, voices. Known: the first shout after each start pauses briefly; the world map pans
  only from its corners; with Vulkan the world map looks pale and hazy with small black squares (GLES draws it
  correctly: switch Renderer to OpenGL ES if it bothers you); the intro movie is black (no video playback); Interior
  Lighting Fast also darkens the models on loading screens while you are indoors.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| `WARNING: FalloutNV.exe hashes to ...` | The exe is not the pinned Steam/GOG 1.4.0.525 build. The build continues anyway (Steamless is tried, then the exe is used as-is), but a patched exe (4GB patcher, mod tools) may not work. Verify the game files in Steam/GOG. |
| Fallout 3 or Skyrim: the exe hash does not match | The build stops: only the Steam builds listed in Requirements work. Verify the game files in Steam; for Skyrim, make sure it is the 2011 edition, not Special Edition. |
| `warning: the unpacked TESV.exe hashes to ...` (Skyrim) | Expected and harmless: Steamless output differs between builds, so the unpacked exe's hash is not pinned. The build continues with it. (Only the pre-unpack Steam-exe hash gate above is fatal.) |
| Steamless produced no output | Wine Mono is missing. Run `WINEPREFIX=$PWD/wineprefix wine uninstaller` once and install Mono, or install your distro's `wine-mono`. |
| Compiler killed / out of memory | `FNV_JOBS=2 ./build.sh` |
| Windows problems | See [WINDOWS.md](WINDOWS.md), "Troubleshooting". |
| The game is not in Ports | Check that its `.sh` file (`Fallout New Vegas.sh`, `Fallout 3.sh`, `Skyrim.sh`) is directly in `roms/ports` (not in a subfolder), next to its folder, and restart the device. |
| Black screen, back to the menu | Read `play.log` (and `play.out`) in the game folder, e.g. `roms/ports/fnv/play.log`. |

## If the build breaks

The script pins every download to a fixed version, so it should keep working. Things that can still break it, and
what to change:

- **A download moved** (the Arm toolchain, Steamless, a GitHub repository or the Debian packages): update the URL at
  the top of `build.sh` or in `setup/fetch_sysroot.py` (Debian moves old releases to `archive.debian.org`; pass
  `--mirror`).
- **A newer clang rejects the code**: install the clang version listed above, or fix the reported line.
- **A ROCKNIX update changes the system libraries**: the binary links against `libSDL2-2.0.so.0`, `libEGL.so.1`,
  `libGLESv2.so.2` and glibc 2.38 or newer, and loads `libvorbisfile.so.3` and `libmpg123.so.0` at run time. If the
  game no longer starts after an update, `play.out` names the missing library or symbol. Rebuild against matching
  libraries (`setup/fetch_sysroot.py --suite`, or copy them from the device into `sysroot-aarch64-panfrost/lib`).

`build.sh` is short and each step is a separate block, so you can also run the steps by hand. For New Vegas:

```sh
# from the repository folder, after build.sh has downloaded the tools (step 1)
export FNV_DECOMP=$PWD/fnv_decomp
cd recomp
../venv/bin/python -B tools/recomp.py --exe ../game/FalloutNV.exe --shards 64      # x86 -> C++ (out/recomp/)
../venv/bin/python -B tools/gen_import_table.py --exe ../game/FalloutNV.exe
cp port/pregen/*.inc out/recomp/
FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=a64gfx python3 -B tools/recomp_build_linux.py   # -> out/recomp/linux_aarch64_a64gfx/fnv_linux
```

The binary goes to `output/fnv/fnv_a64gfx` (`llvm-objcopy --strip-debug` makes it smaller). Fallout 3 and Skyrim are
the same with `FNV_GAME=fo3` or `FNV_GAME=tes5` set for every step, their exe (`../game/fo3/Fallout3.exe`,
`../game/tes5/TESV.exe`), and outputs in `out/recomp_fo3/` and `out/recomp_tes5/`. The texture and archive steps are
in `build.sh` under "texture pack and shrunk archives".

Using an AI assistant to fix a build: give it this README, `build.sh` and `AGENTS.md`. `AGENTS.md` is the project's
development log: it explains every part of the port, the build system and the device, and records how earlier problems
were solved.

## How it works

- `recomp/` is a fork of [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp) (MIT), which
  recompiles New Vegas for the browser. This port adds the Linux host, the GLES and Vulkan renderers, the ARM work and
  the other two games.
  - `recomp/tools/recomp.py`: the x86 → C++ lifter. For New Vegas it uses names and function boundaries from
    fnv_decomp; for Fallout 3 and Skyrim it finds the functions from the exe itself (relocations, calls).
    `recomp/tools/game.py` holds what differs per game (`FNV_GAME=fnv|fo3|tes5`).
  - `recomp/port/recomp/`: the runtime and platform layer, shared by the three games.
    - `host_linux*.cpp`: process, window, input
    - `gfx_gles.cpp` and `gfx_d3dbc.cpp`: D3D9 → GLES 3, with a shader translator
    - `gfx_vk.cpp` and `gfx_vk_glsl.cpp`: D3D9 → Vulkan, reusing the translator's output. Each device profile picks
      the default renderer (`T_GFX_API` in `setup/targets/`, `T_GFX_API_TES5` for Skyrim): Vulkan on both the RG35XX Pro
      and the R36S clone (it halves the CPU cost of each draw call), GLES for Skyrim on the RG35XX Pro, and GLES for
      every game on ZyperOS.
      The Display menu's Renderer option (port.ini `renderer=`) overrides the default, `FNV_GFX_API=gles|vulkan`
      overrides both; without the Mali blob's Vulkan driver (stock ROCKNIX with Panfrost) the port uses GLES. The
      first visit to an area stutters while shaders and pipelines compile; they are cached in `vkshaders/`.
    - `pal_*.cpp`: Win32, DirectSound, DirectShow and XInput emulation; `pal_display.h`: the display's modes and
      the Resolution / FPS Cap choices
    - `fnv_hooks.cpp`: New Vegas's fixes, the added menu options, and parallel scene culling (the game thread and two
      workers split the per-frame visibility walk, interiors included; `FNV_PCULL=0` turns it off);
      `fo3_hooks.cpp` and `tes5_hooks.cpp`: the same for Fallout 3 and Skyrim
  - `recomp/tools/recomp_build_linux.py`: the build (armhf, aarch64 and i686 targets; PGO and LTO options).
  - `recomp/tools/texpack/`: the ETC2 texture packer. `recomp/tools/mobile_archives.py` shrinks the archives.
- `scripts/device/`: the launchers (`play.sh`, `fo3/play.sh`, `tes5/play.sh`), plus test and benchmark scripts that
  run on the device. `scripts/tes5/patch_journal.py` adds Skyrim's Display options to its Journal menu.
- `AGENTS.md`: the full development log. It records every measurement, dead end and design decision, and lists the
  optimisation ideas still open. Start there if you want to work on the port.

## Legal

Fallout: New Vegas, Fallout 3 and The Elder Scrolls V: Skyrim are © Bethesda Softworks / ZeniMax. This project is
not affiliated with or endorsed by them. Nothing from any game is in this repository: no exe, no data, no recompiled
code and no textures. Everything is generated from a copy you own, on your machine. Do not share the generated
`output/`, `game/`, `work/` or `recomp/out/` folders: they contain the game, or code recompiled from it.

The code is MIT-licensed (`LICENSE`, `recomp/LICENSE`, and `recomp/NOTICE` for its scope). fnv_decomp is CC0. etcpak
is BSD-3. The Vulkan headers and SPIRV-Tools are Apache-2.0; glslang is BSD-3 (with parts under other permissive
licences). Steamless (CC BY-NC-ND 4.0) is downloaded and run by the script but not redistributed.
