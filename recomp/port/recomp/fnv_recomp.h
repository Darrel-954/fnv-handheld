// Machine state and calling convention for the whole-game recompiler (tools/recomp.py, docs/RECOMP.md).
// Every original function 0xXXXXXXXX becomes `void f_XXXXXXXX(FnvCpu& s)`. Guest memory is host memory at the
// original addresses (native: the process address space; wasm32: linear memory from 0), guest stacks included, so a
// guest pointer is used directly. The same generated code builds for native x86 (clang-cl) and for Emscripten.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>

struct FnvCpu
{
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    int zf, sf, cf, of, pf, df;
    int c0, c2, c3;                  // x87 condition codes from the last compare
    double st[8];
    int depth;                       // x87 stack depth (st[depth-1] is ST(0))
    alignas(16) uint8_t xmm[8][16];
    uint8_t mm[8][8];
    uint32_t fs_base;                // guest address of this thread's TEB block (fs:[0] = SEH chain head)
    void* host;                     // the host's per-thread data (fnv_recomp_rt.cpp)
};

typedef void (*FnvFn)(FnvCpu&);
#ifdef FNV_GAME_TES5
extern "C" void tes5_dbg(uint32_t tag, uint32_t a, uint32_t b);  // bring-up probe (tools/recomp.py TES5_AFTER)
#endif
#ifdef FNV_GAME_FO3
extern "C" void fo3_dbg(uint32_t tag, uint32_t a, uint32_t b);   // bring-up probe (tools/recomp.py FO3_AFTER)
extern "C" void fo3_fast_exit();                                  // quit: tools/recomp.py FO3_AFTER 0x9b3ff8
#endif

extern "C" {
void fnv_dispatch(FnvCpu& s, uint32_t addr);                  // indirect call/jump to a guest address
void fnv_rtrap(FnvCpu& s, uint32_t addr, const char* what);   // unrecoverable: report and stop the guest
void fnv_rtrap_soft(uint32_t addr, const char* what);         // report once, continue
void fnv_register_functions(const uint32_t* addrs, const FnvFn* fns, uint32_t n);   // one table per shard
}

// Call trace (compile with -DFNV_CALL_TRACE): every recompiled function records its address on entry, so two builds
// (native and wasm) can be compared until they diverge (fnv_recomp_rt.cpp writes the main thread's sequence).
#ifdef FNV_CALL_TRACE
extern "C" void fnv_trace_enter(uint32_t addr);
#define FNV_ENTER(a) fnv_trace_enter(a)
#else
#define FNV_ENTER(a) ((void)0)
#endif

// Guest addresses with a displacement (2026-12-25, Skyrim lifts only: tools/recomp.py ea_fold): FNV_EA(base, disp) is the
// host pointer base + sign-extended disp computed in 64 bits, so the compiler folds the displacement into the load or
// store (`ldr w0, [x1, #0x4c]`) instead of a 32-bit add first; for a valid guest pointer (below 0xF7000000, small or
// negative displacements) it is the same address. Used as a value (lea, arithmetic) it converts to the wrapped 32-bit
// address. fnv_ptr() is the access macros' address: a plain 32-bit address zero-extends exactly as before.
struct FnvEA
{
    uintptr_t p;
    __attribute__((always_inline)) constexpr operator uint32_t() const { return (uint32_t)p; }
};
#define FNV_EA(base, disp) (FnvEA{(uintptr_t)(uint32_t)(base) + (uintptr_t)(intptr_t)(int32_t)(disp)})
__attribute__((always_inline)) static inline uintptr_t fnv_ptr(uint32_t a) { return a; }
__attribute__((always_inline)) static inline uintptr_t fnv_ptr(FnvEA e) { return e.p; }

