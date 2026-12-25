# Target profiles

One file per device and distribution: `<device>-<distro>.sh`. `build.sh` lists the devices, then the distributions
that have a profile for the chosen device. To support another distribution (or device), copy the closest profile, give
it a new name and adjust the values below; nothing else in the repository needs to change.

The file is read twice: by `build.sh` on the PC (to build the binary and to install), and on the device, where it is
copied as `fnv/target.conf` (`fo3/`, `skyrim/` for the other games) and read by the game folder's `play.sh` and its
ports entry. Use plain sh
assignments only (no bash features, no commands run at load time).

| Variable | Meaning |
| --- | --- |
| `T_DEVICE_NAME`, `T_DISTRO_NAME` | Names shown in the menu. |
| `T_GLIBC` | Empty if the distribution's glibc is 2.42 or newer. Otherwise the folder of a newer glibc on the device (its `ld-linux-aarch64.so.1` and libraries): the binary is linked against it and runs with it first in `LD_LIBRARY_PATH`. Profiles with different values get separate builds. |
| `T_PORTS_DIRS` | Ports folders on the device, tried in order by `--deploy` (the first that exists is used). |
| `T_FRONTEND_STOP`, `T_FRONTEND_START` | Commands that stop the frontend before the game and start it afterwards (it holds RAM, and on a console display the screen). Empty: leave it running. |
| `T_DETACH` | Command prefix that runs `play.sh` away from the frontend (so stopping the frontend does not stop the game), such as `systemd-run --unit=fnv-play --collect`. Empty: the ports entry runs `play.sh` directly. |
| `T_DETACH_RESET` | Run before `T_DETACH` (clears a failed unit of the same name). Optional. |
| `T_DETACH_FALLBACK`, `T_DETACH_FALLBACK_RESET` | Used when `T_DETACH` fails, such as a `systemd-run --user` with no user systemd manager (no login session). Optional. |
| `T_VIDEO_ENV` | Environment for SDL's display: `SDL_VIDEODRIVER=wayland` with the compositor's `XDG_RUNTIME_DIR`/`WAYLAND_DISPLAY`, or `SDL_VIDEODRIVER=kmsdrm` on a console. Expanded on the device, so `$(id -u)` works. |
| `T_GFX_API` | Default renderer: `gles` or `vulkan` (the in-game Display > Renderer choice wins; `FNV_GFX_API` set by the user wins over both). |
| `T_GFX_API_TES5` | Optional: Skyrim's renderer when it should differ from `T_GFX_API` (empty: `T_GFX_API`). |
| `T_VK_LIBPATH` | Extra library folders added after `T_GLIBC` (where the system GPU driver lives: the Vulkan ICD and the GLES/EGL libraries). Used for both renderers. |
| `T_PAD_DBS` | SDL game-controller databases tried in order; the first that exists is used. Empty: the built-in mapping. |

## Starting settings

`<device>-<distro>.settings/` (optional) holds the settings a new install starts with, copied by `build.sh` into
`fnv/docs/My Games/FalloutNV/`: `FalloutPrefs.ini.port` (the game's settings as saved from its menus; the port reads
it ahead of the low graphics preset) and `port.ini` (the port's Settings > Display options). They are copies of the
files on the tested device. An installed game keeps its own: `--deploy` never overwrites `docs/`.

Fallout 3 reads `<device>-<distro>.fo3.settings/` the same way, into `fo3/docs/My Games/Fallout3/` (so far only
`port.ini`: the same options as New Vegas without the Strip draw distance; Image Space has no switch in Fallout 3).
Skyrim reads `<device>-<distro>.tes5.settings/` (into `skyrim/docs/My Games/Skyrim/`; none exist yet: Skyrim's INI
files come from `Skyrim_default.ini` and the port's low preset on the first start). The profile itself
(`<device>-<distro>.sh`) is shared by all three games.

