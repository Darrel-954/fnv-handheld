# Target profile: R36S (Rockchip RK3326, Mali-G31 MP2) on ZyperOS (1.1.1 and later), Mesa Panfrost driver.
# build.sh reads it to build and install; it is also copied to fnv/target.conf, which the launcher (play.sh and the
# ports entry) reads on the device. Plain sh assignments only. setup/targets/README.md explains every variable.
# From ZyperOS's tree (github.com/tarikbc/ZyperOS: sd/zyperos/launch.sh, res/portmaster/control.txt,
# plastron/buildroot/configs/r36s_defconfig) and issue #2; not yet run on a ZyperOS unit by us.
T_DEVICE_NAME="R36S clone (Rockchip RK3326)"
T_DISTRO_NAME="ZyperOS"
T_GLIBC=""                                  # Buildroot glibc 2.42 at /lib: the system loader, no bundled runtime
# the system card's Roms/Ports is /roms/ports; a second card (mounted at /mnt/SDCARD2) keeps ports directly under
# its root (/mnt/SDCARD2/ports, issue #4). First entry wins for the build's printed copy path and --deploy.
T_PORTS_DIRS="/mnt/SDCARD2/ports /mnt/SDCARD2/roms/ports /mnt/SDCARD2/ROMS/Ports /roms/ports"
# ZyperOS's launch.sh ends its launcher (Diatom) before a port, runs the port's script in a session of its own
# (setsid) as root, and starts the launcher again when it ends: nothing to stop or detach, no sudo or systemd
T_FRONTEND_STOP=""
T_FRONTEND_START=""
T_DETACH=""
T_DETACH_RESET=""
T_DETACH_FALLBACK=""
T_DETACH_FALLBACK_RESET=""
T_VIDEO_ENV='SDL_VIDEODRIVER=kmsdrm'        # SDL2 on KMSDRM with OpenGL ES; play.sh makes a runtime folder if needed
T_GFX_API=gles                              # SDL2 is built without Vulkan there, and PanVK does not run on Bifrost
T_VK_LIBPATH=""                             # the system loader already searches /usr/lib (Mesa behind libglvnd)
# PortMaster's database, as ZyperOS's control.txt sets it for every port
T_PAD_DBS="/roms/ports/PortMaster/gamecontrollerdb.txt"
