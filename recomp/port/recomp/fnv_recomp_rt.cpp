// Portable part of the whole-game recompiler runtime (docs/RECOMP.md): the address -> function table that indirect
// calls dispatch through, host functions, traps. Platform code (host_win32.cpp, later the browser host) supplies
// fnv_host_unknown() for addresses that are neither lifted nor host functions, and fnv_host_log().
#include "fnv_recomp.h"
#include "fnv_recomp_host.h"

#include <stdio.h>
#include <stdlib.h>

#include <atomic>
#include <map>
#include <mutex>

// 1: lock-releasing zero stores are release stores (fnv_recomp.h MREL); set by the host before the game's threads start
extern "C" int fnv_weak_memory = 0;
extern "C" uint32_t fnv_ptm_workers = 1;          // FNV_PTM_WORKERS (host); 1 = the PC original

namespace {
// open-addressing table, power-of-two size, key 0 = empty (no function lives at address 0)
uint32_t* g_keys;
FnvFn* g_vals;
uint32_t g_mask, g_count;
HostFn g_host[kHostFnMax];
const char* g_host_names[kHostFnMax];
uint32_t g_host_n;
bool g_trace_host = getenv("FNV_TRACE_IMPORTS") != nullptr;
thread_local uint32_t t_host_index;              // the host function being dispatched (generic stubs read it)

inline uint32_t hash(uint32_t a) { a ^= a >> 15; a *= 0x2c1b3c6du; a ^= a >> 12; return a; }

void grow()
{
    uint32_t n = g_mask ? (g_mask + 1) * 2 : 1u << 18;
    uint32_t* keys = (uint32_t*)calloc(n, 4);
    FnvFn* vals = (FnvFn*)calloc(n, sizeof(FnvFn));
    for (uint32_t i = 0; g_mask && i <= g_mask; ++i)
        if (g_keys[i])
        {
            uint32_t j = hash(g_keys[i]) & (n - 1);
            while (keys[j]) j = (j + 1) & (n - 1);
            keys[j] = g_keys[i];
            vals[j] = g_vals[i];
        }
    free(g_keys);
    free(g_vals);
    g_keys = keys;
    g_vals = vals;
    g_mask = n - 1;
}
} // namespace

extern "C" { FnvFn fnv_iat[4096]; }  // see RCALLIAT (fnv_recomp.h)
// the host function registered at guest address v (fnv_host_register), or null
HostFn fnv_host_fn(uint32_t v)
{
    uint32_t i = (v - fnv_host_base()) / 16u;
    return (v - fnv_host_base()) % 16u == 0 && i < g_host_n ? g_host[i] : nullptr;
}

extern "C" FnvFn* fnv_direct = nullptr;
extern "C" void fnv_register_functions(const uint32_t* addrs, const FnvFn* fns, uint32_t n)
{
    if (!fnv_direct) fnv_direct = (FnvFn*)calloc((kFnvDirectHi - kFnvDirectLo) >> 4, sizeof(FnvFn));
    for (uint32_t i = 0; i < n; ++i)
    {
        uint32_t off = addrs[i] - kFnvDirectLo;
        if (!(off & 15u) && off < kFnvDirectHi - kFnvDirectLo) fnv_direct[off >> 4] = fns[i];
        if ((g_count + 1) * 4 > g_mask)
            grow();
        uint32_t j = hash(addrs[i]) & g_mask;
        while (g_keys[j] && g_keys[j] != addrs[i]) j = (j + 1) & g_mask;
        if (!g_keys[j]) ++g_count;
        g_keys[j] = addrs[i];
        g_vals[j] = fns[i];
    }
}

FnvFn fnv_lookup(uint32_t addr)
{
    // direct table first (aligned targets in .text): one load, no hash. Covers fnv_guest_call and any
    // path that reaches fnv_dispatch without going through fnv_dispatch_fast.
    if (fnv_direct)
    {
        uint32_t off = addr - kFnvDirectLo;
        if (__builtin_expect(!(off & 15u) && off < kFnvDirectHi - kFnvDirectLo, 1))
            if (FnvFn f = fnv_direct[off >> 4]) return f;
    }
    if (!g_mask) return nullptr;
    uint32_t j = hash(addr) & g_mask;
    while (g_keys[j])
    {
        if (g_keys[j] == addr) return g_vals[j];
        j = (j + 1) & g_mask;
    }
    return nullptr;
}

uint32_t fnv_function_count() { return g_count; }

uint32_t fnv_host_register(const char* name, HostFn fn)
{
    if (g_host_n >= kHostFnMax) { fnv_host_log("[recomp] too many host functions\n"); abort(); }
    g_host[g_host_n] = fn;
    g_host_names[g_host_n] = name;
    return fnv_host_base() + 16u * g_host_n++;
}

uint32_t fnv_host_current() { return t_host_index; }

#ifdef FNV_CALL_TRACE
// The first thread to enter recompiled code (the game's main thread) writes its first 4M function entries to the file
// named by FNV_CALL_TRACE_FILE, as little-endian u32 addresses (tools compare two builds' files).
namespace {
FILE* g_trace_file;
uint32_t g_trace_n;
thread_local int t_trace_role;   // 0 unknown, 1 traced, 2 not traced
std::atomic<bool> g_trace_claimed;
}
extern "C" void fnv_trace_enter(uint32_t addr)
{
    if (t_trace_role == 0)
    {
        bool f = false;
        t_trace_role = g_trace_claimed.compare_exchange_strong(f, true) ? 1 : 2;
        if (t_trace_role == 1 && getenv("FNV_CALL_TRACE_FILE")) g_trace_file = fopen(getenv("FNV_CALL_TRACE_FILE"), "wb");
    }
    if (t_trace_role != 1 || !g_trace_file || g_trace_n >= (4u << 20)) return;
    fwrite(&addr, 4, 1, g_trace_file);
    if ((++g_trace_n & 0xfff) == 0) fflush(g_trace_file);
}
#endif

