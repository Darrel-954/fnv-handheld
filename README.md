# Fallout: New Vegas on the RG35XX Pro (and other H700 handhelds)

A native port of Fallout: New Vegas to ARM Linux handhelds running ROCKNIX. It runs as a **static recompilation**:
your copy of `FalloutNV.exe` is translated to C++ on your PC and compiled for the handheld. Windows, Direct3D 9,
DirectSound and the rest are replaced by a small platform layer (SDL2, OpenGL ES 3, the system's audio). It uses no
emulator and no Wine on the device.

**This repository contains no part of the game.** You need your own Steam copy of Fallout: New Vegas. A script turns it
into a folder you copy to the SD card. Everything it generates stays on your machine.

| | |
| --- | --- |
| Tested device | Anbernic RG35XX Pro (Allwinner H700, Mali-G31, 1 GB RAM), ROCKNIX with its 64-bit userland |
| Graphics driver | Mali blob (full speed, needs a custom ROCKNIX build, see below) or Mesa Panfrost (stock ROCKNIX, same binary, roughly half the frame rate) |
| Frame rate (Mali blob) | 20-30 fps outdoors at 640x480 with the built-in low preset, ~24 in busy interiors, ~29 on the Strip |
| Content | Base game and all DLC (Dead Money, Honest Hearts, Old World Blues, Lonesome Road, Gun Runners' Arsenal, Courier's Stash), sound, voices, music, radio, controller with rumble |
| Missing | Video playback (Bink intro videos are skipped). Mods are untested (plugins only, no script extenders). |

## Use the Mali blob driver for playable frame rates

The game runs best on Arm's **Mali blob** GPU driver. Stock ROCKNIX images for the H700 ship only the open-source
Mesa **Panfrost** driver. The port runs on Panfrost too (one binary works with either driver, nothing to choose at
build time), but at roughly half the frame rate:

| Scene (same device, same build) | Panfrost | Mali blob |
| --- | --- | --- |
| Goodsprings, facing a building | 11.8 fps | 21.6 fps |
| Prospector Saloon (interior) | 9.3 fps | 24.4 fps |
| Open Mojave | 16.6 fps | 26.3 fps |

The H700's Mali-G31 has no AFBC, which the blob assumes is there, so the blob does not work on these devices without
fixes. **[Knifethrower/h700-mali-wayland](https://github.com/Knifethrower/h700-mali-wayland)** provides them:
- two `mali_kbase` kernel patches;
- a small library that keeps the blob off AFBC;
- the CMA heap setting for window buffers.

To use the blob, **build your own ROCKNIX image for your device with those fixes**, following "Importing it into a
ROCKNIX build" in that project's README. Its `tools/device/route_r.sh` can also switch a running device to the blob
for a test without building an image. This port was developed on such a custom image. Keep zram swap enabled either
way (see Memory below).

Other H700 devices (RG35XX Plus/H/SP/2024, RG40XX, RG CubeXX, RG34XX) should work the same, but only the Pro has been
tested. The game folder takes about 9 GB on the games partition.

## Requirements (build PC)

- x86-64 Linux, or Windows 10/11 with WSL (see [Building on Windows](#building-on-windows)). **16 GB RAM**
  recommended; the script runs one compile job per ~1.5 GB of RAM. ~20 GB free disk.
- Fallout: New Vegas from **Steam**, installed and unmodified (version 1.4.0.525, the only Steam version). The script
  checks the exe's hash before doing anything.
- Packages:
  - Arch: `clang lld llvm python git curl unzip xz wine zlib`
  - Debian/Ubuntu: `clang lld llvm python3 python3-venv git curl unzip xz-utils wine zlib1g-dev`
  - Fedora: `clang lld llvm python3 git curl unzip xz wine zlib-devel`
- clang with C++17. Tested with clang 18 (Ubuntu 24.04, the WSL default) and clang 23.
- **Wine with Wine Mono** (.NET for Steamless). A fresh Wine prefix asks to install Wine Mono the first time: accept.
  On Arch, `wine-mono` installs it system-wide.

The script downloads the Arm GNU toolchain 15.2, [Steamless](https://github.com/atom0s/Steamless) 3.1.0.5,
[fnv_decomp](https://github.com/momusdigital/fnv_decomp), [etcpak](https://github.com/wolfpld/etcpak), Python's
`capstone`, and Debian's arm64 SDL2/EGL/GLES packages (for linking only; the device uses its own).

## Build

```sh
git clone <this repository> fnv-handheld
cd fnv-handheld
setup/build.sh "$HOME/.local/share/Steam/steamapps/common/Fallout New Vegas"
```

Pass your own Steam library path if the game is elsewhere. The script runs these steps; a rerun skips any that are
already done:

1. Downloads the tools above into git-ignored folders (`toolchains/`, `dl/`, `venv/`, `fnv_decomp/`, `sysroot-*`).
2. Copies `FalloutNV.exe` and removes the Steam DRM wrapper from the copy with Steamless (under Wine). Your Steam
   install is only read, never modified.
3. Recompiles the exe to C++ (`recomp/out/`, ~300 MB) and builds the aarch64 binary (~5-15 min).
4. Converts every texture to ETC2, which the Mali GPU reads natively (`work/textures.etc2pack`, ~1.8 GB, 20-60 min).
   It also writes smaller copies of the base game's texture and sound archives (`work/mobile/`).
5. Assembles `dist/`:
   - `dist/fnv/`: the game folder (binary, game data, texture pack, launcher script)
   - `dist/Fallout New Vegas.sh`: the entry for the ports menu

Options: a second argument sets the output folder (it can be the mounted SD card); `FNV_JOBS=4` limits compile jobs;
`FNV_SKIP_DATA=1` builds only the binary.

### Building on Windows

`setup\build.bat` runs the same build in WSL (Windows Subsystem for Linux). It has not been tested on Windows yet:
please report problems.

1. Install WSL with Ubuntu once. In an administrator PowerShell, run `wsl --install -d Ubuntu`, restart Windows, then
   open Ubuntu from the Start menu and create a user.
2. Get this repository: `git clone <this repository>`, or download it as a ZIP and extract it.
3. Double-click `setup\build.bat`. It finds the game in the default Steam library
   (`C:\Program Files (x86)\Steam\steamapps\common\Fallout New Vegas`), or asks for the folder. You can also run
   it from a command prompt: `setup\build.bat "D:\SteamLibrary\steamapps\common\Fallout New Vegas"`.

The batch file installs the build packages in Ubuntu (`apt-get`; no password needed). It copies the sources to
`~/fnv-handheld-build` inside WSL, because compiling on the Windows drive is several times slower. It runs Steamless on
Windows itself, so Wine is not needed, and writes the result to `dist\` in the repository folder. `FNV_JOBS` and
`FNV_SKIP_DATA` set in the command prompt (`set FNV_JOBS=2`) are passed on. WSL's virtual disk grows by about 15 GB:
delete `~/fnv-handheld-build` in Ubuntu afterwards to free that space.

WSL gets half of the PC's RAM by default, so a 16 GB PC builds with about 4 jobs. That is slower but works. To give
WSL more, create `%UserProfile%\.wslconfig` with `[wsl2]` and `memory=12GB` on the next line, then run `wsl --shutdown`.

Then copy `dist\` to the device as described in the next section (the SD card or the network share).

## Install on the device

Two things go into the `roms/ports` folder of the device's games partition:

```
dist/fnv/                   ->  roms/ports/fnv/
dist/Fallout New Vegas.sh   ->  roms/ports/Fallout New Vegas.sh
```

Choose one way to copy them (8.5 GB):

- **SD card in the PC.** This works when the games partition is a second SD card formatted as exFAT, which Windows,
  macOS and Linux can all write. ROCKNIX's own games partition on the system card is ext4: Linux can write it (as
  root), Windows cannot.
- **Network share (Windows).** On the device, connect to Wi-Fi and turn on Samba in Network Settings (it is off by
  default). In Explorer, open `\\<device IP>\games-roms\ports` and sign in as `root` with the root password. That
  password is `rocknix` unless you changed it; Network Settings shows it.
- **rsync over SSH (Linux).** Turn on SSH in Network Settings (it is off by default), then run:
  ```sh
  rsync -rt --info=progress2 dist/ root@<device IP>:/storage/roms/ports/
  ```
  Enter the root password when asked (`rocknix` unless you changed it). Use `-rt`, not `-a`: exFAT has no owners or
  permissions, so `-a` prints an error for every file and ends with exit code 23 (the copy itself still works).

Refresh the game list (or restart EmulationStation) and start **Fallout New Vegas** from Ports. The first start takes
about a minute to reach the main menu, and new areas are slower the first time while the shader cache fills.

To keep your saves, back up `roms/ports/fnv/docs/` before you replace the folder.

### Controls and settings

- The game's own controller support is used: prompts, analog movement and rumble. The face buttons follow the labels
  printed on the device.
- **Quit**: from the game's menu, or hold the Menu/guide button for 2 seconds.
- **Settings > Display** has options added by the port:
  - **Image Space**: post-processing; "menus only" by default.
  - **Interior Lighting**: Fast or Full. Fast caps the lights per object and gives +40% in lit interiors.
  - **Draw Distance**: Full, Far, Medium or Near.
  - **FPS Cap**: 20, 30 or 60.
  - **FPS Counter**: on or off.
- Settings and the port's options are saved in `fnv/docs/My Games/FalloutNV/` (`Fallout.ini`, `port.ini`). Saves are
  in `Saves/` there.
- A built-in low graphics preset (480x360 internal resolution, short draw distances) is applied unless you change a
  setting in the menu.
- Log files: `fnv/play.log` and `fnv/play.out`.

### Memory

The game is tight on a 1 GB device: ROCKNIX's zram swap must stay enabled. The port starts the game's own memory
cleanup at 700 MB and stops EmulationStation while you play (it restarts when you quit).

## Troubleshooting

| Problem | What to do |
| --- | --- |
| `FalloutNV.exe is not the Steam 1.4.0.525 exe` | Verify the game files in Steam (a modded or 4GB-patched exe is not supported; patch tools such as FNV 4GB Patcher replace it). |
| Steamless produced no output | Wine Mono is missing. Run `WINEPREFIX=$PWD/wineprefix wine uninstaller` once and install Mono, or install your distro's `wine-mono`. |
| Compiler killed / out of memory | `FNV_JOBS=2 setup/build.sh ...` (Windows: `set FNV_JOBS=2`, then `setup\build.bat ...`) |
| Windows: "WSL is not installed" / "no Linux distribution" | `wsl --install -d Ubuntu`, restart, open Ubuntu once. |
| Windows: Steamless produced no output | Your antivirus may have removed `Steamless.CLI.exe` from `%TEMP%\fnv-steamless`: allow it, or run Steamless yourself on a copy of `FalloutNV.exe` and put the `.unpacked.exe` in `~/fnv-handheld-build/game/FalloutNV.exe` inside WSL. Steamless needs .NET Framework 4.x, which Windows 10/11 include. |
| Black screen, back to the menu | Read `fnv/play.log` (and `play.out`) on the device. |

## How it works

- `recomp/` is a fork of [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp) (MIT), which
  recompiles the game for the browser. This port adds the Linux host, the GLES renderer and the ARM work.
  - `recomp/tools/recomp.py`: the x86 → C++ lifter. It uses names and function boundaries from fnv_decomp.
  - `recomp/port/recomp/`: the runtime and platform layer.
    - `host_linux*.cpp`: process, window, input
    - `gfx_gles.cpp` and `gfx_d3dbc.cpp`: D3D9 → GLES 3, with a shader translator
    - `pal_*.cpp`: Win32, DirectSound, DirectShow and XInput emulation
    - `fnv_hooks.cpp`: game-specific fixes and the added menu options
  - `recomp/tools/recomp_build_linux.py`: the build (armhf, aarch64 and i686 targets; PGO and LTO options).
  - `recomp/tools/texpack/`: the ETC2 texture packer. `recomp/tools/mobile_archives.py` shrinks the archives.
- `scripts/device/`: the launcher, plus test and benchmark scripts that run on the device.
- `AGENTS.md`: the full development log. It records every measurement, dead end and design decision, and lists the
  optimisation ideas still open. Start there if you want to work on the port.

## Legal

Fallout: New Vegas is © Bethesda Softworks / ZeniMax. This project is not affiliated with or endorsed by them.
Nothing from the game is in this repository: no exe, no data, no recompiled code and no textures. Everything is
generated from a copy you own, on your machine. Do not share the generated `dist/`, `game/`, `work/` or
`recomp/out/` folders.

The code is MIT-licensed (`LICENSE`, `recomp/LICENSE`, and `recomp/NOTICE` for its scope). fnv_decomp is CC0. etcpak
is BSD-3. Steamless (CC BY-NC-ND 4.0) is downloaded and run by the script but not redistributed.
