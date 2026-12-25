# Fallout: New Vegas, Fallout 3 and Skyrim on ARM Linux handhelds (RG35XX Pro / H700 and R36S clones)

**This port was vibecoded: it was written with AI assistance, mainly by Claude (Anthropic), with some secondary work
by Qwen 4 A3B.**

A native port of Fallout: New Vegas (and of Fallout 3 and Skyrim, see below) to ARM Linux handhelds running ROCKNIX, ArkOS, ZyperOS or andr36oid's
dArkOS session. It runs as a **static
recompilation**: your copy of `FalloutNV.exe` is translated to C++ on your PC and compiled for the handheld. Windows,
Direct3D 9, DirectSound and the rest are replaced by a small platform layer (SDL2, OpenGL ES 3 or Vulkan, the system's
audio). It uses no emulator and no Wine on the device.

**This repository contains no part of the game.** You need your own copy of Fallout: New Vegas (Steam or GOG). A script turns it
into a folder you copy to the SD card. Everything it generates stays on your machine.

| | |
| --- | --- |
| Tested device | Anbernic RG35XX Pro (Allwinner H700, Mali-G31, 1 GB RAM), ROCKNIX with its 64-bit userland |
| Graphics driver | Mali blob (full speed, needs a custom ROCKNIX build, see "Graphics driver" below) or Mesa Panfrost (stock ROCKNIX, same binary, roughly half the frame rate) |
| Frame rate (Mali blob) | About 25 fps outdoors (Goodsprings) and ~24 in busy interiors (Prospector Saloon), ~15 on the Strip (its busiest area), with the starting settings (world at 480x360 under a 640x480 interface) |
| Content | Base game and all DLC (Dead Money, Honest Hearts, Old World Blues, Lonesome Road, Gun Runners' Arsenal, Courier's Stash), sound, voices, music, radio, controller with rumble |
| Missing | Video playback (Bink intro videos are skipped). Mods are untested (plugins only, no script extenders). |

**R36S clones** (Rockchip RK3326, ArkOS) are also supported, with the same build script: it asks which device and
distribution you have (see **R36S clones** below).

**Fallout 3** (Steam Game of the Year Edition) and **Skyrim** (the 2011 edition with its three DLC, not Special
Edition) build with the same script and runtime: the first question is which game. Both are newer and less tested than
New Vegas; see **Fallout 3** and **Skyrim** below.

## Installing: three steps

The port is installed like other PortMaster-style ports, except that you build its files yourself from your own copy
of the game. Nothing is downloaded to or installed on the device automatically.

The game folder takes about 11 GB on the games partition. Other H700 devices (RG35XX Plus/H/SP/2024, RG40XX,
RG CubeXX, RG34XX) should work like the RG35XX Pro, but only the Pro has been tested.

1. **Build on your PC.** Run `./build.sh` (Linux) or `build.bat` (Windows, see [WINDOWS.md](WINDOWS.md)). It asks
   which game (Fallout: New Vegas, Fallout 3 or Skyrim), which device and distribution you have, then where your copy of the
   game is installed, and writes the finished files to `output/`.
2. **Copy to the SD card yourself.** Put `output/Fallout New Vegas.sh` and `output/fnv/` into the `roms/ports` folder
   of the device's games partition (or let `build.sh --deploy` copy them over ssh).
3. **Play.** Start Fallout New Vegas from the Ports menu.

Why the PC does the work: the game's x86 code has to be recompiled for ARM, which needs a compiler and several GB of
RAM. The recompiled binary is a translation of Bethesda's code, so it cannot be shared: everyone builds their own.

## 1. Build on your PC

### Requirements

- An x86-64 PC with **Linux**, or **Windows 10/11 with WSL** (all Windows steps are in [WINDOWS.md](WINDOWS.md)).
- **16 GB RAM** recommended (8 GB works, slower: the script runs one compile job per ~1.5 GB). ~25 GB free disk.
- Fallout: New Vegas from **Steam** or **GOG**, installed and unmodified (version 1.4.0.525). The script
  checks the exe's hash before doing anything. Steam copies are unpacked with Steamless; the GOG exe ships
  already unpacked and is used directly. All DLC you own are included automatically.