const char* fnv_host_name(uint32_t addr)
{
    uint32_t i = (addr - fnv_host_base()) / 16u;
    return i < g_host_n ? g_host_names[i] : "?";
}

#ifdef FNV_POISON_KEEP
extern "C" uint32_t fnv_poison_log[1u << 20] = {};
extern "C" uint32_t fnv_poison_n = 0;
#endif
#ifdef FNV_CHECK_SAVED
extern "C" void fnv_saved_changed(uint32_t ret, uint32_t mask)
{
    static std::mutex mx;
    static std::map<uint32_t, uint32_t> seen;
    std::lock_guard<std::mutex> lk(mx);
    uint32_t& m = seen[ret];
    if ((m | mask) == m) return;
    m |= mask;
    char buf[96];
    snprintf(buf, sizeof buf, "[saved] call returning to %08x changed%s%s%s%s\n", ret, mask & 1 ? " ebx" : "",
             mask & 2 ? " esi" : "", mask & 4 ? " edi" : "", mask & 8 ? " ebp" : "");
    fnv_host_log(buf);
}
#endif

extern "C" void fnv_dispatch(FnvCpu& s, uint32_t addr)
{
    uint32_t hb = fnv_host_base();
    // imports first: a host-range address is never in the function table, and a hash miss probes a whole cluster
    if (addr - hb < 16u * g_host_n && (addr - hb) % 16u == 0)
    {
        t_host_index = (addr - hb) / 16u;
        if (!g_trace_host)
            return g_host[(addr - hb) / 16u](s);
        uint32_t ret = M32(s.esp), a0 = M32(s.esp + 4), a1 = M32(s.esp + 8), a2 = M32(s.esp + 12);
        g_host[(addr - hb) / 16u](s);
        char buf[200];
        snprintf(buf, sizeof buf, "[host] %s(%08x, %08x, %08x) -> %08x (from %08x)%c", g_host_names[(addr - hb) / 16u], a0, a1,
                 a2, s.eax, ret, 10);
        fnv_host_log(buf);
        return;
    }
    if (FnvFn f = fnv_lookup(addr))
        return f(s);
    fnv_host_unknown(s, addr);
}

extern "C" void fnv_rtrap(FnvCpu& s, uint32_t addr, const char* what)
{
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] trap at %08x: %s (eax=%08x ecx=%08x edx=%08x esp=%08x ebp=%08x)\n", addr, what,
             s.eax, s.ecx, s.edx, s.esp, s.ebp);
    fnv_host_log(buf);
    fnv_host_fatal(s, addr, what);
}

extern "C" void fnv_rtrap_soft(uint32_t addr, const char* what)
{
    static uint32_t seen[256];
    static uint32_t nseen;
    for (uint32_t i = 0; i < nseen; ++i)
        if (seen[i] == addr) return;
    if (nseen < 256) seen[nseen++] = addr;
    char buf[256];
    snprintf(buf, sizeof buf, "[recomp] warning at %08x: %s\n", addr, what);
    fnv_host_log(buf);
}

// Host -> guest call: arguments are pushed right to left (stdcall/cdecl), then a sentinel return address. Returns
// eax; the callee's pop (stdcall) or the caller's cleanup (cdecl) are both handled by restoring esp.
uint32_t fnv_guest_call(FnvCpu& s, uint32_t fn, const uint32_t* args, int nargs)
{
    uint32_t esp0 = s.esp;
    for (int i = nargs - 1; i >= 0; --i)
        PUSH(args[i]);
    PUSH(kGuestReturnSentinel);
    fnv_dispatch(s, fn);
    s.esp = esp0;
    return s.eax;
}

#ifdef FNV_X87_CHECK
// static x87 depth check (tools/x87_static.py): one line per call site (or body entry) whose depth was not the one
// the lifter assumed
thread_local uint32_t fnv_x87_tgt;
extern "C" void fnv_x87_bad(uint32_t site, int got, int want)
{
    static uint32_t seen[4096];
    static unsigned n;
    for (unsigned i = 0; i < n && i < 4096; ++i)
        if (seen[i] == site) return;
    if (n < 4096) seen[n] = site;
    ++n;
    fprintf(stderr, "[x87] site %08x: depth %d, assumed %d (last indirect target %08x)\n", site, got, want, fnv_x87_tgt);
}
#endif

#ifdef FNV_SSP_CHECK
// stack slot promotion check (tools/stack_slots.py): a promoted slot whose guest memory copy changed behind the
// function's back (someone else wrote the frame byte: the analysis missed an escape). One line per guest address.
extern "C" void fnv_ssp_bad(uint32_t guest, int size)
{
    static uint32_t n;
    if (n++ < 200)
        fprintf(stderr, "[ssp] promoted slot at %08x (size %d) differs from memory, host pc %p\n", guest, size,
                __builtin_return_address(0));
}
#endif
