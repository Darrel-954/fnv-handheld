# Building on Windows

The build runs on Linux tools. On Windows, `build.bat` runs the same build inside **WSL** (Windows Subsystem for
Linux), a Linux environment that is part of Windows 10 and 11. You set WSL up once. After that you only use
`build.bat`, and the result lands in a normal Windows folder.

> This route has not been tested on a real Windows PC yet. If something fails, please report it with the messages
> from the build window.

## What you need

- Windows 11, or Windows 10 version 2004 or newer (Settings > System > About shows the version).
- **Virtualization enabled** in the PC's BIOS/UEFI (usually called Intel VT-x, AMD-V or SVM). Most PCs have it on.
  Task Manager > Performance > CPU shows "Virtualization: Enabled".
- **16 GB of RAM** recommended. 8 GB works, but the build is slower.
- **About 30 GB of free space on C:**. WSL's Linux disk grows by about 15 GB during the build, and the result is about
  9 GB.
- Fallout: New Vegas, Fallout 3 (Game of the Year Edition) or Skyrim (the 2011 edition, not Special Edition) installed
  from **Steam**, unmodified (New Vegas from GOG also works).

## 1. Install WSL (once)

1. Right-click the Start button and open **Terminal (Admin)** or **Windows PowerShell (Admin)**.
2. Run:
   ```
   wsl --install -d Ubuntu
   ```
3. Restart Windows when it asks.
4. Open **Ubuntu** from the Start menu. The first start takes a minute. It then asks for a new UNIX username and
   password: pick any (the password is only for Ubuntu itself; the build never asks for it). Close the window when
   you see the `$` prompt.

If `wsl --install` says WSL is already installed, run `wsl --install -d Ubuntu` anyway: the build needs a Linux
distribution, and Ubuntu is the one it is tested with (any Debian-based one works).

`build.bat` does not use WSL's default distribution (that may be one without apt-get, such as Docker Desktop's). It
uses the one named `Ubuntu`, else the first `Ubuntu-...` (the Microsoft Store versions, e.g. `Ubuntu-24.04`) or
`Debian` one, and shows which in its first lines. To pick another one with apt-get, run
`set FNV_WSL_DISTRO=<name>` in a command prompt (`wsl -l -v` lists the names), then `build.bat` from that prompt.

If `wsl` itself fails with "Catastrophic failure" (`E_UNEXPECTED`), update WSL: `wsl --shutdown`, then
`wsl --update`.

## 2. Get this repository

Download it as a ZIP (the green **Code** button on GitHub > Download ZIP) and extract it, for example to
`C:\fnv-handheld`. Or, with Git for Windows, run `git clone <this repository> C:\fnv-handheld`.

Avoid a folder synced by OneDrive (such as Documents or Desktop): OneDrive slows the build down and may upload
the 9 GB result.

## 3. Run the build

Double-click **`build.bat`** in that folder.

1. It asks which game you are building: type 1 for Fallout: New Vegas, 2 for Fallout 3 or 3 for Skyrim, then Enter.
   Then it asks where the game is installed. If it found the game in your Steam library, press Enter to use that.
   Otherwise, in Steam, right-click the game > **Manage** > **Browse local files**, copy the path from Explorer's
   address bar, paste it into the window (right-click pastes) and press Enter.
2. It installs the build tools in Ubuntu (clang, Python and a few others). This needs no password.
3. It builds. This takes about 20-60 minutes, depending on the PC (reading the game from the Windows drive and
   writing the 8 GB result back are slower from WSL than on Linux). The window shows each step (`==> ...`) and progress
   lines within the long ones, but some parts stay quiet for several minutes (downloading the toolchain, recompiling
   the exe, the texture pack): the build is still working as long as no prompt has come back. You can close it at any
   point and run `build.bat` again later: finished steps are skipped.
4. When it is done, it opens the `output` folder. Copy its contents to the SD card as described in README.md, "Copy to
   the SD card".

From a command prompt you can also pass the folder: `build.bat "D:\SteamLibrary\steamapps\common\Fallout New Vegas"`
(the game is then known from the folder; `set FNV_BUILD_GAME=fo3` or `tes5` also answers the first question).
Fallout 3's result is `output\Fallout 3.sh` and `output\fo3`, Skyrim's `output\Skyrim.sh` and `output\skyrim`.

### What happens inside