#if defined(__arm__)
// 32-bit ARM: x86 code makes unaligned accesses freely. Plain LDR/STR/LDRH tolerate that, but LDRD/LDM/VLDR (which
// the compiler picks for 64-bit, float and adjacent loads it assumes aligned) fault, and arm64 kernels do not fix
// up compat tasks. Typing every guest access as aligned(1) makes the compiler use only the tolerant forms.
typedef uint16_t __attribute__((aligned(1), may_alias)) fnv_u16u;
typedef uint32_t __attribute__((aligned(1), may_alias)) fnv_u32u;
typedef uint64_t __attribute__((aligned(1), may_alias)) fnv_u64u;
#ifdef FNV_ALIGNED_FP
// experiment: VLDR/VSTR need only word alignment, which x86 floats and doubles nearly always have; a load straight
// into a VFP register saves the LDR + VMOV pair. A float at an address that is not a multiple of 4 faults (SIGBUS).
typedef float __attribute__((aligned(4), may_alias)) fnv_f32u;
typedef double __attribute__((aligned(4), may_alias)) fnv_f64u;
#else
typedef float __attribute__((aligned(1), may_alias)) fnv_f32u;
typedef double __attribute__((aligned(1), may_alias)) fnv_f64u;
#endif
#define M8(a) (*(uint8_t*)fnv_ptr(a))
#define M16(a) (*(fnv_u16u*)fnv_ptr(a))
#define M32(a) (*(fnv_u32u*)fnv_ptr(a))
#define M64(a) (*(fnv_u64u*)fnv_ptr(a))
#define MF(a) (*(fnv_f32u*)fnv_ptr(a))
#define MD(a) (*(fnv_f64u*)fnv_ptr(a))
typedef float __attribute__((aligned(1), may_alias)) fnv_f32b;
typedef double __attribute__((aligned(1), may_alias)) fnv_f64b;
#define MFU(a) (*(fnv_f32b*)fnv_ptr(a))       // byte-safe (tools/recomp.py unaligned_fp)
#define MDU(a) (*(fnv_f64b*)fnv_ptr(a))
#elif defined(FNV_MEM_ACQREL)
// x86 ordering for every guest access (build with FNV_CFLAGS=-DFNV_MEM_ACQREL, aarch64): loads are load-acquire
// (LDAR), stores store-release (STLR), which gives x86's load-load, load-store and store-store order (TSO minus the
// store-load case). The default "weak" mode only makes lock-release stores of zero ordered (MREL); data another
// thread publishes without a lock (Havok's island lists, say) can be seen half written on ARM. A misaligned access
// (no LDAR/STLR form) is a plain access with a fence. Stack pushes/pops stay plain (each thread's own stack).
#include <string.h>
template <typename T> struct FnvAR
{
    uintptr_t p;
    __attribute__((always_inline)) operator T() const
    {
        T v;
        if (__builtin_expect((p & (sizeof(T) - 1)) == 0, 1)) __atomic_load((T*)p, &v, __ATOMIC_ACQUIRE);
        else { memcpy(&v, (const void*)p, sizeof v); __atomic_thread_fence(__ATOMIC_ACQUIRE); }
        return v;
    }
    __attribute__((always_inline)) const FnvAR& operator=(T v) const
    {
        if (__builtin_expect((p & (sizeof(T) - 1)) == 0, 1)) __atomic_store((T*)p, &v, __ATOMIC_RELEASE);
        else { __atomic_thread_fence(__ATOMIC_RELEASE); memcpy((void*)p, &v, sizeof v); }
        return *this;
    }
    const FnvAR& operator=(const FnvAR& o) const { return *this = (T)o; }
    const FnvAR& operator+=(T v) const { return *this = (T)(T(*this) + v); }
    const FnvAR& operator-=(T v) const { return *this = (T)(T(*this) - v); }
    const FnvAR& operator|=(T v) const { return *this = (T)(T(*this) | v); }
    const FnvAR& operator&=(T v) const { return *this = (T)(T(*this) & v); }
    const FnvAR& operator^=(T v) const { return *this = (T)(T(*this) ^ v); }
    const FnvAR& operator++() const { return *this = (T)(T(*this) + 1); }
    const FnvAR& operator--() const { return *this = (T)(T(*this) - 1); }
    T operator++(int) const { T o = *this; *this = (T)(o + 1); return o; }
    T operator--(int) const { T o = *this; *this = (T)(o - 1); return o; }
};
#define M8(a) (FnvAR<uint8_t>{fnv_ptr(a)})
#define M16(a) (FnvAR<uint16_t>{fnv_ptr(a)})
#define M32(a) (FnvAR<uint32_t>{fnv_ptr(a)})
#define M64(a) (FnvAR<uint64_t>{fnv_ptr(a)})
#define MF(a) (FnvAR<float>{fnv_ptr(a)})
#define MD(a) (FnvAR<double>{fnv_ptr(a)})
#define MFU(a) MF(a)
#define MDU(a) MD(a)
#define FNV_STACK32(a) (*(uint32_t*)(uintptr_t)(uint32_t)(a))
#else
#define MFU(a) MF(a)
#define MDU(a) MD(a)
#define M8(a) (*(uint8_t*)fnv_ptr(a))
#define M16(a) (*(uint16_t*)fnv_ptr(a))
#define M32(a) (*(uint32_t*)fnv_ptr(a))
#define M64(a) (*(uint64_t*)fnv_ptr(a))
#define MF(a) (*(float*)fnv_ptr(a))
#define MD(a) (*(double*)fnv_ptr(a))
#endif
#ifndef FNV_STACK32
#define FNV_STACK32(a) M32(a)
#endif
// Promoted stack slots (tools/stack_slots.py): frame bytes only the function itself touches live in a local byte array
// `fr_` at constant offsets, so the compiler keeps them in registers. FRn(off, guest address): the guest address is
// only used by FNV_SSP_CHECK builds, which also keep the slot in guest memory and compare on every read.
typedef uint16_t __attribute__((aligned(1), may_alias)) fnv_fr16;
typedef uint32_t __attribute__((aligned(1), may_alias)) fnv_fr32;
typedef uint64_t __attribute__((aligned(1), may_alias)) fnv_fr64;
typedef float __attribute__((aligned(1), may_alias)) fnv_frf;
typedef double __attribute__((aligned(1), may_alias)) fnv_frd;
#if defined(FNV_SSP_POISON)
// poison build: a promoted store writes 0xCD bytes to the guest copy, so a reader the analysis missed (a callee
// reading what it thinks are its arguments, say) gets garbage and fails visibly
template <typename T> struct FnvFrPoison
{
    uint8_t* p;
    uint32_t a;
    operator T() const { T v; memcpy(&v, p, sizeof v); return v; }
    FnvFrPoison& operator=(T v) { memcpy(p, &v, sizeof v); memset((void*)(uintptr_t)a, 0xcd, sizeof v); return *this; }
};
#define FR8(o, a) (FnvFrPoison<uint8_t>{fr_ + (o), (uint32_t)(a)})
#define FR16(o, a) (FnvFrPoison<uint16_t>{fr_ + (o), (uint32_t)(a)})
#define FR32(o, a) (FnvFrPoison<uint32_t>{fr_ + (o), (uint32_t)(a)})
#define FR64(o, a) (FnvFrPoison<uint64_t>{fr_ + (o), (uint32_t)(a)})
#define FRF(o, a) (FnvFrPoison<float>{fr_ + (o), (uint32_t)(a)})
#define FRD(o, a) (FnvFrPoison<double>{fr_ + (o), (uint32_t)(a)})
#define FR_INIT(esp0, lo, n) ((void)0)
#elif !defined(FNV_SSP_CHECK)
#define FR8(o, a) (*(uint8_t*)(fr_ + (o)))
#define FR16(o, a) (*(fnv_fr16*)(fr_ + (o)))
#define FR32(o, a) (*(fnv_fr32*)(fr_ + (o)))
#define FR64(o, a) (*(fnv_fr64*)(fr_ + (o)))
#define FRF(o, a) (*(fnv_frf*)(fr_ + (o)))
#define FRD(o, a) (*(fnv_frd*)(fr_ + (o)))
#define FR_INIT(esp0, lo, n) ((void)0)
#else
extern "C" __attribute__((noinline)) void fnv_ssp_bad(uint32_t guest, int size);
template <typename T> struct FnvFrRef
{
    uint8_t* p;
    uint32_t a;
    operator T() const
    {
        T v, m;
        memcpy(&v, p, sizeof v);
        memcpy(&m, (const void*)(uintptr_t)a, sizeof m);
        if (memcmp(&v, &m, sizeof v)) fnv_ssp_bad(a, (int)sizeof v);
        return v;
    }
    FnvFrRef& operator=(T v) { memcpy(p, &v, sizeof v); memcpy((void*)(uintptr_t)a, &v, sizeof v); return *this; }
};
#define FR8(o, a) (FnvFrRef<uint8_t>{fr_ + (o), (uint32_t)(a)})
#define FR16(o, a) (FnvFrRef<uint16_t>{fr_ + (o), (uint32_t)(a)})
#define FR32(o, a) (FnvFrRef<uint32_t>{fr_ + (o), (uint32_t)(a)})
#define FR64(o, a) (FnvFrRef<uint64_t>{fr_ + (o), (uint32_t)(a)})
#define FRF(o, a) (FnvFrRef<float>{fr_ + (o), (uint32_t)(a)})
#define FRD(o, a) (FnvFrRef<double>{fr_ + (o), (uint32_t)(a)})
#define FR_INIT(esp0, lo, n) memcpy(fr_, (const void*)(uintptr_t)(uint32_t)((esp0) + (uint32_t)(lo)), (n))
#endif
#define X(i) (s.xmm[i])
#define MMX(i) (s.mm[i])
// Lock release on weakly ordered CPUs (ARM: Apple Silicon, phones). The game releases its spinlocks with a plain
// store of 0 (`owner = 0`, inlined in dozens of functions), which on x86 orders every earlier store and load before it.
// A wasm store on ARM64 is a plain `str`, so another core could take the lock and still see the critical section's
// writes half done (heap pool lists, scene lists: a wild `free` in report 20261117-M5S4QA). tools/recomp.py lowers
// every 32-bit store of zero to non-stack memory as MREL: with fnv_weak_memory set (the page sets FNV_MEMORY_ORDER=weak
// unless the CPU is x86) a zero becomes a release store (`stlr`), elsewhere it stays a plain store.
extern "C" int fnv_weak_memory;
extern "C" uint32_t fnv_ptm_workers;   // BSParallelTaskManager worker count (tools/recomp.py RUNTIME_IMM)
inline void fnv_store_release0(uint32_t a)
{
    if (a & 3u) { __atomic_thread_fence(__ATOMIC_RELEASE); M32(a) = 0u; }      // atomics need natural alignment
    else __atomic_store_n((uint32_t*)(uintptr_t)a, 0u, __ATOMIC_RELEASE);
}
#define MREL(a, v) do { auto a__ = (a); uint32_t v__ = (uint32_t)(v); \
    if (__builtin_expect(v__ == 0u && fnv_weak_memory, 0)) fnv_store_release0((uint32_t)a__); else M32(a__) = v__; } while (0)
