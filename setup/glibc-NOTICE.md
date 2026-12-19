# Bundled runtime licensing (fnv/glibc/)

The R36S-clone build carries its own C++/C runtime in the game folder (`glibc/lib`, `glibc/lib64`) because the binary
is built against glibc 2.42 while some target distributions ship much older ones. The files are copied unmodified
from the Arm GNU Toolchain 15.2.Rel1 sysroot that `build.sh` downloads:

- `ld-linux-aarch64.so.1`, `libc.so.6`, `libm.so.6`, `libpthread.so.0`, `libdl.so.2`, `librt.so.1`,
  `libresolv.so.2` — GNU C Library (glibc) 2.42, **LGPL-2.1 or later**. Complete source:
  <https://ftp.gnu.org/gnu/glibc/> (glibc 2.42); the sysroot build corresponds to the Arm toolchain release's glibc.
  Written offer: the same sources are available from the GNU FTP site above for at least three years from
  distribution; contact the repository maintainer if a copy is needed sooner.
The C++ runtime is linked statically into the binary (GCC runtime library, **GCC Runtime Library Exception**,
<https://gcc.gnu.org/>), so no third-party C++ file ships here; SD-card filesystems also carry no symlinks, which the
versioned libstdc++ soname would need.

Nothing in this folder is derived from Fallout: New Vegas; it is third-party runtime code shipped so the game runs on
distributions whose system glibc is too old, without touching anything outside the game folder. On distributions that
do ship a compatible `/opt/glibc-2.42` (ArkOS proper), the launcher's library path still prefers it and the bundle is
only a fallback.