- Linux packages:
  - Arch: `clang lld llvm python git curl unzip xz wine zlib`
  - Debian/Ubuntu: `clang lld llvm python3 python3-venv git curl unzip xz-utils wine zlib1g-dev`
  - Fedora: `clang lld llvm python3 git curl unzip xz wine zlib-devel`
- clang with C++17: tested with clang 18 (Ubuntu 24.04) and clang 23.
- **Wine with Wine Mono**, to run Steamless (a Windows .NET tool). A fresh Wine prefix asks to install Wine Mono the
  first time: accept. On Arch, the `wine-mono` package installs it system-wide.

The script downloads the rest into git-ignored folders: the Arm GNU toolchain 15.2,
[Steamless](https://github.com/atom0s/Steamless) 3.1.0.5, [fnv_decomp](https://github.com/momusdigital/fnv_decomp),
[etcpak](https://github.com/wolfpld/etcpak), Python's `capstone`, Debian's arm64 SDL2/EGL/GLES packages (for
linking only; the device uses its own), the Khronos Vulkan headers, and Debian's arm64 glslang and SPIRV-Tools
static libraries (the Vulkan renderer's shader compiler, linked into the binary). No containers or virtual machines are involved.

### Run the build

```sh
git clone <this repository> fnv-handheld
cd fnv-handheld
./build.sh
```

It first asks which game you are building: 1) Fallout: New Vegas, 2) Fallout 3 or 3) Skyrim (`--game fnv` /
`--game fo3` / `--game tes5` answers without the menu; the rest of this section describes New Vegas, see **Fallout 3**
and **Skyrim** for what differs).

It looks for the game in your Steam libraries and asks you to confirm, or to type the folder (in Steam: right-click
the game > Manage > Browse local files). You can also pass the folder: `./build.sh "/path/to/Fallout New Vegas"`
(the game is then known from the folder).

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
2. Copies `FalloutNV.exe` into `game/` and removes the Steam DRM wrapper from the copy with Steamless (the GOG exe
   needs no unpacking). Your game install is only read, never modified.
3. Recompiles the exe to C++ (`recomp/out/`) and compiles it for the handheld's ARM CPU.
4. Converts every texture to ETC2, a format the handheld's GPU reads natively, with all its mipmap levels up to
   1024 px (`work/textures2.etc2pack`, about 4.2 GB). The game then **streams textures**: each one starts at a small
   size and the renderer loads the larger levels the camera needs from this pack, into a memory pool of fixed size
   (Settings > Display > Texture Size). It also makes cut-down copies of the base game's texture archives (only the
   small levels, `work/mobile_s/`) and a smaller sound archive (`work/mobile/`), so the game fits in 1 GB of RAM.
5. Writes `output/`:
   - `output/Fallout New Vegas.sh`: the entry in the Ports menu.
   - `output/fnv/`: the game folder: the binary, your game data, the texture pack, the launcher script and
     `target.conf` (the chosen profile, read by the launcher) (about 11 GB).