#define PUSH(v) do { uint32_t v__ = (uint32_t)(v); s.esp -= 4; FNV_STACK32(s.esp) = v__; } while (0)
#define POP() (s.esp += 4, FNV_STACK32(s.esp - 4))
#define ST(i) (s.st[s.depth - 1 - (i)])
#define FPUSH(v) do { double v__ = (v); s.st[s.depth++] = v__; } while (0)
#define FPOP() (s.depth--)

#include "../runtime/fnv_lift_ops.h"

// x86 intrinsics the lifted code uses (rdtsc 908x, cpuid 6x, MXCSR 8x): native on x86, emulated elsewhere
#if defined(_M_IX86) || (defined(__i386__) && defined(_WIN32))
#include <intrin.h>
#include <xmmintrin.h>
#elif defined(__i386__) || defined(__x86_64__)
// x86 Linux (32-bit: a debugging host; 64-bit: a PC graphics build for on-screen tests): real rdtsc and MXCSR, cpuid
// answered by the host
#include <x86intrin.h>
void fnv_host_cpuid(int out[4], int leaf, int sub);
inline void __cpuidex(int out[4], int leaf, int sub) { fnv_host_cpuid(out, leaf, sub); }
#else
uint64_t fnv_host_rdtsc(void);                          // host clock in "cycles"
void fnv_host_cpuid(int out[4], int leaf, int sub);     // the CPU the game should see (SSE2, no newer)
inline uint64_t __rdtsc(void) { return fnv_host_rdtsc(); }
inline void __cpuidex(int out[4], int leaf, int sub) { fnv_host_cpuid(out, leaf, sub); }
inline uint32_t& fnv_mxcsr() { static thread_local uint32_t v = 0x1f80u; return v; }
inline uint32_t _mm_getcsr(void) { return fnv_mxcsr(); }
inline void _mm_setcsr(uint32_t v) { fnv_mxcsr() = v; }
#endif

