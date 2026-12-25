# Target profile: R36S-style clone (Rockchip RK3326, Mali-G31 MP2) on ArkOS, Mali blob driver.
# build.sh reads it to build and install; it is also copied to fnv/target.conf, which the launcher (play.sh and the
# ports entry) reads on the device. Plain sh assignments only. setup/targets/README.md explains every variable.
T_DEVICE_NAME="R36S clone (Rockchip RK3326)"
T_DISTRO_NAME="ArkOS"
T_GLIBC="/opt/glibc-2.42/64/lib"            # ArkOS's glibc is 2.30: the binary links against a bundled 2.42 runtime
                                            # (fnv/glibc/, reached via $ORIGIN); /opt still wins when present
T_PORTS_DIRS="/roms2/ports /roms/ports"     # second card first
T_FRONTEND_STOP="sudo systemctl stop emulationstation.service"   # it holds the DRM master and RAM
T_FRONTEND_START="sudo systemctl start emulationstation.service"
# a system unit running as this user (ArkOS's user has passwordless sudo): no login session owns it. A user unit would
# live in the user systemd manager, which exists only while someone is logged in (ES is a system service, the user
# does not linger) and stops when the last login ends, taking the game with it (an ssh drop did, 2026-12-25)
T_DETACH='sudo -n systemd-run --unit=fnv-play --collect --uid=$(id -u) --gid=$(id -g)'
T_DETACH_RESET="sudo -n systemctl reset-failed fnv-play.service"
# no sudo: a user unit, when a user manager exists
T_DETACH_FALLBACK="systemd-run --user --unit=fnv-play --collect"
T_DETACH_FALLBACK_RESET="systemctl --user reset-failed fnv-play.service"
T_VIDEO_ENV='XDG_RUNTIME_DIR=/run/user/$(id -u) SDL_VIDEODRIVER=kmsdrm'   # DRM/KMS console, no Wayland
T_GFX_API=vulkan                            # +3..32% over GLES here (GLES is renderer-bound on the RK3326, 2026-12-16)
T_VK_LIBPATH="/usr/lib/aarch64-linux-gnu:/lib/aarch64-linux-gnu"   # the GPU driver (Vulkan ICD, EGL/GLES), not on the /opt loader's path
# the "GO-Super Gamepad" mapping (A/B, Start/Select) comes from PortMaster's database
T_PAD_DBS="/opt/system/Tools/PortMaster/gamecontrollerdb.txt /opt/system/Tools/PortMaster/knulli/gamecontrollerdb.txt /opt/system/Tools/PortMaster/batocera/gamecontrollerdb.txt"
