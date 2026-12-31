// glibc_x64_compat.h: forced into every x86_64 FNV_X64_VK=1 build (tools/recomp_build_linux.py). Math functions whose
// newest symbol version is younger than a test PC's glibc (cosh/sinh 2.44, acosf/sqrtf 2.43) bound to their first
// version, which every glibc has: the PC build then also runs one release behind the build PC.
#if defined(__x86_64__) && defined(__linux__)
__asm__(".symver cosh,cosh@GLIBC_2.2.5");
__asm__(".symver sinh,sinh@GLIBC_2.2.5");
__asm__(".symver acosf,acosf@GLIBC_2.2.5");
__asm__(".symver sqrtf,sqrtf@GLIBC_2.2.5");
#endif