// x87 control word (fldcw / fnstcw), per thread like MXCSR. Only the rounding control (bits 10-11) is modelled: frndint,
// fist and fistp round by it. The CRT's floor/ceil (x87 path: _ctrlfp + frndint) and the inline truncating casts
// (fnstcw; or 0xc00; fldcw; fistp) depend on it; without it they rounded to nearest (navmesh grid lookups picked the
// wrong cell: NPCs got bad paths after door travel). Precision control is not modelled (doubles throughout).
inline uint16_t& fnv_fpucw() { static thread_local uint16_t v = 0x027fu; return v; }
inline double fnv_x87_round(double v)
{
    switch ((fnv_fpucw() >> 10) & 3)
    {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}

// Registers in locals. A recompiled function body names its machine state `s`, which is an FnvLocal over the
// thread's FnvCpu (`s_`): the integer registers and the flags the body uses are plain locals, so the compiler keeps
// them in registers. Through the FnvCpu they would be reloaded after every guest store, since guest memory may alias
// anything (the build has no strict aliasing). The locals go back to the FnvCpu before anything else can see it (a
// call, a return, a tail jump, a trap) and are reloaded after a call returns. M (tools/recomp.py) says which fields
// the body uses: bit 0-7 eax..edi, bit 8 zf/sf/cf/of/pf, bit 9 df. A field outside M is never touched, so the
// FnvCpu's value passes through unchanged. x87, SSE, MMX and fs_base stay in the FnvCpu (references).
// x87 state of a body: references into the FnvCpu, or (mask bit 1024, bodies that use x87) locals. Locals are not
// reachable from guest memory, so the compiler keeps them across guest stores; they are synced with the FnvCpu at
// entry, calls, returns, tail jumps and traps, copying only the live part of the stack (`depth` entries; the MSVC
// convention leaves it empty at calls, with a float result in st0 after them). FNV_X87_REF=1 keeps references.
struct FnvX87Ref
{
    int &c0, &c2, &c3;
    double (&st)[8];
    int& depth;
    inline __attribute__((always_inline)) FnvX87Ref(FnvCpu& c_, double*) : c0(c_.c0), c2(c_.c2), c3(c_.c3), st(c_.st), depth(c_.depth) {}
    inline __attribute__((always_inline)) void x87_in(const FnvCpu&, bool) {}
    inline __attribute__((always_inline)) void x87_out(FnvCpu&, bool) {}
};
// The stack array is a separate local the lifted body declares (`double x87_[8]`): indexed by the variable depth it
// stays in memory, and inside FnvLocal it would keep the whole object (registers, flags) in memory with it.
struct FnvX87Local
{
    int c0, c2, c3;
    double (&st)[8];
    int depth;
    inline __attribute__((always_inline)) FnvX87Local(FnvCpu&, double* buf) : st(*(double(*)[8])buf) {}
    // depth 0 and 1 inline (the usual cases at calls), anything deeper out of line
    __attribute__((noinline)) static void copy_deep(double* __attribute__((noescape)) to,
                                                    const double* __attribute__((noescape)) from, int n)
    {
        for (int i = 1; i < n && i < 8; ++i) to[i] = from[i];
    }
    inline __attribute__((always_inline)) void x87_in(const FnvCpu& c, bool cc)
    {
        depth = c.depth;
        if (depth > 0) { st[0] = c.st[0]; if (__builtin_expect(depth > 1, 0)) copy_deep(st, c.st, depth); }
        if (cc) { c0 = c.c0; c2 = c.c2; c3 = c.c3; }
    }
    inline __attribute__((always_inline)) void x87_out(FnvCpu& c, bool cc)
    {
        c.depth = depth;
        if (depth > 0) { c.st[0] = st[0]; if (__builtin_expect(depth > 1, 0)) copy_deep(c.st, st, depth); }
        if (cc) { c.c0 = c0; c.c2 = c2; c.c3 = c3; }
    }
};
// Bodies with a static x87 depth (mask bit 2048, tools/x87_static.py): the stack lives in the body's own
// constant-index locals (`x87_[k]`, base `x87b_` = depth at entry), synced by code the lifter writes at entry, calls,
// returns and tail jumps. Only the condition codes go through here.
struct FnvX87Static
{
    int c0, c2, c3;
    inline __attribute__((always_inline)) FnvX87Static(FnvCpu&, double*) {}
    inline __attribute__((always_inline)) void x87_in(const FnvCpu& c, bool cc) { if (cc) { c0 = c.c0; c2 = c.c2; c3 = c.c3; } }
    inline __attribute__((always_inline)) void x87_out(FnvCpu& c, bool cc) { if (cc) { c.c0 = c0; c.c2 = c2; c.c3 = c3; } }
};
#ifdef FNV_X87_REF
template <unsigned M> using FnvX87 = FnvX87Ref;
#else
template <unsigned M> using FnvX87 = typename std::conditional<(M & 2048u) != 0, FnvX87Static,
    typename std::conditional<(M & 1024u) != 0, FnvX87Local, FnvX87Ref>::type>::type;
#endif
// status word for a known depth (static bodies)
#define FSWD(dep) ((uint32_t)((s.c0 << 8) | (s.c2 << 10) | (((8 - (dep)) & 7) << 11) | (s.c3 << 14)))
// FNV_X87_CHECK builds: every call site's depth after the call, and every body's stack inputs, checked at run time
#ifdef FNV_X87_CHECK
extern "C" void fnv_x87_bad(uint32_t site, int got, int want);
extern thread_local uint32_t fnv_x87_tgt;     // the last indirect call's target, set when it returns
#define X87CHK(want, ret) do { if (s.c.depth != (want)) fnv_x87_bad((ret), s.c.depth, (want)); } while (0)
#define X87CHK_IN(base, n, fn) do { if ((base) < (n)) fnv_x87_bad((fn), (base), (n)); } while (0)
#else
#define X87CHK(want, ret) ((void)0)
#define X87CHK_IN(base, n, fn) ((void)0)
#endif
#ifdef FNV_X87_CHECK
#define FNV_X87_TGT(t) (fnv_x87_tgt = (t))
#else
#define FNV_X87_TGT(t) ((void)0)
#endif

template <unsigned M>
struct FnvLocal : FnvX87<M>
{
    FnvCpu& c;
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    int zf, sf, cf, of, pf, df;
    uint8_t (&xmm)[8][16];
    uint8_t (&mm)[8][8];
    uint32_t& fs_base;
    inline __attribute__((always_inline)) explicit FnvLocal(FnvCpu& c_, double* x87 = nullptr)
        : FnvX87<M>(c_, x87), c(c_), xmm(c_.xmm), mm(c_.mm), fs_base(c_.fs_base)
    {
        in();
    }
    inline __attribute__((always_inline)) void in()
    {
        if (M & 1) eax = c.eax;
        if (M & 2) ecx = c.ecx;
        if (M & 4) edx = c.edx;
        if (M & 8) ebx = c.ebx;
        if (M & 16) esp = c.esp;
        if (M & 32) ebp = c.ebp;
        if (M & 64) esi = c.esi;
        if (M & 128) edi = c.edi;
        if (M & 256) { zf = c.zf; sf = c.sf; cf = c.cf; of = c.of; pf = c.pf; }
        if (M & 512) df = c.df;
        this->x87_in(c, true);
    }
    // around calls and returns only the registers move: compiled code never reads arithmetic flags across a call or
    // a ret, so keeping them out of the FnvCpu there lets the compiler drop flag work nobody reads (FNV_CALL_FLAGS=1
    // restores the old behaviour). Tail jumps and traps still write everything (out()).
    inline __attribute__((always_inline)) void in_call()
    {
        if (M & 1) eax = c.eax;
        if (M & 2) ecx = c.ecx;
        if (M & 4) edx = c.edx;
        if (M & 8) ebx = c.ebx;
        if (M & 16) esp = c.esp;
        if (M & 32) ebp = c.ebp;
        if (M & 64) esi = c.esi;
        if (M & 128) edi = c.edi;
#ifdef FNV_CALL_FLAGS
        if (M & 256) { zf = c.zf; sf = c.sf; cf = c.cf; of = c.of; pf = c.pf; }
#endif
        if (M & 512) df = c.df;
        this->x87_in(c, false);
    }
    // after a call that keeps the x86 convention: the callee-saved ebx/esi/edi/ebp are unchanged (the lifter only
    // uses this outside the CRT, whose prolog/epilog helpers change them on purpose; see FNV_CHECK_SAVED)
    inline __attribute__((always_inline)) void in_call_k()
    {
        if (M & 1) eax = c.eax;
        if (M & 2) ecx = c.ecx;
        if (M & 4) edx = c.edx;
        if (M & 16) esp = c.esp;
        if (M & 512) df = c.df;
        this->x87_in(c, false);
    }
    // before a call that keeps the convention: the callee only saves/restores ebx/esi/edi/ebp, and the caller does
    // not reload them (in_call_k), so they need no store either. FNV_POISON_KEEP stores garbage instead, to catch a
    // callee that really reads them; FNV_STORE_KEEP stores them as before.
    inline __attribute__((always_inline)) void out_call_k()
    {
        if (M & 1) c.eax = eax;
        if (M & 2) c.ecx = ecx;
        if (M & 4) c.edx = edx;
        if (M & 16) c.esp = esp;
#if defined(FNV_STORE_KEEP)
        if (M & 8) c.ebx = ebx;
        if (M & 32) c.ebp = ebp;
        if (M & 64) c.esi = esi;
        if (M & 128) c.edi = edi;
#endif
        if (M & 512) c.df = df;
        this->x87_out(c, false);
    }
    inline __attribute__((always_inline)) void out_call()
    {
        if (M & 1) c.eax = eax;
        if (M & 2) c.ecx = ecx;
        if (M & 4) c.edx = edx;
        if (M & 8) c.ebx = ebx;
        if (M & 16) c.esp = esp;
        if (M & 32) c.ebp = ebp;
        if (M & 64) c.esi = esi;
        if (M & 128) c.edi = edi;
#ifdef FNV_CALL_FLAGS
        if (M & 256) { c.zf = zf; c.sf = sf; c.cf = cf; c.of = of; c.pf = pf; }
#endif
        if (M & 512) c.df = df;
        this->x87_out(c, false);
    }
    inline __attribute__((always_inline)) void out()
    {
        if (M & 1) c.eax = eax;
        if (M & 2) c.ecx = ecx;
        if (M & 4) c.edx = edx;
        if (M & 8) c.ebx = ebx;
        if (M & 16) c.esp = esp;
        if (M & 32) c.ebp = ebp;
        if (M & 64) c.esi = esi;
        if (M & 128) c.edi = edi;
        if (M & 256) { c.zf = zf; c.sf = sf; c.cf = cf; c.of = of; c.pf = pf; }
        if (M & 512) c.df = df;
        this->x87_out(c, true);
    }
};
inline FnvCpu& fnv_c(FnvCpu& s) { return s; }
inline void fnv_out(FnvCpu&) {}
inline void fnv_in(FnvCpu&) {}
template <unsigned M> inline FnvCpu& fnv_c(FnvLocal<M>& s) { return s.c; }
template <unsigned M> inline __attribute__((always_inline)) void fnv_out(FnvLocal<M>& s) { s.out(); }
template <unsigned M> inline __attribute__((always_inline)) void fnv_in(FnvLocal<M>& s) { s.in(); }
inline void fnv_out_call(FnvCpu&) {}
inline void fnv_in_call(FnvCpu&) {}
template <unsigned M> inline __attribute__((always_inline)) void fnv_out_call(FnvLocal<M>& s) { s.out_call(); }
template <unsigned M> inline __attribute__((always_inline)) void fnv_in_call(FnvLocal<M>& s) { s.in_call(); }
inline void fnv_in_call_k(FnvCpu&) {}
template <unsigned M> inline __attribute__((always_inline)) void fnv_in_call_k(FnvLocal<M>& s) { s.in_call_k(); }
inline void fnv_out_call_k(FnvCpu&) {}
template <unsigned M> inline __attribute__((always_inline)) void fnv_out_call_k(FnvLocal<M>& s) { s.out_call_k(); }

// indirect calls: a direct-mapped table for 16-byte-aligned targets in the exe's .text (function starts, nearly every
// vtable and callback target), one load; everything else goes through fnv_dispatch's hash table
extern "C" FnvFn* fnv_direct;                    // index (addr - 0x00401000) >> 4
static const uint32_t kFnvDirectLo = 0x00401000u, kFnvDirectHi = 0x00fdf000u;
inline __attribute__((always_inline)) void fnv_dispatch_fast(FnvCpu& s, uint32_t addr)
{
    uint32_t off = addr - kFnvDirectLo;
    if (__builtin_expect(!(off & 15u) && off < kFnvDirectHi - kFnvDirectLo, 1))
        if (FnvFn f = fnv_direct[off >> 4]) return f(s);
    fnv_dispatch(s, addr);
}

// call: the original return address goes on the guest stack, then the callee's host function runs; its `ret N`
// pops that address and N argument bytes. Direct calls name the function; indirect ones dispatch on the address.
#ifdef FNV_CHECK_SAVED
// checking build: report every call site whose callee returned with ebx/esi/edi/ebp changed (once per site)
extern "C" void fnv_saved_changed(uint32_t ret, uint32_t mask);
#define FNV_SAVED_PRE uint32_t sv__[4] = {fnv_c(s).ebx, fnv_c(s).esi, fnv_c(s).edi, fnv_c(s).ebp};
#define FNV_SAVED_POST(ret) do { uint32_t m__ = (fnv_c(s).ebx != sv__[0]) | (fnv_c(s).esi != sv__[1]) << 1 | \
    (fnv_c(s).edi != sv__[2]) << 2 | (fnv_c(s).ebp != sv__[3]) << 3; if (m__) fnv_saved_changed((ret), m__); } while (0)
