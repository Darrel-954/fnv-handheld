# Target profile: R36S (Rockchip RK3326, Mali-G31 MP2) on andr36oid's dArkOS session: the Android (LineageOS) build
# for the R36S can start a dArkOS session (a Debian 13 chroot running EmulationStation) at runtime. Not a native
# Android build of the game: the game runs inside that Linux session.
# build.sh reads it to build and install; it is also copied to fnv/target.conf, which the launcher (play.sh and the
# ports entry) reads on the device. Plain sh assignments only. setup/targets/README.md explains every variable.
# Tested 2026-12-24 (andr36oid on LineageOS 11, kernel 5.10.272): GLES, ALSA audio, the pad, saves.
T_DEVICE_NAME="R36S clone (Rockchip RK3326)"
T_DISTRO_NAME="andr36oid (DarkOs)"
T_GLIBC="/opt/glibc-2.42/64/lib"            # Debian 13's glibc is 2.41: the bundled 2.42 runtime (fnv/glibc/, via $ORIGIN),
                                            # the same build as ArkOS's
T_PORTS_DIRS="/roms/ports /run/andr36oid-shared-roms/ports"
T_FRONTEND_STOP=""                          # no systemd; EmulationStation hands the screen over while a port runs
T_FRONTEND_START=""
T_DETACH=""                                 # the session's port launcher waits for the port: run in the foreground
T_DETACH_RESET=""
T_VIDEO_ENV='SDL_VIDEODRIVER=kmsdrm XDG_RUNTIME_DIR=/run/user/$(id -u)'   # DRM/KMS, no Wayland; play.sh makes the runtime folder if needed
# Vulkan by default, GLES the automatic fallback. Today the session's SDL2 has no KMSDRM Vulkan surface and its Mali
# blob (r13p0) is GLES-only, so the game falls back to GLES at once; a session update that ships both picks Vulkan
# with no change here. (The clone's g29p1 Vulkan blob does not run on this kernel: vkCreateDevice fails.)
T_GFX_API=vulkan
T_VK_LIBPATH="/usr/lib/aarch64-linux-gnu:/lib/aarch64-linux-gnu"   # the GPU driver (EGL/GLES, a Vulkan ICD), not on the bundled loader's path
# the "GO-Super Gamepad" mapping of the session (it has no guide button: quit from the game's menu)
T_PAD_DBS="/opt/inttools/gamecontrollerdb.txt /opt/mvem/controls/gamecontrollerdb.txt"
