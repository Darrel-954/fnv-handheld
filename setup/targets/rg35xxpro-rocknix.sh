# Target profile: Anbernic RG35XX Pro (Allwinner H700, Mali-G31) on ROCKNIX with the Mali blob driver.
# build.sh reads it to build and install; it is also copied to fnv/target.conf, which the launcher (play.sh and the
# ports entry) reads on the device. Plain sh assignments only. setup/targets/README.md explains every variable.
T_DEVICE_NAME="RG35XX Pro (Allwinner H700)"
T_DISTRO_NAME="ROCKNIX with the Mali blob (rocknix-h700-mali image)"
T_GLIBC=""                                  # the system glibc is new enough
T_PORTS_DIRS="/storage/roms/ports"
T_FRONTEND_STOP="systemctl stop essway.service"      # EmulationStation (Sway keeps running): 183 MB the game needs
T_FRONTEND_START="systemctl start essway.service"
T_DETACH="systemd-run --unit=fnv-play --collect"
T_DETACH_RESET="systemctl reset-failed fnv-play.service"
T_VIDEO_ENV='XDG_RUNTIME_DIR=/var/run/0-runtime-dir WAYLAND_DISPLAY=wayland-1 SDL_VIDEODRIVER=wayland'
T_GFX_API=vulkan                            # halves the renderer thread's per-draw cost (2026-12-17); gles is the fallback
T_GFX_API_TES5=gles                       # Skyrim: GLES (Vulkan is GPU-bound here: Riverwood ~19 vs ~24 fps, 2026-12-25)
T_VK_LIBPATH=""
T_PAD_DBS=""                                # the binary's built-in mapping fits the H700 pad