#else
#define FNV_SAVED_PRE
#define FNV_SAVED_POST(ret) ((void)0)
#endif
#define RCALL(fn, ret) do { PUSH(ret); fnv_out_call(s); FNV_SAVED_PRE fn(fnv_c(s)); FNV_SAVED_POST(ret); fnv_in_call(s); } while (0)
#define RCALLI(target, ret) do { uint32_t t__ = (uint32_t)(target); PUSH(ret); fnv_out_call(s); FNV_SAVED_PRE \
    fnv_dispatch_fast(fnv_c(s), t__); FNV_X87_TGT(t__); FNV_SAVED_POST(ret); fnv_in_call(s); } while (0)
// the same, trusting the callee to keep ebx/esi/edi/ebp (FNV_NO_KEEP=1 makes them full calls again)
#ifdef FNV_NO_KEEP
#define RCALLK RCALL
#define RCALLKS RCALL
#define RCALLIK RCALLI
#else
#ifdef FNV_POISON_KEEP
// garbage tagged with the call site: ebx B, ebp C, esi D, edi E in the top nibble, the return address below
extern "C" uint32_t fnv_poison_log[1u << 20];
extern "C" uint32_t fnv_poison_n;
// only registers the caller holds in locals: those are the ones a skipped store leaves stale (a register the body
// does not use passes through the FnvCpu untouched either way)
#define FNV_POISON(ret) fnv_poison(s, (uint32_t)(ret))
inline void fnv_poison(FnvCpu&, uint32_t) {}
template <unsigned M> inline void fnv_poison(FnvLocal<M>& s, uint32_t ret)
{
    uint32_t i = fnv_poison_n++ & 0xfffffu;
    fnv_poison_log[i] = ret;
    uint32_t r = i << 8;
    if (M & 8) s.c.ebx = 0xb0000000u | r;
    if (M & 32) s.c.ebp = 0xc0000000u | r;
    if (M & 64) s.c.esi = 0xd0000000u | r;
    if (M & 128) s.c.edi = 0xe0000000u | r;
}
#else
#define FNV_POISON(ret) ((void)0)
#endif
#define RCALLKS(fn, ret) do { PUSH(ret); fnv_out_call(s); FNV_SAVED_PRE fn(fnv_c(s)); FNV_SAVED_POST(ret); fnv_in_call_k(s); } while (0)
#define RCALLK(fn, ret) do { PUSH(ret); fnv_out_call_k(s); FNV_POISON(ret); FNV_SAVED_PRE fn(fnv_c(s)); FNV_SAVED_POST(ret); fnv_in_call_k(s); } while (0)
#define RCALLIK(target, ret) do { uint32_t t__ = (uint32_t)(target); PUSH(ret); fnv_out_call_k(s); FNV_POISON(ret); FNV_SAVED_PRE \
    fnv_dispatch_fast(fnv_c(s), t__); FNV_X87_TGT(t__); FNV_SAVED_POST(ret); fnv_in_call_k(s); } while (0)