Options: a second argument sets another output folder; `--deploy USER@HOST` copies the result to the device over ssh
instead of by hand (into the profile's ports folder; it never overwrites `fnv/docs/`, your settings and saves); `FNV_JOBS=4 ./build.sh` limits the compile jobs;
`FNV_SKIP_DATA=1` builds only the binary.

The binary is built with profile-guided optimisation from `profiles/a64gfx.proftext`: how often each function and
branch ran while playing on an RG35XX Pro (the Strip, a casino, Goodsprings, a teleport route and a few minutes of
combat). It holds only function names and execution counts, no game code or data. It makes the game a few percent
faster on any aarch64 handheld. If your `llvm-profdata` or clang cannot use it, the build says so and continues
without it; `FNV_NO_PGO=1` turns it off.

## 2. Copy to the SD card

Copy the two items from `output/` into the **`roms/ports`** folder of the device's games partition, the same place as
other ports:

```
output/Fallout New Vegas.sh   ->  roms/ports/Fallout New Vegas.sh
output/fnv/                   ->  roms/ports/fnv/
```

The folder must be named `fnv`, next to the `.sh` file. The copy is about 11 GB, so check the free space first.

- **Games on a second SD card** (exFAT): put the card in your PC and copy with your file manager. This works on
  Windows, macOS and Linux.
- **Games on the system card** (ROCKNIX's ext4 games partition): Linux can write it directly. Windows cannot: copy
  over Wi-Fi through the device's network share instead, see [WINDOWS.md](WINDOWS.md), "Copying to the SD card from
  Windows".

## 3. Play

Put the card back, restart the device (or update the game lists from EmulationStation's menu) and start
**Fallout New Vegas** from **Ports**. The first start takes about a minute to reach the main menu. New areas are slower
the first time while the shader cache fills.

To update the port later:

1. Get the latest version and rebuild. On Linux run `./setup/update.sh` in this folder; on Windows double-click
   `update.bat`. It pulls the latest changes (a `git clone`) or downloads the latest source ZIP over this folder (a ZIP
   download), then runs the build again. The first time, pass your choices so it can remember them:
   `./setup/update.sh --device r36s --distro arkos "<Fallout New Vegas folder>"` (`./build.sh --list` shows the
   names); later runs need no arguments. Downloads and the texture pack are kept, so an update only recompiles the
   game (about 5-10 minutes, depending on the PC).
2. On the SD card, back up `roms/ports/fnv/docs/` (your settings and saves), replace the two items, then put `docs/`
   back.

### Graphics driver (H700): Mali blob or Panfrost

Stock ROCKNIX for the H700 ships only the Mesa **Panfrost** driver. The port runs on it, but at about half the frame
rate (Prospector Saloon 9.3 vs 24.4 fps). For full speed, install a ROCKNIX image from
**[rocknix-h700-mali](https://github.com/Darrel-954/rocknix-h700-mali)**: it makes Arm's **Mali blob** the default
driver and keeps Panfrost selectable in ROCKNIX's settings. Ready-made images (DDR3 and DDR4, or a `.tar` that updates
an existing install and keeps your games) are on its
[Releases page](https://github.com/Darrel-954/rocknix-h700-mali/releases/latest). The same build works with either
driver. If you stay on Panfrost, lower **Draw Distance** (Near) and **Resolution** (320x240) in Settings > Display.

## Controls and settings

- The game's own controller support is used: prompts, analog movement and rumble. The face buttons follow the labels
  printed on the device.
- **Quit**: from the game's menu, or hold the Menu/guide button for 2 seconds.
- **Settings > Display** has options added by the port:
  - **Image Space**: post-processing: On, Menus (menus only) or Off.
  - **Interior Lighting**: Fast or Full. Fast caps the lights per object and gives +40% in lit interiors.
  - **Draw Distance**: Full, Far, Medium, Near or Very Near. Very Near (5000 units) culls the most geometry and is the
    biggest frame-rate win on the weakest GPUs.
  - **Strip Draw Distance**: High (the regular draw distance) or Low (3000 units while you are on the Strip, its
    busiest area).
  - **FPS Cap**: whole fractions of the display's refresh rate (20, 30 or 60 on a 60 Hz screen; more steps on a
    120 Hz one such as the R36S clone's) or Unlimited.
  - **FPS Counter**: on or off.
  - **Resolution**: 640x480, 480x360 (default), 400x300 or 320x240 (plus the display's own modes where it reports
    more). The world renders at this size and is scaled to the screen; menus, the HUD and text stay at the screen's full
    640x480. It takes effect the next time the game starts.
  - **Anti-aliasing**: FXAA (default) or Off.
  - **Renderer**: OpenGL ES or Vulkan. It takes effect the next time the game starts. The default comes from the device
    profile (Vulkan where the Mali blob's Vulkan driver exists); setting `FNV_GFX_API=gles|vulkan` before starting
    overrides both.
  - **Texture Size** (the game's own option): the size of the streamed-texture pool, Small 32 MB (default), Medium
    64 MB or Large 96 MB. It applies at once. On a 1 GB device keep Small: Large made the RG35XX Pro swap.
- **Starting settings**: a new install starts with the settings used on the tested device of its profile
  (`setup/targets/<profile>.settings/`):
  - RG35XX Pro: Draw Distance Near, Strip Draw Distance High, FPS Cap 30, FPS counter on, Interior Lighting Fast,
    Resolution 480x360, Image Space on.
  - R36S clone: Draw Distance Very Near, Strip Draw Distance Low, FPS Cap 20, Image Space on, and a shorter object
    fade, fewer decals, no depth of field and no anisotropic filtering.
  - Both: Texture Size Small, short specular and light fades, grass fade 0.
  A built-in low graphics preset fills in anything not set there.
- Settings and the port's options are saved in `fnv/docs/My Games/FalloutNV/` (`FalloutPrefs.ini`, `port.ini`). Saves
  are in `Saves/` there. Updating the port keeps them (see step 3).
- Log files: `fnv/play.log` and `fnv/play.out`.

## Memory

The game is tight on a 1 GB device: ROCKNIX's zram swap must stay enabled. The port runs the game's own memory cleanup
when the system runs short (the kernel's memory-pressure figure where it has one, else free memory and swap use, plus
a periodic cleanup above 650 MB) and stops EmulationStation while you play (it restarts when you quit).

## R36S clones (RK3326 / ArkOS)

The port also runs on **R36S-style clones**: Rockchip **RK3326** (4x Cortex-A35), **Mali-G31 MP2** on the same Arm blob
driver as the RG35XX Pro, 1 GB RAM, running **ArkOS** (or a derivative) with EmulationStation on a DRM/KMS console —
there is no X or Wayland server. This install path is separate from the ROCKNIX flow above and never touches it.

Two things make the clone different:

- **glibc.** ArkOS ships glibc 2.30, but the port's binary is built against the Arm toolchain's glibc 2.42. The build
  therefore bundles that runtime in the game folder (`fnv/glibc/`, reached through `$ORIGIN`), so the game runs on any
  aarch64 distribution — including debloated ones like dArkOSen that ship no `/opt/glibc-2.42`. The launcher runs the
  game through the bundled loader with the bundle first in the library path (an existing `/opt/glibc-2.42/64` comes
  after it; both are the same 2.42), so the whole glibc family (libc, libm, libpthread, ...) stays 2.42-consistent. The bundled files are unmodified glibc 2.42; the C++ runtime is linked statically so nothing in the bundle
  needs symlinks (SD-card filesystems have none). See `setup/glibc-NOTICE.md` for the licensing.
- **Display and front end.** The console display means SDL uses the `kmsdrm` video driver, and EmulationStation
  (`emulationstation.service`) holds the DRM master, so it is stopped around the run and the game runs in its own
  systemd unit.

### Installing on a clone

Run `./build.sh` as above and choose **R36S clone** and **ArkOS** (or `./build.sh --device r36s --distro arkos`). It
builds the binary linked against the clone's glibc 2.42 runtime and writes the ArkOS launcher. Copy `output/` to
`roms/ports` (`roms2/ports` on a second card) as above, or copy it over ssh:

```sh
./build.sh --device r36s --distro arkos --deploy ark@<clone-ip>
```

which uses `/roms2/ports` if a second card is present, else `/roms/ports`. The clone's ssh user is typically `ark`.

### What the generated launcher handles

The launcher (`fnv/play.sh` and the ports entry) reads the ArkOS profile (`fnv/target.conf`, a copy of
`setup/targets/r36s-arkos.sh`), which sets up what the clone needs:

- `SDL_VIDEODRIVER=kmsdrm` — DRM/KMS console video (no Wayland on ArkOS).
- `LD_LIBRARY_PATH` with the bundled `fnv/glibc/` first (then `/opt/glibc-2.42/64/lib` where it exists) for the game
  only — the whole glibc family from one 2.42 runtime (the system's own programs keep the system glibc).
- `SDL_GAMECONTROLLERCONFIG_FILE` — points at ArkOS's PortMaster game-controller database so the "GO-Super Gamepad"
  maps correctly (A/B and Start/Select). Without it the pad comes up with swapped buttons.
- The ports entry runs the game in its own systemd unit, because EmulationStation is stopped around the run and would
  otherwise take a plain child process down with it. It is a system unit that runs as the same user
  (`sudo systemd-run --uid`, ArkOS's user has passwordless sudo), so no login session owns it. A user unit
  (`systemd-run --user`) is only the fallback: ArkOS's user systemd manager exists only while someone is logged in
  (over ssh, for example) and stops when the last login ends, which would close the game too.
- Graphics default to **Vulkan** here, with the system's multiarch folders (where the blob's Vulkan driver is) added
  after the glibc runtime. On the clone it is 3-32% faster than GLES (the RK3326's CPU pays more per GLES draw).
  Settings > Display > Renderer switches to GLES (next start).

Quit from the game menu, or hold the guide/menu button for 2 seconds. EmulationStation restarts when the game exits.

### ZyperOS on the R36S

Choose **R36S clone** and **ZyperOS** (`./build.sh --device r36s --distro zyperos`); copy `output/` to the card's
`Roms/Ports` and start **Fallout New Vegas** from the Ports shelf. ZyperOS has glibc 2.42 itself (no bundled runtime),
runs ports as root in a session of their own with its launcher stopped (no sudo or systemd needed), and drives the GPU
with Mesa's Panfrost, so the renderer is GLES (its SDL2 has no Vulkan). The controller mapping comes from PortMaster's
database (`/roms/ports/PortMaster/gamecontrollerdb.txt`). This profile is new and not yet confirmed on a unit by us
(issue #2: the game reached the world on ZyperOS 1.1.2 with the equivalent changes).

### andr36oid (DarkOs) on the R36S

andr36oid, the Android (LineageOS) build for the R36S, can start a dArkOS session (Debian 13 with EmulationStation)
at runtime; the game runs in that session. This is not a native Android version. Choose **R36S clone** and
**andr36oid (DarkOs)** (`./build.sh --device r36s --distro andr36oid-darkos`); copy `output/` to the card's `ports`
folder and start **Fallout New Vegas** from Ports in the dArkOS session (if it is not listed, restart the session: it
reads the ports folder when it starts). The game carries its own glibc 2.42 (Debian 13 has 2.41). It asks for Vulkan
and falls back to GLES, which is what the session offers today (its SDL2 has no Vulkan and its Mali driver is
GLES-only); a session update with Vulkan is picked up without a rebuild. The session's controller mapping has no
guide button, so quit from the game's menu.

## Fallout 3

`./build.sh` (or `build.bat`) builds Fallout 3 when you answer **2** to the first question (or pass `--game fo3`, or
the Fallout 3 folder). Everything else works as for New Vegas, with these differences:

- **Your copy:** Fallout 3 **Game of the Year Edition from Steam** (the current `Fallout3.exe`, from 2021). It has no
  Steam DRM wrapper, so Steamless is not used. The build checks the exe's hash and stops on any other exe (an older
  patch, GOG, a modified exe): the port's hooks are at that build's addresses. In Steam: right-click Fallout 3 >
  Properties > Installed Files > Verify integrity if the hash does not match.
- **Content:** the base game and all five DLC (Operation: Anchorage, The Pitt, Broken Steel, Point Lookout,
  Mothership Zeta), in the official load order.
- **Result:** `output/Fallout 3.sh` and `output/fo3/` (about 9 GB), next to New Vegas's files if you build both. Copy
  them to `roms/ports` like New Vegas's: `ports/Fallout 3.sh` and `ports/fo3/`. Settings and saves are in
  `fo3/docs/My Games/Fallout3/`.
- **Build:** without profile-guided optimisation (the profile is New Vegas's). The texture pack is about 2.7 GB.
- **Status:** newer and less tested than New Vegas. Tested: the main menu, a new game through the vault, Megaton
  and VATS on the RG35XX Pro (base game), and the main menu on an R36S clone with all DLC. Fallout 3 runs slower than
  New Vegas on the same device (its renderer draws hidden water, among other things).

## Skyrim

`./build.sh` (or `build.bat`) builds Skyrim when you answer **3** to the first question (or pass `--game tes5`, or the
Skyrim folder). Everything else works as for New Vegas, with these differences:

- **Your copy:** The Elder Scrolls V: Skyrim from Steam, the **2011 edition** (`TESV.exe` 1.9.32.0.8, the final patch;
  Legendary Edition is the same files) with Dawnguard, Hearthfire and Dragonborn. **Special Edition and Anniversary
  Edition do not work** (a different, 64-bit DirectX 11 game). Steamless removes the Steam DRM wrapper, as for New
  Vegas; the build checks the exe's hash and stops on any other exe. In Steam: right-click Skyrim > Properties >
  Installed Files > Verify integrity if the hash does not match.
- **Result:** `output/Skyrim.sh` and `output/skyrim/` (about 9 GB, voices included), next to the other games' files.
  Copy them to `roms/ports` like New Vegas's: `ports/Skyrim.sh` and `ports/skyrim/`. Settings and saves are in
  `skyrim/docs/My Games/Skyrim/`; the INI files are made on the first start from `Skyrim_default.ini` and the port's
  low preset.
- **Build:** -O2 with profile-guided optimisation from Skyrim play on the RG35XX Pro (`profiles/tes5.proftext`). The
  texture pack is about 2.7 GB; `Skyrim - Textures.bsa` is cut to its small levels (`Skyrim - Textures_s.bsa`) and the
  rest streams from the pack with a 32 MB budget. The build also adds the port's options to System > Settings >
  Display (Resolution, Interface Size, FPS Limit, FPS Counter, Draw Distance, Renderer, Extra Worker Thread) by
  patching the Journal menu from your `Skyrim - Interface.bsa` into `Data/Interface/quest_journal.swf` (made again on
  every build and update, so new options arrive with an update). A shader list (`profiles/tes5.glprograms.txt`: the
  game's shader hashes, found by a tour of every cell) goes in as `glprograms.txt`: with GLES the game compiles those
  shaders in the background from the main menu on, instead of while you play.
- **Renderer:** Vulkan on the R36S, GLES on the RG35XX Pro (Vulkan is GPU-bound there: ~19 vs ~24 fps in Riverwood).
  Settings > Display > Renderer changes it (next start). **Extra Worker Thread** runs the interface job on a helper
  thread; it measured no gain on either device and is off by default.
- **Status:** a newer, experimental port, playable with the lowest settings: about 17-30 fps on the RG35XX Pro
  (Mali blob) and 18-21 fps on an R36S clone (dArkOS, Vulkan), 640x480 interface with the world at 320x240. The first start takes
  about a minute to the main menu (the game reading its plugins). Tested: the
  main menu, saves with all DLC, combat, shouts, the map, voices. Known: the first shout after each start pauses
  briefly; the world map pans only from its corners.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| `WARNING: FalloutNV.exe hashes to ...` | The exe is not the pinned Steam/GOG 1.4.0.525 build. The build continues anyway (Steamless is tried, then the exe is used as-is), but a patched exe (4GB patcher, mod tools) may not work. Verify the game files in Steam/GOG. |
| Steamless produced no output | Wine Mono is missing. Run `WINEPREFIX=$PWD/wineprefix wine uninstaller` once and install Mono, or install your distro's `wine-mono`. |
| Compiler killed / out of memory | `FNV_JOBS=2 ./build.sh` |
| Windows problems | See [WINDOWS.md](WINDOWS.md), "Troubleshooting". |
| Fallout New Vegas is not in Ports | Check that `Fallout New Vegas.sh` is directly in `roms/ports` (not in a subfolder) and restart the device. |
| Black screen, back to the menu | Read `roms/ports/fnv/play.log` (and `play.out`). |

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

`build.sh` is short and each step is a separate block, so you can also run the steps by hand:

```sh
# from the repository folder, after build.sh has downloaded the tools (step 1)
export FNV_DECOMP=$PWD/fnv_decomp
cd recomp
../venv/bin/python -B tools/recomp.py --exe ../game/FalloutNV.exe --shards 64      # x86 -> C++ (out/recomp/)
../venv/bin/python -B tools/gen_import_table.py --exe ../game/FalloutNV.exe
cp port/pregen/*.inc out/recomp/
FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=a64gfx python3 -B tools/recomp_build_linux.py   # -> out/recomp/linux_aarch64_a64gfx/fnv_linux
```

The binary goes to `output/fnv/fnv_a64gfx` (`llvm-objcopy --strip-debug` makes it smaller). The texture and archive
steps are in `build.sh` under "texture pack and shrunk archives".

Using an AI assistant to fix a build: give it this README, `build.sh` and `AGENTS.md`. `AGENTS.md` is the project's
development log: it explains every part of the port, the build system and the device, and records how earlier problems
were solved.

## How it works

- `recomp/` is a fork of [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp) (MIT), which
  recompiles the game for the browser. This port adds the Linux host, the GLES renderer and the ARM work.
  - `recomp/tools/recomp.py`: the x86 → C++ lifter. It uses names and function boundaries from fnv_decomp.
  - `recomp/port/recomp/`: the runtime and platform layer.
    - `host_linux*.cpp`: process, window, input
    - `gfx_gles.cpp` and `gfx_d3dbc.cpp`: D3D9 → GLES 3, with a shader translator
    - `gfx_vk.cpp` and `gfx_vk_glsl.cpp`: D3D9 → Vulkan, reusing the translator's output. Each device profile picks
      the default renderer (`T_GFX_API` in `setup/targets/`, `T_GFX_API_TES5` for Skyrim): Vulkan on both the RG35XX Pro
      and the R36S clone (it halves the CPU cost of each draw call), GLES for Skyrim on the RG35XX Pro. The Display
      menu's Renderer option (port.ini `renderer=`) overrides the default, `FNV_GFX_API=gles|vulkan` overrides both;
      without the Mali blob's Vulkan driver (stock ROCKNIX with Panfrost) the port uses GLES. The
      first visit to an area stutters while shaders and pipelines compile; they are cached in `vkshaders/`.
    - `pal_*.cpp`: Win32, DirectSound, DirectShow and XInput emulation
    - `fnv_hooks.cpp`: game-specific fixes, the added menu options, and parallel scene culling (the game thread and
      two workers split the per-frame visibility walk, interiors included; `FNV_PCULL=0` turns it off);
      `fo3_hooks.cpp` and `tes5_hooks.cpp`: the same for Fallout 3 and Skyrim
  - `recomp/tools/recomp_build_linux.py`: the build (armhf, aarch64 and i686 targets; PGO and LTO options).
  - `recomp/tools/texpack/`: the ETC2 texture packer. `recomp/tools/mobile_archives.py` shrinks the archives.
- `scripts/device/`: the launcher, plus test and benchmark scripts that run on the device.
- `AGENTS.md`: the full development log. It records every measurement, dead end and design decision, and lists the
  optimisation ideas still open. Start there if you want to work on the port.

## Legal

Fallout: New Vegas is © Bethesda Softworks / ZeniMax. This project is not affiliated with or endorsed by them.
Nothing from the game is in this repository: no exe, no data, no recompiled code and no textures. Everything is
generated from a copy you own, on your machine. Do not share the generated `output/`, `game/`, `work/` or
`recomp/out/` folders: they contain the game, or code recompiled from it.

The code is MIT-licensed (`LICENSE`, `recomp/LICENSE`, and `recomp/NOTICE` for its scope). fnv_decomp is CC0. etcpak
is BSD-3. The Vulkan headers and SPIRV-Tools are Apache-2.0; glslang is BSD-3 (with parts under other permissive
licences). Steamless (CC BY-NC-ND 4.0) is downloaded and run by the script but not redistributed.