- `build.bat` copies the sources into Ubuntu (`~/fnv-handheld-build`): compiling directly on the Windows drive is
  several times slower.
- The Linux build script (`build.sh`, the same one Linux users run) reads the game from your Steam folder. Your Steam
  install is only read, never changed.
- Steamless, which removes the Steam DRM from a copy of `FalloutNV.exe` or `TESV.exe` (Fallout 3 has none), runs as a
  normal Windows program from your temp folder.
- The result is written to `output\` in the repository folder.

## Memory

WSL gets half of the PC's RAM by default. The build runs one compile job per ~1.5 GB, so a 16 GB PC builds with about
4 jobs. To give WSL more, create a text file `C:\Users\<you>\.wslconfig` with:

```
[wsl2]
memory=12GB
```

then run `wsl --shutdown` in a command prompt and start `build.bat` again.

If the build stops with "Killed" or out-of-memory errors, use fewer jobs: in a command prompt, run `set FNV_JOBS=2`,
then `build.bat` from the same prompt.

## Free the space afterwards

The build keeps its downloads and intermediate files in Ubuntu so that a rebuild is fast. When you no longer need
them, delete them in a command prompt:

```
wsl rm -rf ~/fnv-handheld-build
```

WSL's virtual disk file does not shrink by itself. To get the space back on C:, see Microsoft's "How to manage WSL
disk space" page (`wsl --manage Ubuntu --set-sparse true`, or remove Ubuntu entirely with
`wsl --unregister Ubuntu` if you do not use it for anything else).

## Copying to the SD card from Windows

Windows can write the card when the `roms` folder is on an **exFAT** partition: typically a second SD card for games.
Put it in the PC and copy the two items from `output` into `roms\ports` in Explorer.

ROCKNIX's own games partition on the system card is **ext4**, which Windows cannot write. If you have only one card,
copy over Wi-Fi instead, still by hand:

1. On the device, in Network Settings: connect to Wi-Fi, turn on **Samba**, and note the device's IP address. The root
   password is `rocknix` unless you changed it.
2. In Explorer's address bar, type `\\<device IP>\games-roms` and sign in as `root` with that password.
3. Copy the two items from `output` into the `ports` folder there. 9 GB over Wi-Fi takes a while (10-30 minutes).

## Troubleshooting

| Problem | What to do |
| --- | --- |
| "WSL is not installed" or "no Linux distribution" | Do step 1 again. Open Ubuntu once from the Start menu before running `build.bat`. |
| `wsl --install` fails with 0x80370102 or mentions virtualization | Turn on virtualization in the BIOS/UEFI (see "What you need"). |
| "Steamless produced no output" | Your antivirus may have removed `Steamless.CLI.exe` from `%TEMP%\fnv-steamless`. Allow it and run `build.bat` again. Steamless also needs the .NET Framework 4.x, which Windows 10 and 11 include. |
| "FalloutNV.exe is not the Steam 1.4.0.525 exe", or the Fallout 3 / Skyrim exe hash does not match | Verify the game files in Steam. Patched exes (4GB patcher, mod tools) are not supported; Skyrim must be the 2011 edition, not Special Edition. |
| `bad interpreter`, or bash choking on a line ending (`set -euo pipefail\r`) | The scripts were edited with a Windows tool (PowerShell `Set-Content`, Notepad). Run `sed -i 's/\r$//' build.sh setup/*.sh`, or re-check them out with git: `.gitattributes` keeps every script LF. |
| "this WSL distribution has no apt-get" | Your default WSL distribution is not Debian-based. Install Ubuntu (step 1) and make it the default: `wsl --set-default Ubuntu`. |
| `WSL_E_DISTRO_NOT_FOUND` ("no distribution with that name") although `wsl -l -v` lists it | A WSL service hiccup: the distribution answers one call and not the next. `build.bat` and `update.bat` try again up to 3 times on their own. If it keeps failing, run `wsl --shutdown` and start again, or build from the distribution's own terminal: `sudo bash setup/wsl.sh deps`, then `bash setup/wsl.sh build "<game folder>" "<out folder>"` from the repository folder (`/mnt/c/...`). That also shows the device and distribution dialogs. |
| The window closes at once | Run `build.bat` from a command prompt to see the message. |

For anything else, see README.md, "Troubleshooting" and "If the build breaks".