#endif
// calls through the import address table: the loader fills fnv_iat[(slot - IAT start) / 4] with the host function it
// put in the slot, so the call skips dispatch (a slot it did not fill falls back to dispatching the slot's value)
extern "C" FnvFn fnv_iat[];
inline __attribute__((always_inline)) void fnv_iat_call(FnvCpu& c, uint32_t idx, uint32_t slot)
{
    if (FnvFn f = fnv_iat[idx]) return f(c);
    fnv_dispatch_fast(c, M32(slot));
}
#define RCALLIAT(idx, slot, ret) do { PUSH(ret); fnv_out_call(s); FNV_SAVED_PRE fnv_iat_call(fnv_c(s), idx, slot); \
    FNV_SAVED_POST(ret); fnv_in_call(s); } while (0)
#ifdef FNV_NO_KEEP
#define RCALLIATK RCALLIAT
#else
#define RCALLIATK(idx, slot, ret) do { PUSH(ret); fnv_out_call_k(s); FNV_POISON(ret); FNV_SAVED_PRE \
    fnv_iat_call(fnv_c(s), idx, slot); FNV_SAVED_POST(ret); fnv_in_call_k(s); } while (0)
#endif
// tail jump: the target's ret returns for both
#define RJMP(fn) do { fnv_out(s); fn(fnv_c(s)); return; } while (0)
#define TAILCALL(target) do { uint32_t t__ = (uint32_t)(uintptr_t)(target); fnv_out(s); fnv_dispatch_fast(fnv_c(s), t__); return; } while (0)
#define RETURN(nbytes) do { s.esp += 4u + (uint32_t)(nbytes); fnv_out_call(s); return; } while (0)

// traps emitted by the Phase 1 code paths the recompiler reuses
#define fnv_trap(a, w) (fnv_out(s), fnv_rtrap(fnv_c(s), (a), (w)))
#define fnv_trap_soft(a, w) fnv_rtrap_soft((a), (w))
