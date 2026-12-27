// Linux host for the whole-game recompiler: a 32-bit process (armhf on ROCKNIX handhelds), adapted from host_web.cpp.
// As in wasm32, a guest pointer is a host pointer, and every import is the PAL (pal_*.cpp), an override below, or a
// generated stub from out/recomp/import_table.inc.
//
// Memory: the exe is mapped at its original addresses (0x00400000..), so this binary is linked above it
// (-Ttext-segment). Guest blocks (stacks, TEBs, VirtualAlloc) are anonymous mappings: zero and lazily committed,
// which matters with under 1 GB of RAM. Host function addresses sit at 0xF0000000..: dispatch keys, never dereferenced.
//
// usage: fnv_linux --exe <FalloutNV.exe> [--docs <folder>] [--log <file>]
#include <malloc.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <climits>
#include <exception>
#if defined(__GLIBC__) && !defined(FNV_ANDROID)
#include <execinfo.h>
#endif
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/resource.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <sys/stat.h>
#include <vector>

#include "pal.h"
#include "pal_d3d9.h"
#include "pal_fs.h"
#include "pal_sound.h"

extern volatile uint32_t g_present_count;       // pal_d3d9.cpp: frames presented
extern volatile uint32_t g_draw_stats[2];        // pal_d3d9.cpp: draw calls, primitives

void fnv_linux_frontend_start();               // host_linux_gfx.cpp (or the headless stand-in below)
bool fnv_linux_frontend_enabled();

HostFn fnv_host_fn(uint32_t v);                 // fnv_recomp_rt.cpp

namespace {
struct ImportInfo { const char* dll; const char* name; const char* real; uint32_t arg_bytes; int cdecl_; };
const ImportInfo kImports[] = {
#ifdef FNV_GAME_FO3
#include "../../out/recomp_fo3/import_table.inc"
#elif defined(FNV_GAME_TES5)
#include "../../out/recomp_tes5/import_table.inc"
#else
#include "../../out/recomp/import_table.inc"
#endif
};

FILE* g_log;
uint32_t g_image_lo, g_image_hi, g_entry;
std::string g_exe_path, g_docs;
uint32_t g_tls_start, g_tls_end, g_tls_zero, g_tls_index, g_tls_callbacks;
bool g_has_tls;
void logf(const char* fmt, ...);
struct HostThread;
void dump_guest_stack(FnvCpu& s, HostThread* ht, int max);

const auto g_t0 = std::chrono::steady_clock::now();
double elapsed() { return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count(); }
void logf(const char* fmt, ...)
{
    static std::mutex mx;
    std::lock_guard<std::mutex> lk(mx);
    FILE* out = g_log ? g_log : stderr;
    static bool at_line_start = true;
    if (at_line_start) fprintf(out, "%8.2f ", elapsed());
    va_list ap;
    va_start(ap, fmt);
    char buf[4096];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fputs(buf, out);
    at_line_start = n > 0 && buf[std::min(n, (int)sizeof buf - 1) - 1] == '\n';
    fflush(out);
}

// process memory in KB (resident, swapped) from /proc
void mem_kb(long* rss, long* swap)
{
    *rss = *swap = 0;
    if (FILE* f = fopen("/proc/self/status", "r"))
    {
        char line[256];
        while (fgets(line, sizeof line, f))
        {
            if (!strncmp(line, "VmRSS:", 6)) *rss = atol(line + 6);
            if (!strncmp(line, "VmSwap:", 7)) *swap = atol(line + 7);
        }
        fclose(f);
    }
}

// ---- "[sys]" log line (2026-12-25, user: the New Vegas sync-wait regression was only found by watching the CPU clock
// drop): CPU clock, CPU use, this process's CPU use, GPU clock and use, memory-bus clock and use, temperatures; each an
// average over the interval since the previous line (time_in_state / trans_stat deltas), not an instantaneous read
// that can land on a loading screen. Fields the kernel does not expose are left out (the H700's Mali devfreq has no
// load; Android may deny all of it). Logged after each "[boot] stage" line; FNV_SYS_LOG=0 turns it off.
namespace sysstat
{
struct FreqHist   // frequency -> cumulative time, from cpufreq time_in_state ("<kHz> <10 ms>") or devfreq trans_stat
{
    std::map<uint64_t, uint64_t> prev;
    // average MHz over the interval and the share of it at the cap (the highest allowed frequency: cpufreq
    // scaling_max_freq / devfreq max_freq; the table may list higher, e.g. the R36S's 1512 MHz step above its 1296 MHz
    // stock cap; 0 = the highest listed); false without data
    bool step(const std::map<uint64_t, uint64_t>& cur, uint64_t cap, double* mhz, double* at_max)
    {
        bool have = !prev.empty() && !cur.empty();
        if (have)
        {
            double tot = 0, wsum = 0, top = 0;
            uint64_t fmax = cap ? cap : cur.rbegin()->first;
            for (auto& [f, t] : cur)
            {
                auto it = prev.find(f);
                double d = (double)(t - (it != prev.end() && it->second <= t ? it->second : t));
                tot += d; wsum += d * (double)f;
                if (f >= fmax) top += d;
            }
            have = tot > 0;
            if (have) { *mhz = wsum / tot; *at_max = 100.0 * top / tot; }
        }
        prev = cur;
        return have;
    }
};
std::map<uint64_t, uint64_t> read_time_in_state(const char* path)   // kHz -> 10 ms units
{
    std::map<uint64_t, uint64_t> m;
    if (FILE* f = fopen(path, "r"))
    {
        unsigned long long k, t;
        while (fscanf(f, "%llu %llu", &k, &t) == 2) m[(uint64_t)k * 1000] = t;
        fclose(f);
    }
    return m;
}
std::map<uint64_t, uint64_t> read_trans_stat(const std::string& path)   // Hz -> ms (the last column of each row)
{
    std::map<uint64_t, uint64_t> m;
    if (FILE* f = fopen(path.c_str(), "r"))
    {
        char line[512];
        while (fgets(line, sizeof line, f))
        {
            const char* p = line;
            while (*p == ' ' || *p == '*') ++p;
            char* e;
            unsigned long long hz = strtoull(p, &e, 10);
            if (e == p || *e != ':' || !hz) continue;
            const char* last = strrchr(line, ' ');
            if (last) m[(uint64_t)hz] = strtoull(last + 1, nullptr, 10);
        }
        fclose(f);
    }
    return m;
}
int read_load(const std::string& path)   // devfreq "load": "65@520000000Hz"
{
    int v = -1;
    if (FILE* f = fopen(path.c_str(), "r")) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    return v;
}
long read_long(const std::string& path)
{
    long v = LONG_MIN;
    if (FILE* f = fopen(path.c_str(), "r")) { if (fscanf(f, "%ld", &v) != 1) v = LONG_MIN; fclose(f); }
    return v;
}
struct Dev { std::string dir, label; FreqHist h; double load_sum = 0; int load_n = 0; };
struct State
{
    bool init = false;
    std::vector<std::pair<std::string, FreqHist>> cpu;   // cpufreq policies: time_in_state paths
    std::vector<Dev> dev;                                 // devfreq devices: GPU, memory bus
    std::vector<std::pair<std::string, std::string>> temp;   // thermal zone: label, temp path
    uint64_t cpu_busy = 0, cpu_total = 0, proc_ticks = 0;
    double proc_t = 0;
    int ncpu = 1;
};
State g;
void init()
{
    g.init = true;
    g.ncpu = std::max(1, (int)sysconf(_SC_NPROCESSORS_ONLN));
    if (DIR* d = opendir("/sys/devices/system/cpu/cpufreq"))
    {
        std::vector<std::string> names;
        while (dirent* e = readdir(d)) if (!strncmp(e->d_name, "policy", 6)) names.push_back(e->d_name);
        closedir(d);
        std::sort(names.begin(), names.end());
        for (auto& n : names) g.cpu.push_back({"/sys/devices/system/cpu/cpufreq/" + n + "/stats/time_in_state", {}});
    }
    if (DIR* d = opendir("/sys/class/devfreq"))
    {
        while (dirent* e = readdir(d))
        {
            if (e->d_name[0] == '.') continue;
            std::string n = e->d_name;
            std::string label = n.find("gpu") != std::string::npos ? "gpu" : n == "dmc" || n.find("dmc") != std::string::npos ? "mem" : "";
            if (!label.empty()) g.dev.push_back({"/sys/class/devfreq/" + n, label, {}});
        }
        closedir(d);
        std::sort(g.dev.begin(), g.dev.end(), [](const Dev& a, const Dev& b) { return a.label < b.label; });
    }
    for (int i = 0; i < 8; ++i)
    {
        std::string z = "/sys/class/thermal/thermal_zone" + std::to_string(i);
        FILE* f = fopen((z + "/type").c_str(), "r");
        if (!f) break;
        char t[64] = {};
        if (fgets(t, sizeof t, f)) t[strcspn(t, "\n")] = 0;
        fclose(f);
        std::string s = t;
        std::string label = s.find("cpu") != std::string::npos || s.find("soc") != std::string::npos ? "cpu"
                            : s.find("gpu") != std::string::npos ? "gpu" : "";
        bool dup = false;
        for (auto& p : g.temp) dup |= p.first == label;
        if (!label.empty() && !dup) g.temp.push_back({label, z + "/temp"});
    }
}
const bool on = [] { const char* e = getenv("FNV_SYS_LOG"); return !e || atoi(e); }();
// every monitor tick (250 ms): devfreq load is the governor's latest sample only, so it is averaged over the interval
void tick()
{
    if (!on) return;
    if (!g.init) init();
    for (auto& d : g.dev)
    {
        int l = read_load(d.dir + "/load");
        if (l >= 0) { d.load_sum += l; ++d.load_n; }
    }
}
void log(double now)
{
    if (!on) return;
    if (!g.init) init();
    char b[512];
    int n = 0;
    auto add = [&](const char* fmt, auto... a) { if (n < (int)sizeof b) n += snprintf(b + n, sizeof b - n, fmt, a...); };
    // CPU clock per policy (one on the H700 and the R36S: all four cores share it)
    for (size_t i = 0; i < g.cpu.size(); ++i)
    {
        double mhz, top;
        std::string pol = g.cpu[i].first.substr(0, g.cpu[i].first.rfind("/stats/"));
        long cap = read_long(pol + "/scaling_max_freq");   // kHz
        if (g.cpu[i].second.step(read_time_in_state(g.cpu[i].first.c_str()), cap > 0 ? (uint64_t)cap * 1000 : 0, &mhz, &top))
            add("%scpu%s %.0f MHz (%.0f%% at max)", n ? ", " : "", g.cpu.size() > 1 ? std::to_string(i).c_str() : "", mhz / 1e6, top);
    }
    // system CPU use (/proc/stat; all cores = 100%) and this process's (one core = 100%)
    if (FILE* f = fopen("/proc/stat", "r"))
    {
        unsigned long long v[10] = {};
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8)
        {
            uint64_t idle = v[3] + v[4], tot = 0;
            for (int i = 0; i < 8; ++i) tot += v[i];
            uint64_t busy = tot - idle;
            if (g.cpu_total && tot > g.cpu_total)
                add("%sbusy %.0f%%", n ? ", " : "", 100.0 * (double)(busy - g.cpu_busy) / (double)(tot - g.cpu_total));
            g.cpu_busy = busy; g.cpu_total = tot;
        }
        fclose(f);
    }
    if (FILE* f = fopen("/proc/self/stat", "r"))
    {
        char s[1024];
        if (fgets(s, sizeof s, f))
        {
            const char* p = strrchr(s, ')');   // fields after the command name; utime and stime are 14 and 15
            unsigned long long ut = 0, st = 0;
            if (p && sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) == 2)
            {
                uint64_t ticks = ut + st;
                static const double hz = (double)sysconf(_SC_CLK_TCK);
                if (g.proc_t && now > g.proc_t)
                    add("%sgame %.0f%% of a core", n ? ", " : "", 100.0 * (double)(ticks - g.proc_ticks) / hz / (now - g.proc_t));
                g.proc_ticks = ticks; g.proc_t = now;
            }
        }
        fclose(f);
    }
    for (auto& d : g.dev)
    {
        double mhz, top;
        long cap = read_long(d.dir + "/max_freq");   // Hz
        bool have = d.h.step(read_trans_stat(d.dir + "/trans_stat"), cap > 0 ? (uint64_t)cap : 0, &mhz, &top);
        int load_n = d.load_n;
        double load = load_n ? d.load_sum / load_n : -1;   // mean of the ticks' samples
        d.load_sum = 0; d.load_n = 0;
        if (!have && load < 0) continue;
        add("%s%s", n ? "; " : "", d.label.c_str());
        if (have) add(" %.0f MHz (%.0f%% at max)", mhz / 1e6, top);
        if (load >= 0) add(" load %.0f%%", load);
    }
    for (auto& t : g.temp)
    {
        long v = read_long(t.second);
        if (v != LONG_MIN) add("%s%s %.0f C", n ? "; " : "", t.first.c_str(), v > 1000 ? v / 1000.0 : (double)v);
    }
    if (n) logf("[sys] %s\n", b);
}
} // namespace sysstat

// ---- memory pressure for the game's reclaim GC (fnv_hooks.cpp f_00878110 raises it while g_fnv_mem_pressure) -------
// The kernel's view, not a fixed size (2026-12-16; it was rss+swap > 700 MB):
//   1. PSI (/proc/pressure/memory, where the kernel has it: the H700 yes, ArkOS's 5.10 no): on when tasks stalled on
//      memory >= FNV_MEM_PSI_ON % of the last 10 s ("some avg10", default 10), off below FNV_MEM_PSI_OFF (5);
//   2. else /proc/meminfo, what `free` shows: on when MemAvailable < FNV_MEM_AVAIL_MB (default 100) or swap (zram)
//      is over 75% full; off when MemAvailable > 1.5x that and swap under 60%;
//   3. FNV_MEM_GC_MB=<n> set: the old rule (this process's rss+swap over n MB).
// Each change is logged ("[mem] pressure on/off: <reason>").
struct MemPressure
{
    int mode = -1;                 // 0 PSI, 1 meminfo, 2 fixed
    bool on = false;
    static double psi_some10()
    {
        FILE* f = fopen("/proc/pressure/memory", "r");
        if (!f) return -1;
        double v = -1;
        char line[256];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "some ", 5)) { const char* p = strstr(line, "avg10="); if (p) v = atof(p + 6); }
        fclose(f);
        return v;
    }
    static bool meminfo(long* avail_kb, long* swap_total_kb, long* swap_free_kb)
    {
        *avail_kb = *swap_total_kb = *swap_free_kb = -1;
        FILE* f = fopen("/proc/meminfo", "r");
        if (!f) return false;
        char line[256];
        while (fgets(line, sizeof line, f))
        {
            if (!strncmp(line, "MemAvailable:", 13)) *avail_kb = atol(line + 13);
            else if (!strncmp(line, "SwapTotal:", 10)) *swap_total_kb = atol(line + 10);
            else if (!strncmp(line, "SwapFree:", 9)) *swap_free_kb = atol(line + 9);
        }
        fclose(f);
        return *avail_kb >= 0;
    }
    bool update()
    {
        static const long fixed_mb = getenv("FNV_MEM_GC_MB") ? atol(getenv("FNV_MEM_GC_MB")) : 0;
        static const double psi_on = getenv("FNV_MEM_PSI_ON") ? atof(getenv("FNV_MEM_PSI_ON")) : 10.0;
        static const double psi_off = getenv("FNV_MEM_PSI_OFF") ? atof(getenv("FNV_MEM_PSI_OFF")) : 5.0;
        static const long avail_mb = getenv("FNV_MEM_AVAIL_MB") ? atol(getenv("FNV_MEM_AVAIL_MB")) : 100;
        if (mode < 0)
        {
            mode = fixed_mb > 0 ? 2 : psi_some10() >= 0 ? 0 : 1;
            static const char* names[] = {"kernel pressure (PSI some avg10)", "MemAvailable and swap (/proc/meminfo)", "fixed rss+swap"};
            logf("[mem] reclaim trigger: %s\n", names[mode]);
        }
        bool now = on;
        char why[128] = "";
        if (mode == 0)
        {
            double v = psi_some10();
            if (v < 0) { mode = 1; return update(); }
            now = on ? v >= psi_off : v >= psi_on;
            snprintf(why, sizeof why, "PSI some avg10 %.1f%%", v);
        }
        else if (mode == 1)
        {
            long a, st, sf;
            if (!meminfo(&a, &st, &sf)) return on;
            int swap_pct = st > 0 && sf >= 0 ? (int)(100 * (st - sf) / st) : 0;
            bool low = a < avail_mb * 1024 || swap_pct > 75;
            bool ok = a > avail_mb * 1536 && swap_pct < 60;
            now = on ? !ok : low;
            snprintf(why, sizeof why, "MemAvailable %ld MB, swap %d%% used", a >> 10, swap_pct);
        }
        else
        {
            long rss, swap;
            mem_kb(&rss, &swap);
            now = ((rss + swap) >> 10) > fixed_mb;
            snprintf(why, sizeof why, "rss+swap %ld MB (limit %ld)", (rss + swap) >> 10, fixed_mb);
        }
        if (now != on) logf("[mem] pressure %s: %s\n", now ? "on" : "off", why);
        on = now;
        return on;
    }
};

struct HostThread
{
    FnvCpu cpu;
    uint32_t teb, stack_lo, stack_hi;
    uint32_t gtid = 0;        // the guest thread id (GetCurrentThreadId), once asked: the stack sampler's lock owner
};
thread_local HostThread* t_ht;
void fnv_host_note_tid(uint32_t tid) { if (t_ht) t_ht->gtid = tid; }
HostThread* g_main_ht;
HostThread* g_all_threads[64];

// 64-bit (aarch64): the guest holds host pointers in u32s (COM vtables, PAL structs) and the recomp reads guest
// memory as host pointers, so every guest-accessed block must live below 4 GB. mmap(nullptr) would return high
// addresses, so a low arena is reserved at start-up and bump-allocated from (map_aligned); VirtualFree releases the
// pages (MADV_DONTNEED) rather than unmapping. 32-bit keeps the kernel-placed anonymous mappings.
// 64-bit hosts (the handhelds' aarch64 userland; x86_64 = a PC graphics build for testing): guest memory in a low
// arena below 4 GB, brk pinned (see main)
extern "C" void __llvm_profile_write_file(void) __attribute__((weak));   // PGO-instrumented builds only
// Every profile write replaces the file: compiler-rt truncates it once at start-up and appends each later write, so the
// minute-by-minute writes stacked cumulative snapshots (10-18 per session, 2026-12-25) that llvm-profdata then summed
// (code early in a session counted many times). LLVM_PROFILE_FILE names with % patterns are left alone.
static void pgo_write()
{
    if (!__llvm_profile_write_file) return;
    const char* f = getenv("LLVM_PROFILE_FILE");
    if (!f || !*f) f = "default.profraw";
    if (!strchr(f, '%')) if (FILE* t = fopen(f, "wb")) fclose(t);
    __llvm_profile_write_file();
}
#if defined(__aarch64__) || defined(__x86_64__)
#define FNV_HOST64 1
#else
#define FNV_HOST64 0
#endif
#if FNV_HOST64
uint32_t g_guest_lo, g_guest_hi, g_guest_cursor;
std::mutex g_guest_mx;
std::map<uint32_t, uint32_t> g_guest_free;   // released arena blocks (base -> size), coalesced, pages already dropped
uint64_t g_guest_free_bytes;

// a released VirtualAlloc block back to the arena: drop its pages (they read as zero when reused) and merge neighbours
void guest_release(uint32_t a, uint32_t size)
{
    madvise((void*)(uintptr_t)a, size, MADV_DONTNEED);
    std::lock_guard<std::mutex> lk(g_guest_mx);
    g_guest_free_bytes += size;
    auto next = g_guest_free.lower_bound(a);
    if (next != g_guest_free.end() && a + size == next->first)
    {
        size += next->second;
        next = g_guest_free.erase(next);
    }
    if (next != g_guest_free.begin())
    {
        auto prev = std::prev(next);
        if (prev->first + prev->second == a)
        {
            prev->second += size;
            return;
        }
    }
    g_guest_free[a] = size;
}
#endif

// an anonymous mapping aligned to `align` (a power of two, >= the page size): zero, committed on first touch
uint32_t map_aligned(uint32_t size, uint32_t align, bool noreserve = false)
{
    size = (size + 0xffffu) & ~0xffffu;
#if FNV_HOST64
    std::lock_guard<std::mutex> lk(g_guest_mx);
    // first fit among released blocks (the game frees and re-allocates VirtualAlloc blocks across cell loads)
    for (auto it = g_guest_free.begin(); it != g_guest_free.end(); ++it)
    {
        uint64_t b = it->first, e = b + it->second, a = (b + align - 1) & ~(uint64_t)(align - 1);
        if (a + size > e) continue;
        g_guest_free.erase(it);
        if (a > b) g_guest_free[(uint32_t)b] = (uint32_t)(a - b);
        if (a + size < e) g_guest_free[(uint32_t)(a + size)] = (uint32_t)(e - a - size);
        g_guest_free_bytes -= size;
        return (uint32_t)a;
    }
    uint64_t a = ((uint64_t)g_guest_cursor + align - 1) & ~(uint64_t)(align - 1);
    if (a + size > g_guest_hi)
    {
        logf("[linux] guest low region exhausted: %u KB at %llx, region %08x-%08x\n", size >> 10,
             (unsigned long long)a, g_guest_lo, g_guest_hi);
        return 0;
    }
    g_guest_cursor = (uint32_t)(a + size);
    return (uint32_t)a;                       // the arena is MAP_NORESERVE: pages commit on first touch
#else
    size_t span = (size_t)size + align;
    void* p = mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (noreserve ? MAP_NORESERVE : 0),
                   -1, 0);
    if (p == MAP_FAILED) return 0;
    uintptr_t a = ((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1);
    if (a > (uintptr_t)p) munmap(p, a - (uintptr_t)p);
    uintptr_t end = (uintptr_t)p + span, used = a + size;
    if (end > used) munmap((void*)used, end - used);
    return (uint32_t)a;
#endif
}

uint32_t galloc(uint32_t size) { return map_aligned(size, 65536); }
}  // namespace
#if FNV_HOST64
// pal.h's low heap draws its chunks and big blocks from the guest arena
uint32_t fnv_host_low_map(uint32_t size) { return map_aligned(size, 65536); }
void fnv_host_low_unmap(uint32_t addr, uint32_t size) { guest_release(addr, size); }
#endif
// external-linkage wrappers for the port hooks (fnv_hooks.cpp): elapsed() and mem_kb() live in the anonymous
// namespace above, and clang elides their out-of-line copies when every use inside this TU is inlined
double fnv_host_elapsed() { return elapsed(); }
void fnv_host_mem_kb(long* rss, long* swap) { mem_kb(rss, swap); }
namespace {

HostThread* new_thread(uint32_t stack_size)
{
    static HostThread s_threads[64];
    static std::atomic<int> s_nthreads;
    int slot = s_nthreads++;
    HostThread* ht = slot < 64 ? &s_threads[slot] : (HostThread*)aligned_alloc(64, sizeof(HostThread));
    if (slot < 64) g_all_threads[slot] = ht;
    memset(ht, 0, sizeof(HostThread));
    ht->stack_lo = galloc(stack_size);
    ht->stack_hi = ht->stack_lo + stack_size;
    uint32_t teb = ht->teb = galloc(0x1000);
    M32(teb + 0x00) = 0xffffffffu;
    M32(teb + 0x04) = ht->stack_hi;
    M32(teb + 0x08) = ht->stack_lo;
    M32(teb + 0x18) = teb;
    M32(teb + 0x2c) = teb + 0x800;
    if (g_has_tls)
    {
        uint32_t len = g_tls_end - g_tls_start;
        uint32_t block = galloc(len + g_tls_zero + 16);
        memcpy((void*)(uintptr_t)block, (void*)(uintptr_t)g_tls_start, len);
        M32(teb + 0x800) = block;
    }
    ht->cpu.fs_base = teb;
    ht->cpu.esp = ht->stack_hi - 64;
    ht->cpu.host = ht;
    return ht;
}

void run_tls_callbacks(HostThread* ht, uint32_t reason)
{
    if (!g_has_tls || !g_tls_callbacks) return;
    for (uint32_t p = g_tls_callbacks; M32(p); p += 4)
    {
        uint32_t args[3] = {g_image_lo, reason, 0};
        fnv_guest_call(ht->cpu, M32(p), args, 3);
    }
}

// ---- generic stub for imports nobody implements yet --------------------------------------------------------------
const ImportInfo* g_stub_of[kHostFnMax];
std::atomic<bool> g_stub_seen[kHostFnMax];
void stub(FnvCpu& s)
{
    const ImportInfo* im = g_stub_of[fnv_host_current()];
    if (!g_stub_seen[fnv_host_current()].exchange(true))
        logf("[stub] %s!%s called (returns 0)\n", im->dll, im->real);
    s.eax = 0;
    s.esp += 4 + (im->cdecl_ ? 0 : im->arg_bytes);
}

// ---- overrides (as host_web.cpp) -----------------------------------------------------------------------------------
void w_SHGetFolderPathA(FnvCpu& s)
{
    strcpy(gbuf(harg(s, 4)), g_docs.c_str());
    hret(s, 0, 5);
}
uint32_t fake_module(const char* name)
{
    if (!name) return g_image_lo;
    uint32_t h = 2166136261u;
    for (const char* p = name; *p; ++p) h = (h ^ (uint32_t)tolower((unsigned char)*p)) * 16777619u;
    return 0x7e000000u + ((h & 0xff) << 16);
}
void w_GetModuleHandleA(FnvCpu& s) { hret(s, fake_module(gstr(harg(s, 0))), 1); }
void w_GetModuleHandleW(FnvCpu& s) { hret(s, harg(s, 0) ? 0x7e010000u : g_image_lo, 1); }
void w_LoadLibraryA(FnvCpu& s)
{
    logf("[linux] LoadLibraryA(%s)\n", gstr(harg(s, 0)));
    hret(s, fake_module(gstr(harg(s, 0))), 1);
}
void w_FreeLibrary(FnvCpu& s) { hret(s, 1, 1); }
uint32_t lookup_export(const char* name);
void w_GetProcAddress(FnvCpu& s)
{
    uint32_t name = harg(s, 1);
    if (name < 0x10000) { hret(s, 0, 2); return; }
    uint32_t v = lookup_export(gstr(name));
    logf("[linux] GetProcAddress(%s) -> %08x\n", gstr(name), v);
    hret(s, v, 2);
}
void w_GetModuleFileNameA(FnvCpu& s)
{
    uint32_t n = harg(s, 2);
    strncpy(gbuf(harg(s, 1)), g_exe_path.c_str(), n);
    hret(s, (uint32_t)std::min<size_t>(g_exe_path.size(), n), 3);
}
#if defined(FNV_GAME_FO3) || defined(FNV_GAME_TES5)
void w_GetModuleFileNameW(FnvCpu& s)
{
    uint32_t dst = harg(s, 1), n = harg(s, 2), k = 0;
    for (; k < g_exe_path.size() && k + 1 < n; ++k) M16(dst + 2 * k) = (uint8_t)g_exe_path[k];
    if (n) M16(dst + 2 * k) = 0;
    hret(s, k, 3);
}
#endif
void w_MessageBoxA(FnvCpu& s)
{
    logf("[linux] MessageBoxA: %s | %s\n", gstr(harg(s, 2)), gstr(harg(s, 1)));
    dump_guest_stack(s, t_ht, 16);
    hret(s, 1, 4);
}
void w_ExitProcess(FnvCpu& s)
{
    logf("[linux] ExitProcess(%u)\n", harg(s, 0));
    fflush(nullptr);
    _exit((int)harg(s, 0));
}

// Memory, as host_web.cpp: blocks are recorded, a commit succeeds only inside a block handed out, fixed-address
// reservations are granted only inside a 16 MB-aligned area set aside at start-up (the game's heaps probe for them).
std::mutex g_vm_mx;
std::map<uint32_t, uint32_t> g_vm;               // base -> size
bool vm_owned(uint32_t addr, uint32_t size, uint32_t* base_out = nullptr, uint32_t* size_out = nullptr)
{
    auto it = g_vm.upper_bound(addr);
    if (it == g_vm.begin()) return false;
    --it;
    if (addr < it->first || (uint64_t)addr + size > (uint64_t)it->first + it->second) return false;
    if (base_out) *base_out = it->first;
    if (size_out) *size_out = it->second;
    return true;
}
uint32_t g_fixed_lo, g_fixed_hi;
uint32_t g_fixed_area = 1280u << 20;
bool g_thp = false;                           // FNV_THP=1: MADV_HUGEPAGE on the guest mappings (measured: -0.4 fps, RSS +30 MB)
bool vm_overlaps(uint32_t addr, uint32_t size)
{
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.end() && it->first < addr + size) return true;
    if (it != g_vm.begin() && (--it, it->first + it->second > addr)) return true;
    return false;
}
void w_VirtualAlloc(FnvCpu& s)
{
    uint32_t addr = harg(s, 0), size = harg(s, 1), type = harg(s, 2);
    std::lock_guard<std::mutex> lk(g_vm_mx);
    if (addr)
    {
        bool commit_only = (type & 0x1000) && !(type & 0x2000);
        if (commit_only)
        {
            hret(s, vm_owned(addr, size) ? addr : 0, 4);
            return;
        }
        uint32_t rs = (size + 65535) & ~65535u;
        if (addr >= g_fixed_lo && (uint64_t)addr + rs <= g_fixed_hi && !(addr & 0xffff) && !vm_overlaps(addr, rs))
        {
            g_vm[addr] = rs;
            logf("[linux] fixed reservation %08x +%u KB granted\n", addr, rs >> 10);
            hret(s, addr, 4);
            return;
        }
        static uint32_t last_failed_size;
        if (rs != last_failed_size)
            logf("[linux] fixed reservation of %u KB at %08x refused (more probes may follow)\n", rs >> 10, addr);
        last_failed_size = rs;
        hret(s, 0, 4);
        return;
    }
    uint32_t p = galloc(size);
    if (p) g_vm[p] = (size + 65535) & ~65535u;
    else logf("[linux] VirtualAlloc of %u KB failed\n", size >> 10);
    hret(s, p, 4);
}
void w_VirtualFree(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0), size = harg(s, 1), type = harg(s, 2);
    auto it = g_vm.find(addr);
    if ((type & 0x8000) && it != g_vm.end())       // MEM_RELEASE of a whole block
    {
#if FNV_HOST64
        if (addr >= g_guest_lo && addr < g_guest_hi) guest_release(addr, it->second);   // arena: reused by map_aligned
        else madvise((void*)(uintptr_t)addr, it->second, MADV_DONTNEED);               // fixed area: keep it reserved
#else
        if (addr < g_fixed_lo || addr >= g_fixed_hi) munmap((void*)(uintptr_t)addr, it->second);
        else madvise((void*)(uintptr_t)addr, it->second, MADV_DONTNEED);   // keep the area reserved, drop the pages
#endif
        g_vm.erase(it);
    }
    else if ((type & 0x4000) && size && vm_owned(addr, size))   // MEM_DECOMMIT: give the pages back, they read as zero
    {
        uint32_t lo = (addr + 4095u) & ~4095u, hi = (addr + size) & ~4095u;
        if (hi > lo) madvise((void*)(uintptr_t)lo, hi - lo, MADV_DONTNEED);
    }
    hret(s, 1, 3);
}
void w_VirtualQuery(FnvCpu& s)
{
    std::lock_guard<std::mutex> lk(g_vm_mx);
    uint32_t addr = harg(s, 0), out = harg(s, 1), base, size;
    memset(gbuf(out), 0, 28);
    if (vm_owned(addr, 1, &base, &size))
    {
        M32(out) = addr & ~4095u; M32(out + 4) = base; M32(out + 8) = 4;
        M32(out + 12) = base + size - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x20000;
    }
    else if (addr >= g_image_lo && addr < g_image_hi)
    {
        M32(out) = addr & ~4095u; M32(out + 4) = g_image_lo; M32(out + 8) = 0x80;
        M32(out + 12) = g_image_hi - (addr & ~4095u); M32(out + 16) = 0x1000; M32(out + 20) = 4; M32(out + 24) = 0x1000000;
    }
    else
    {
        M32(out) = addr & ~4095u; M32(out + 12) = 4096; M32(out + 16) = 0x2000; M32(out + 24) = 0x20000;
    }
    hret(s, 28, 3);
}

struct Override { const char* name; HostFn fn; };
const Override kOverrides[] = {
    {"SHGetFolderPathA", w_SHGetFolderPathA}, {"GetModuleHandleA", w_GetModuleHandleA},
    {"GetModuleHandleW", w_GetModuleHandleW}, {"GetModuleFileNameA", w_GetModuleFileNameA},
#if defined(FNV_GAME_FO3) || defined(FNV_GAME_TES5)
    {"GetModuleFileNameW", w_GetModuleFileNameW},
#endif
    {"LoadLibraryA", w_LoadLibraryA}, {"FreeLibrary", w_FreeLibrary}, {"GetProcAddress", w_GetProcAddress},
    {"MessageBoxA", w_MessageBoxA}, {"ExitProcess", w_ExitProcess}, {"VirtualAlloc", w_VirtualAlloc},
    {"VirtualFree", w_VirtualFree}, {"VirtualQuery", w_VirtualQuery},
};

const PalEntry* const* pal_groups()
{
    static const PalEntry* g[] = {pal_kernel_entries(), pal_user_entries(), pal_input_entries(), pal_sound_entries(),
                                  pal_d3d9_entries(), pal_d3dx_entries(), pal_xaudio2_entries(), nullptr};
    return g;
}

uint32_t lookup_export(const char* name)
{
    static std::mutex mx;
    static std::map<std::string, uint32_t> done;
    std::lock_guard<std::mutex> lk(mx);
    auto it = done.find(name);
    if (it != done.end()) return it->second;
    uint32_t v = 0;
    for (const PalEntry* const* g = pal_groups(); *g; ++g)
        for (const PalEntry* p = *g; p->name && !v; ++p)
            if (!strcmp(p->name, name)) v = fnv_host_register(p->name, p->fn);
    for (const Override& o : kOverrides)
        if (!v && !strcmp(o.name, name)) v = fnv_host_register(o.name, o.fn);
    done[name] = v;
    return v;
}

const ImportInfo* import_info(const char* dll, const char* name)
{
    for (const ImportInfo& im : kImports)
        if (!strcasecmp(im.dll, dll) && !strcmp(im.name, name)) return &im;
    return nullptr;
}

// ---- mapping the exe -----------------------------------------------------------------------------------------------
bool map_exe(const char* path)
{
    PalFile* f = pal_fs_open(path, "rb");
    if (!f) { logf("[linux] cannot open %s\n", path); return false; }
    std::string file;
    char chunk[1 << 16];
    for (size_t n; (n = pal_fs_read(chunk, sizeof chunk, f)) > 0;) file.append(chunk, n);
    pal_fs_close(f);
    const uint8_t* d = (const uint8_t*)file.data();
    uint32_t pe, opt;
    memcpy(&pe, d + 0x3c, 4);
    opt = pe + 24;
    uint16_t nsec, optsize;
    memcpy(&nsec, d + pe + 6, 2);
    memcpy(&optsize, d + pe + 20, 2);
    uint32_t base, img, hdrs, entry_rva, tls_rva, imp_rva, iat_rva;
    memcpy(&base, d + opt + 28, 4);
    memcpy(&img, d + opt + 56, 4);
    memcpy(&hdrs, d + opt + 60, 4);
    memcpy(&entry_rva, d + opt + 16, 4);
    memcpy(&tls_rva, d + opt + 96 + 9 * 8, 4);
    memcpy(&imp_rva, d + opt + 96 + 1 * 8, 4);
    memcpy(&iat_rva, d + opt + 96 + 12 * 8, 4);
    uint32_t span = (img + 0xfffu) & ~0xfffu;
    void* m = mmap((void*)(uintptr_t)base, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                   -1, 0);
    if (m != (void*)(uintptr_t)base)
    {
        logf("[linux] cannot map the exe at %08x-%08x (got %p): is the binary linked above it?\n", base, base + img, m);
        return false;
    }
    if (g_thp) madvise(m, span, MADV_HUGEPAGE);
    memcpy((void*)(uintptr_t)base, d, hdrs);
    for (int i = 0; i < nsec; ++i)
    {
        const uint8_t* sh = d + opt + optsize + 40 * i;
        uint32_t vsize, rva, rsize, raw;
        memcpy(&vsize, sh + 8, 4); memcpy(&rva, sh + 12, 4); memcpy(&rsize, sh + 16, 4); memcpy(&raw, sh + 20, 4);
        memcpy((void*)(uintptr_t)(base + rva), d + raw, std::min(rsize, vsize ? vsize : rsize));
    }
    g_image_lo = base;
    g_image_hi = base + img;
    g_entry = base + entry_rva;
    if (tls_rva)
    {
        uint32_t t = base + tls_rva;
        g_tls_start = M32(t); g_tls_end = M32(t + 4); g_tls_index = M32(t + 8); g_tls_callbacks = M32(t + 12);
        g_tls_zero = M32(t + 16);
        g_has_tls = true;
        M32(g_tls_index) = 0;
    }
    uint32_t imp = base + imp_rva;
    int n = 0, pal = 0, ovr = 0, stubs = 0;
    for (uint32_t desc = imp; M32(desc + 12); desc += 20)
    {
        const char* dll = gstr(base + M32(desc + 12));
        uint32_t names = base + (M32(desc) ? M32(desc) : M32(desc + 16)), slots = base + M32(desc + 16);
        for (int k = 0; M32(names + 4 * k); ++k, ++n)
        {
            uint32_t e = M32(names + 4 * k);
            char ord[16];
            const char* nm;
            if (e & 0x80000000u) { snprintf(ord, sizeof ord, "#%u", e & 0xffff); nm = ord; }
            else nm = gstr(base + e + 2);
            const ImportInfo* im = import_info(dll, nm);
            const char* real = im ? im->real : nm;
            uint32_t v = 0;
            for (const PalEntry* const* g = pal_groups(); *g; ++g)
                for (const PalEntry* p = *g; p->name && !v; ++p)
                    if (!strcmp(p->name, real)) { v = fnv_host_register(p->name, p->fn); ++pal; }
            for (const Override& o : kOverrides)
                if (!v && !strcmp(o.name, real)) { v = fnv_host_register(o.name, o.fn); ++ovr; }
            if (!v)
            {
                if (!im) { logf("[linux] no argument size for %s!%s\n", dll, nm); return false; }
                v = fnv_host_register(im->real, stub);
                g_stub_of[(v - fnv_host_base()) / 16] = im;
                ++stubs;
            }
            M32(slots + 4 * k) = v;
            // direct import calls (RCALLIAT): PAL and override functions only; generic stubs read the host index
            // that fnv_dispatch sets, so they keep going through it
            if (g_stub_of[(v - fnv_host_base()) / 16]) continue;
            uint32_t ix = (slots + 4 * k - (base + iat_rva)) / 4;   // direct import calls (RCALLIAT)
            if (slots + 4 * k >= base + iat_rva && ix < 4096) fnv_iat[ix] = fnv_host_fn(v);
        }
    }
    logf("[linux] exe mapped at %08x-%08x, entry %08x, %d imports: %d PAL, %d host, %d stubs; TLS %s\n", g_image_lo,
         g_image_hi, g_entry, n, pal, ovr, stubs, g_has_tls ? "yes" : "no");
    return true;
}

// What the PC launcher does before the first start: the My Games folder, and Fallout.ini from Fallout_default.ini.
void seed_ini()
{
    std::string dir = g_docs;
    for (const char* sub : {"", "/My Games", "/My Games/" FNV_MYGAMES, "/" FNV_MYGAMES})
        pal_fs_mkdir((dir + sub).c_str());
    const std::string ini = g_docs + "/My Games/" FNV_MYGAMES "/" FNV_INI_BASE ".ini";
    PalStat st;
    if (!pal_fs_stat(ini.c_str(), &st) && pal_fs_copy(FNV_INI_BASE "_default.ini", ini.c_str(), true))
        logf("[linux] created %s from " FNV_INI_BASE "_default.ini\n", ini.c_str());
}

void seed_prefs(int w, int h)
{
    const std::string path = g_docs + "/My Games/" FNV_MYGAMES "/" FNV_INI_BASE "Prefs.ini";
    PalStat st;
    if (pal_fs_stat(path.c_str(), &st)) return;
    if (PalFile* file = pal_fs_open(path.c_str(), "w+b"))
    {
        const std::string prefs = "[Display]\r\nbFull Screen=0\r\niSize W=" + std::to_string(w) + "\r\niSize H=" +
                                  std::to_string(h) + "\r\nsD3DDevice=\"" + pal_d3d9_adapter_name() + "\"\r\n";
        pal_fs_write(prefs.data(), prefs.size(), file);
        pal_fs_close(file);
    }
}

void dump_guest_stack(FnvCpu& s, HostThread* ht, int max)
{
    if (!ht) return;
    for (uint32_t p = s.esp, shown = 0; p >= ht->stack_lo && p + 4 <= ht->stack_hi && (int)shown < max; p += 4)
    {
        uint32_t v = M32(p);
        if (v >= g_image_lo + 0x1005 && v < 0x00fdf000u && M8(v - 5) == 0xe8)
        {
            logf("[linux]   guest stack +%04x: return to %08x\n", p - s.esp, v);
            ++shown;
        }
    }
}

}  // namespace
// the calling guest thread's return addresses (diagnostics outside this file, e.g. pal_d3d9.cpp FNV_RT_BT)
void fnv_host_dump_guest_stack(FnvCpu& s, int max) { dump_guest_stack(s, t_ht, max); }
namespace {
// ---- FNV_SUBMIT_AUDIT (diagnostic): which memory draw submission writes ----------------------------------------------
// fnv_audit_begin() write-protects the exe's .data/.bss (and with FNV_SUBMIT_AUDIT_HEAP=1 the fixed-address heap area;
// never the guest arena: port buffers there are written by threads with SIGSEGV blocked, which kills the process); every
// first write to a page then faults: on_crash records (address, host pc, link register, main thread or not), makes the
// page writable again and returns, so the write proceeds. fnv_audit_end() restores the protection and nothing else.
// The records are dumped by fnv_audit_dump(); pcs are symbolized offline (the binary is linked non-PIE).
struct AuditRec { uint32_t addr; uint32_t main; uint64_t pc, lr; };
static AuditRec g_aud[1 << 20];
static std::atomic<uint32_t> g_naud{0};
static volatile int g_auditing = 0;
static pthread_t g_aud_thread;
static thread_local uintptr_t t_aud_page;
#if defined(__i386__)
static void on_audit_trap(int, siginfo_t*, void* uc)
{
    ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EFL] &= ~0x100;
    if (t_aud_page && g_auditing) mprotect((void*)t_aud_page, 4096, PROT_READ);
    t_aud_page = 0;
}
#endif
// the heap too only with FNV_SUBMIT_AUDIT_HEAP=1: other threads' system calls into protected pages (file reads into heap
// buffers) fail with EFAULT instead of faulting, which corrupts them (a crash on an AI thread in the first try)
static const bool g_audit_heap = getenv("FNV_SUBMIT_AUDIT_HEAP") && atoi(getenv("FNV_SUBMIT_AUDIT_HEAP"));
static bool audit_range(uintptr_t a)
{
    return (a >= 0x01183000u && a < 0x01272000u) || (g_audit_heap && a >= g_fixed_lo && a < g_fixed_hi);
}
static void audit_protect(int prot)
{
    mprotect((void*)(uintptr_t)0x01183000u, 0x01272000u - 0x01183000u, prot);
    if (g_audit_heap && g_fixed_hi > g_fixed_lo) mprotect((void*)(uintptr_t)g_fixed_lo, g_fixed_hi - g_fixed_lo, prot);
}
extern "C" void fnv_audit_begin() { g_aud_thread = pthread_self(); g_auditing = 1; audit_protect(PROT_READ); }
extern "C" void fnv_audit_end() { audit_protect(PROT_READ | PROT_WRITE); __sync_synchronize(); g_auditing = 0; }   // writable first: a fault in between would be taken for a crash
extern "C" void fnv_audit_dump(const char* tag)
{
    uint32_t n = std::min<uint32_t>(g_naud.load(), (uint32_t)(sizeof g_aud / sizeof g_aud[0]));
    logf("[audit] %s: %u first writes per page\n", tag, n);
    for (uint32_t i = 0; i < n; ++i)
        logf("[audit] w %08x pc %llx lr %llx %s\n", g_aud[i].addr, (unsigned long long)g_aud[i].pc, (unsigned long long)g_aud[i].lr,
             g_aud[i].main ? "main" : "other");
    g_naud = 0;
}
void on_crash(int sig, siginfo_t* si, void* uc)
{
    if (g_auditing && sig == SIGSEGV && audit_range((uintptr_t)si->si_addr))
    {
        uintptr_t a = (uintptr_t)si->si_addr;
        uint32_t i = g_naud.fetch_add(1);
        if (i < sizeof g_aud / sizeof g_aud[0])
        {
            uint64_t pc = 0, lr = 0;
#if defined(__aarch64__)
            pc = ((ucontext_t*)uc)->uc_mcontext.pc; lr = ((ucontext_t*)uc)->uc_mcontext.regs[30];
#elif defined(__x86_64__)
            pc = ((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
#elif defined(__i386__)
            pc = ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EIP];
#endif
            g_aud[i] = {(uint32_t)a, pthread_equal(pthread_self(), g_aud_thread) ? 1u : 0u, pc, lr};
        }
        mprotect((void*)(a & ~(uintptr_t)4095), 4096, PROT_READ | PROT_WRITE);
#if defined(__i386__)
        // x86: single-step the writing instruction (trap flag), then re-protect the page in on_audit_trap, so every write
        // is recorded, not only the first per page (main thread; other threads leave the page writable)
        if (pthread_equal(pthread_self(), g_aud_thread))
        {
            t_aud_page = a & ~(uintptr_t)4095;
            ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EFL] |= 0x100;
        }
#endif
        return;
    }
    static std::atomic<int> once;
    if (once++) _exit(4);
    uintptr_t pc = 0, ra = 0;   // ra: the link register, or on i686 the word at the stack top (a call to null)
#if defined(__arm__)
    pc = ((ucontext_t*)uc)->uc_mcontext.arm_pc;
    ra = ((ucontext_t*)uc)->uc_mcontext.arm_lr;
#elif defined(__aarch64__)
    pc = ((ucontext_t*)uc)->uc_mcontext.pc;
    ra = ((ucontext_t*)uc)->uc_mcontext.regs[30];
#elif defined(__x86_64__)
    pc = ((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
    ra = *(uint64_t*)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RSP];
#elif defined(__i386__)
    pc = ((ucontext_t*)uc)->uc_mcontext.gregs[REG_EIP];
    ra = *(uint32_t*)((ucontext_t*)uc)->uc_mcontext.gregs[REG_ESP];
#endif
    logf("[linux] signal %d (%s) at host pc %p (return %p), fault address %p, thread %s\n", sig, strsignal(sig),
         (void*)pc, (void*)ra, si->si_addr, t_ht == g_main_ht ? "main" : "other");
#if defined(__GLIBC__) && !defined(FNV_ANDROID)
    if (sig == SIGABRT)
    {
        // an abort() names no faulting code (pc is in libc): the host call stack, resolved offline against the
        // unstripped binary (sporadic renderer-thread abort during Vulkan start-up on the R36S, 2026-12-25)
        void* bt[32];
        int n = backtrace(bt, 32);
        for (int i = 0; i < n; ++i) logf("[linux]   host frame %d: %p\n", i, bt[i]);
    }
#endif
    if (t_ht)
    {
        FnvCpu& s = t_ht->cpu;
        logf("[linux] guest state (as last written back): eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x"
             " edi=%08x\n", s.eax, s.ecx, s.edx, s.ebx, s.esp, s.ebp, s.esi, s.edi);
        dump_guest_stack(s, t_ht, 24);
    }
    fflush(nullptr);
    if (__llvm_profile_write_file) { logf("[pgo] crash: writing the profile\n"); fflush(nullptr); pgo_write(); }
    _exit(5);
}

void* game_main(void*)
{
    t_ht = g_main_ht = new_thread(16u << 20);
    run_tls_callbacks(t_ht, 1);
    pal_boot_stage(kBootMain);
    logf("[linux] calling the original entry point %08x\n", g_entry);
    uint32_t r = fnv_guest_call(t_ht->cpu, g_entry, nullptr, 0);
    logf("[linux] entry point returned %u\n", r);
    fflush(nullptr);
    _exit((int)r);
}
} // namespace

// ---- runtime and PAL hooks -------------------------------------------------------------------------------------------
uint32_t fnv_host_base() { return 0xf0000000u; }
void fnv_host_log(const char* text) { logf("%s", text); }
bool fnv_host_is_main_thread() { return t_ht && t_ht == g_main_ht; }
void fnv_host_unknown(FnvCpu& s, uint32_t addr) { fnv_rtrap(s, addr, "dispatch to an address with no function"); }
[[noreturn]] void fnv_host_fatal(FnvCpu& s, uint32_t addr, const char* what)
{
    logf("[linux] stopping: %s at %08x (guest esp %08x)\n", what, addr, s.esp);
    for (int i = 0; i < 16; i += 4)
        logf("[linux]   [esp+%02x] %08x %08x %08x %08x\n", 4 * i, M32(s.esp + 4 * i), M32(s.esp + 4 * i + 4),
             M32(s.esp + 4 * i + 8), M32(s.esp + 4 * i + 12));
    dump_guest_stack(s, t_ht, 24);
    fflush(nullptr);
    _exit(3);
}
uint32_t fnv_host_thread_main(uint32_t fn, uint32_t arg)
{
    t_ht = new_thread(4u << 20);
    run_tls_callbacks(t_ht, 2);
    uint32_t args[1] = {arg};
    return fnv_guest_call(t_ht->cpu, fn, args, 1);
}
// the calling OS thread (from fnv_host_spawn) becomes a guest thread (TEB, stack, TLS) and gets its CPU state, for
// host code that runs guest functions on worker threads (parallel culling, fnv_hooks.cpp)
FnvCpu* fnv_host_guest_thread_cpu(uint32_t stack_size)
{
    t_ht = new_thread(stack_size);
    run_tls_callbacks(t_ht, 2);
    return &t_ht->cpu;
}
uintptr_t fnv_host_spawn(void (*fn)(void*), void* arg)
{
    struct P { void (*fn)(void*); void* arg; };
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 8u << 20);     // host stack: deep recursion in lifted code
    pthread_t th;
    pthread_create(&th, &at, [](void* p) -> void* {
        P q = *(P*)p;
        delete (P*)p;
        q.fn(q.arg);
        return nullptr;
    }, new P{fn, arg});
    pthread_detach(th);
    return (uintptr_t)th;
}
void fnv_host_set_priority(uintptr_t, int) {}

// FNV_PIN_MAIN=<core>: the game's main thread gets that core to itself; every other thread of the process is kept off
// it. The engine's tasklet pool is hardcoded to 6 threads (an Xbox 360 leftover), so on the H700's 4 cores the main
// thread was preempted ~800 times a second by its own workers, the renderer, audio and the driver.
// The main thread is pinned when the guest names the process's initial thread "Main"; threads are re-swept from the
// stats thread every 2 s (pin_sweep), which also catches driver, SDL and audio threads that inherit the main mask.
static int g_pin_core = -1;
static std::atomic<pid_t> g_main_tid{0};
static bool pin_mask(cpu_set_t* set, bool main)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (g_pin_core < 0 || g_pin_core >= n || n < 2) return false;
    CPU_ZERO(set);
    for (int c = 0; c < n; ++c)
        if ((c == g_pin_core) == main) CPU_SET(c, set);
    return true;
}
static void pin_sweep()
{
    pid_t main_tid = g_main_tid.load();
    cpu_set_t others;
    if (!main_tid || !pin_mask(&others, false)) return;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/task", (int)getpid());
    if (DIR* d = opendir(path))
    {
        while (dirent* e = readdir(d))
        {
            pid_t tid = (pid_t)atoi(e->d_name);
            if (tid > 0 && tid != main_tid) sched_setaffinity(tid, sizeof others, &others);
        }
        closedir(d);
    }
}
void fnv_host_set_thread_name(uintptr_t token, const char* name)
{
    char n[16];
    snprintf(n, sizeof n, "%s", name);              // the kernel keeps 15 characters
    pthread_setname_np(token ? (pthread_t)token : pthread_self(), n);
    cpu_set_t mine;
    if (!token && !g_main_tid.load() && !strcmp(name, "Main") && gettid() == getpid() && pin_mask(&mine, true))
    {
        g_main_tid = gettid();
        sched_setaffinity(0, sizeof mine, &mine);
        pin_sweep();
        logf("[linux] main thread pinned to core %d, other threads kept off it (FNV_PIN_MAIN)\n", g_pin_core);
    }
}
int64_t fnv_host_wait_foreign(uint32_t, uint32_t) { return -1; }
bool fnv_host_close_foreign(uint32_t) { return false; }
uint32_t fnv_host_image_base() { return g_image_lo; }
const char* fnv_host_exe_path() { return g_exe_path.c_str(); }
uint64_t fnv_host_rdtsc(void)
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() * 3u;
}
void fnv_host_cpuid(int out[4], int leaf, int)
{
    memset(out, 0, 16);
    if (leaf == 0) { out[0] = 1; memcpy(&out[1], "Genu", 4); memcpy(&out[3], "ineI", 4); memcpy(&out[2], "ntel", 4); }
    else if (leaf == 1) { out[0] = 0x000006f2; out[3] = (1 << 0) | (1 << 4) | (1 << 15) | (1 << 23) | (1 << 25) | (1 << 26); }
}

// a consumer that drops the D3D9 command ring (headless runs): the game blocks when the ring is full otherwise
void fnv_linux_drain_ring()
{
    pal_d3d_enable_ring(16u << 20);
    fnv_host_spawn([](void*) {
        D3dRing* r = pal_d3d_ring();
        for (;;)
        {
            uint32_t rd = r->read, w = __atomic_load_n(&r->write, __ATOMIC_ACQUIRE);
            if (rd == w) { usleep(500); continue; }
            uint32_t op = M32(r->data + rd), len = M32(r->data + rd + 4);
            if (op == OP_WRAP) { __atomic_store_n(&r->read, 0u, __ATOMIC_RELEASE); continue; }
            if (op == OP_PRESENT) __atomic_add_fetch(&r->frames_done, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&r->read, rd + 8 + len, __ATOMIC_RELEASE);
        }
    }, nullptr);
}

extern "C" void __llvm_profile_write_file(void) __attribute__((weak));   // PGO-instrumented builds only

__attribute__((weak)) bool fnv_linux_frontend_enabled() { return false; }
__attribute__((weak)) void fnv_linux_frontend_start() {}

// FNV_STACK_PROFILE=<file>: sample the main thread's guest call chain (return addresses at call sites on its guest
// stack, innermost first) about every millisecond, from 10 s after the porch for FNV_STACK_SECONDS (default 60).
// The file holds records [u32 count][count x u32]; scripts/stack_profile.py turns it into inclusive times and a tree.
// cpu.esp is written back at calls, so a leaf body's own frame may be missing: the callers are exact.
void fnv_linux_stack_profile(const char* path)
{
    // FNV_STACK_ALL=1 (2026-12-25): every guest thread, each sample tagged 0x80000000 | thread slot before its count
    // (the AI workers' jobs, e.g. the UI step on a worker); otherwise the main thread only (untagged). The chain is the
    // guest return addresses found on the stack (innermost first), as of the thread's last register write-back (calls).
    struct Args { std::string path; };
    fnv_host_spawn([](void* p) {
        std::string path = ((Args*)p)->path;
        delete (Args*)p;
        double secs = getenv("FNV_STACK_SECONDS") ? atof(getenv("FNV_STACK_SECONDS")) : 60;
        const bool all = getenv("FNV_STACK_ALL") && atoi(getenv("FNV_STACK_ALL"));
#ifdef FNV_GAME_TES5
        const uint32_t text_hi = 0x01060000u;
#else
        const uint32_t text_hi = 0x00fdf000u;
#endif
#ifdef FNV_GAME_TES5
        // Skyrim's boot stage stays "main" (no porch): a fixed delay after start (FNV_STACK_DELAY seconds, default 70)
        while (!g_main_ht) usleep(100000);
        usleep((useconds_t)((getenv("FNV_STACK_DELAY") ? atof(getenv("FNV_STACK_DELAY")) : 70.0) * 1e6));
#else
        while (g_pal_boot.stage < kBootPorch || !g_main_ht) usleep(100000);
        usleep(10u * 1000000u);
#endif
        logf("[profile] sampling %s guest stack for %.0f s\n", all ? "every thread's" : "the main thread's", secs);
        std::vector<uint32_t> buf;
        buf.reserve(16u << 20);
        double end = elapsed() + secs;
        uint32_t samples = 0;
        // FNV_STACK_LOCK=<address>: a spin lock (owner thread id at +0, e.g. Skyrim's BSSpinLock): every round starts
        // with 0xC0000000 | the owner's thread slot (0xff: free or unknown), to see what the holder does
        const uint32_t lock = getenv("FNV_STACK_LOCK") ? (uint32_t)strtoul(getenv("FNV_STACK_LOCK"), nullptr, 0) : 0;
        auto walk = [&](HostThread* ht, uint32_t tag) {
            uint32_t esp = __atomic_load_n(&ht->cpu.esp, __ATOMIC_RELAXED), chain[96];
            uint32_t n = 0;
            for (uint32_t q = esp & ~3u; q >= ht->stack_lo && q + 4 <= ht->stack_hi && n < 96; q += 4)
            {
                uint32_t v = M32(q);
                if (v < g_image_lo + 0x1006 || v >= text_hi) continue;
                bool call = M8(v - 5) == 0xe8 || (M8(v - 6) == 0xff && (M8(v - 5) & 0x38) == 0x10) ||
                            (M8(v - 3) == 0xff && (M8(v - 2) & 0xf8) == 0x50) || (M8(v - 2) == 0xff && (M8(v - 1) & 0xf8) == 0xd0);
                if (call) chain[n++] = v;
            }
            if (tag) buf.push_back(tag);
            buf.push_back(n);
            buf.insert(buf.end(), chain, chain + n);
        };
        while (elapsed() < end)
        {
            if (lock)
            {
                const uint32_t owner = __atomic_load_n((uint32_t*)(uintptr_t)lock, __ATOMIC_RELAXED);
                uint32_t slot = 0xff;
                for (uint32_t i = 0; owner && i < 64; ++i)
                    if (g_all_threads[i] && g_all_threads[i]->gtid == owner) { slot = i; break; }
                buf.push_back(0xC0000000u | slot);
            }
            if (all)
            {
                for (uint32_t i = 0; i < 64; ++i)
                    if (HostThread* ht = g_all_threads[i]) walk(ht, 0x80000000u | i);
            }
            else walk(g_main_ht, 0);
            ++samples;
            usleep(1000);
        }
        if (FILE* f = fopen(path.c_str(), "wb"))
        {
            fwrite(buf.data(), 4, buf.size(), f);
            fclose(f);
        }
        logf("[profile] %u samples written to %s\n", samples, path.c_str());
    }, new Args{path});
}

extern "C" void fnv_dump_threads()
{
    for (int i = 0; i < 64; ++i)
        if (HostThread* ht = g_all_threads[i])
        {
            logf("[linux] thread %d: esp %08x\n", i, ht->cpu.esp);
            dump_guest_stack(ht->cpu, ht, 12);
        }
}

#if defined(__arm__)
// Misaligned VFP loads and stores (FNV_ALIGNED_FP builds type guest floats as word-aligned, so the compiler uses
// VLDR/VSTR, which fault on an address that is not a multiple of 4; arm64 kernels do not fix that up for 32-bit
// tasks). The handler does the access byte-wise on the saved VFP registers and steps over the instruction.
static std::atomic<uint32_t> g_align_fixups{0};
static std::atomic<uint32_t> g_align_pc[64], g_align_n[64];     // per host pc counts (first 64 sites)
static void align_count(uint32_t pc)
{
    for (int i = 0; i < 64; ++i)
    {
        uint32_t v = g_align_pc[i].load(std::memory_order_relaxed);
        if (v == pc) { g_align_n[i].fetch_add(1, std::memory_order_relaxed); return; }
        if (!v)
        {
            uint32_t z = 0;
            if (g_align_pc[i].compare_exchange_strong(z, pc) || z == pc) { g_align_n[i].fetch_add(1); return; }
        }
    }
}
struct VfpFrame { unsigned long magic, size; unsigned long long fpregs[32]; unsigned long fpscr; };
static bool fix_vfp_align(siginfo_t* si, void* ctx)
{
    ucontext_t* uc = (ucontext_t*)ctx;
    uint32_t pc = uc->uc_mcontext.arm_pc;
    if (uc->uc_mcontext.arm_cpsr & 0x20u) return false;           // Thumb: not generated by this build
    uint32_t insn;
    memcpy(&insn, (const void*)(uintptr_t)pc, 4);
    bool ld;
    if ((insn & 0x0F300E00u) == 0x0D100A00u) ld = true;          // VLDR
    else if ((insn & 0x0F300E00u) == 0x0D000A00u) ld = false;    // VSTR
    else return false;
    VfpFrame* vf = nullptr;
    for (char* p = (char*)uc->uc_regspace; p + 8 <= (char*)uc->uc_regspace + sizeof uc->uc_regspace;)
    {
        unsigned long magic = ((unsigned long*)p)[0], size = ((unsigned long*)p)[1];
        if (magic == 0x56465001ul) { vf = (VfpFrame*)p; break; }
        if (!magic || !size) break;
        p += size;
    }
    if (!vf) return false;
    uint8_t* a = (uint8_t*)si->si_addr;
    unsigned vd = (insn >> 12) & 15u, D = (insn >> 22) & 1u;
    if (insn & 0x100u)                                            // double: Dd = D:Vd
    {
        unsigned long long* r = &vf->fpregs[(D << 4) | vd];
        if (ld) memcpy(r, a, 8); else memcpy(a, r, 8);
    }
    else                                                          // single: Sd = Vd:D, half of D(d/2)
    {
        unsigned sn = (vd << 1) | D;
        uint32_t* r = (uint32_t*)&vf->fpregs[sn >> 1] + (sn & 1u);
        if (ld) memcpy(r, a, 4); else memcpy(a, r, 4);
    }
    uc->uc_mcontext.arm_pc = pc + 4;
    align_count(pc);
    if (g_align_fixups.fetch_add(1, std::memory_order_relaxed) < 8)
        logf("[linux] misaligned %s at %p (host pc %08x) emulated\n", ld ? "VLDR" : "VSTR", a, pc);
    return true;
}
#endif
#if defined(__arm__)
static uint32_t g_align_mark;
#define ALIGN_MARK() (g_align_mark = g_align_fixups.load())
#else
#define ALIGN_MARK() ((void)0)
#endif
static void on_bus(int sig, siginfo_t* si, void* ctx)
{
#if defined(__arm__)
    if (si->si_code == BUS_ADRALN && fix_vfp_align(si, ctx)) return;
#endif
    on_crash(sig, si, ctx);
}

#ifdef FNV_ANDROID
// Android (docs/android.md): this runtime is a shared library that a small launcher process loads at 0x20000000
// (android_dlopen_ext into a reserved range) and enters here; the launcher already gives it an empty low 4 GB, so no
// ASLR re-exec.
extern "C" __attribute__((visibility("default"))) int fnv_android_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
#if FNV_HOST64 && !defined(FNV_ANDROID)
    // 64-bit: brk ASLR (randomize_va_space=2) floats the heap to ~1.1-1.5 GB, which collides with the fixed guest
    // arena. Re-exec once with ADDR_NO_RANDOMIZE so the brk is pinned right after bss (deterministic, low) and the
    // arena [0x40000000, 0xa7000000) stays free. Env-guarded against a loop; if execv fails we carry on (rare).
    if (!getenv("FNV_NOASLR"))
    {
        // when started through the bundled loader (distros without /opt), /proc/self/exe is that loader: re-execing
        // would launch the loader as a program again, which parses the game's options as its own. The binary is
        // ET_EXEC at a fixed address, so brk is already deterministic there; skip the re-exec in that case.
        char self[4096];
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        int via_loader = 0;
        if (n > 0) { self[n] = 0; const char* base = strrchr(self, '/'); via_loader = base && !strncmp(base + 1, "ld-", 3); }
        if (!via_loader)
        {
            setenv("FNV_NOASLR", "1", 1);
            unsigned long cur = personality(0xffffffffUL);
            if (cur != (unsigned long)-1) personality(cur | ADDR_NO_RANDOMIZE);
            execv("/proc/self/exe", argv);
        }
    }
#endif
    const char* exe = nullptr;
    const char* docs = nullptr;
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--exe")) exe = argv[i + 1];
        if (!strcmp(argv[i], "--docs")) docs = argv[i + 1];
        if (!strcmp(argv[i], "--log")) g_log = fopen(argv[i + 1], "w");
    }
    if (!g_log) g_log = stdout;
    if (!exe) { logf("usage: fnv_linux --exe <FalloutNV.exe> [--docs <folder>] [--log <file>]\n"); return 2; }
    // one malloc arena (no per-thread mmap'd heaps), and big blocks from mmap so freeing them returns the memory
#ifdef M_ARENA_MAX
    mallopt(M_ARENA_MAX, 1);
#endif
    // (64-bit: memory the guest sees comes from pal.h's low heap, so glibc and the GL driver may allocate anywhere)
    struct sigaction sa = {};
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static char altstack[1 << 16];
    stack_t ss = {altstack, 0, sizeof altstack};
    sigaltstack(&ss, nullptr);
    for (int sig : {SIGSEGV, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, nullptr);
    // an uncaught C++ exception (std::bad_alloc, a std::thread or container error) ends in abort(): log what it was
    std::set_terminate([] {
        const char* what = "unknown";
        try { if (auto e = std::current_exception()) std::rethrow_exception(e); else what = "no exception (terminate)"; }
        catch (const std::exception& x) { logf("[linux] terminate: uncaught %s\n", x.what()); }
        catch (...) { logf("[linux] terminate: uncaught %s exception\n", what); }
        fflush(nullptr);
        abort();
    });
    sa.sa_sigaction = on_bus;
    sigaction(SIGBUS, &sa, nullptr);
#if defined(__i386__)
    if (getenv("FNV_SUBMIT_AUDIT")) { sa.sa_sigaction = on_audit_trap; sigaction(SIGTRAP, &sa, nullptr); }
#endif

    g_exe_path = exe;
    g_docs = docs ? docs : "fnv_docs";
    logf("[linux] %u recompiled functions\n", fnv_function_count());
    // THP on the big anonymous guest mappings (the fixed-address reservation area and the exe image): a few hundred MB
    // of 4 KB pages blow the A53's TLB (19.5M dTLB misses in 20 s on the porch); 2 MB pages mostly remove that.
    // FNV_THP=1 turns it on. The kernel must be in madvise/always mode; madvise fails silently otherwise.
    g_thp = getenv("FNV_THP") && strcmp(getenv("FNV_THP"), "0") != 0;
    const char* mo = getenv("FNV_MEMORY_ORDER");
#if defined(__i386__) || defined(__x86_64__)
    fnv_weak_memory = mo && !strcmp(mo, "weak");
#else
    fnv_weak_memory = !(mo && !strcmp(mo, "x86"));
#endif
    logf("[linux] memory order: %s\n", fnv_weak_memory ? "weak (release stores for lock unlocks)" : "x86 (plain stores)");
    // BSParallelTaskManager workers (PC original: 1). Default 3: device porch 26.6 (1) / 27.0 (2) / 27.2-27.3 (3)
    fnv_ptm_workers = 3;
    if (const char* w = getenv("FNV_PTM_WORKERS")) fnv_ptm_workers = std::max(1, std::min(8, atoi(w)));
    logf("[linux] parallel task workers: %u\n", fnv_ptm_workers);
    if (!map_exe(g_exe_path.c_str())) return 1;
    if (const char* fa = getenv("FNV_FIXED_AREA_MB")) g_fixed_area = (uint32_t)atoi(fa) << 20;
#if FNV_HOST64
    // 64-bit layout (everything guest-accessed below 4 GB; see map_aligned):
    //   exe 0x00400000.. | binary linked low at 0x20000000 | brk pinned right after its bss by the ADDR_NO_RANDOMIZE
    //   re-exec above (ASLR would otherwise float it to ~1.1-1.5 GB) | guest dynamic arena [0x40000000, 0xa7000000)
    //   bump-allocated by map_aligned | fixed area 0xa7000000+1280MB. Guest-visible host memory comes from pal.h's low
    //   heap (in the arena); the brk heap is host-only now, and when it reaches the arena glibc moves on to mmap.
    // The game's fixed-address heap reservations probe baked-in addresses (0xa7000000.. for this exe), so the fixed
    // area is mapped explicitly there. FNV_GUEST_LO_MB moves the arena's start.
    g_fixed_lo = 0xa7000000u;
    g_guest_lo = getenv("FNV_GUEST_LO_MB") ? (uint32_t)atoi(getenv("FNV_GUEST_LO_MB")) << 20 : 0x40000000u;
    g_guest_hi = g_fixed_lo;
    void* fm = mmap((void*)(uintptr_t)g_fixed_lo, g_fixed_area, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    int ferr = errno;
    void* gm = mmap((void*)(uintptr_t)g_guest_lo, g_guest_hi - g_guest_lo, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    int gerr = errno;
    if (fm != (void*)(uintptr_t)g_fixed_lo || gm != (void*)(uintptr_t)g_guest_lo)
    {
        logf("[linux] cannot map fixed %08x (%p errno %d) or guest arena %08x-%08x (%p errno %d)\n", g_fixed_lo, fm,
             ferr, g_guest_lo, g_guest_hi, gm, gerr);
        if (FILE* mp = fopen("/proc/self/maps", "r"))
        {
            char ml[256];
            while (fgets(ml, sizeof ml, mp)) logf("[maps] %s", ml);
            fclose(mp);
        }
        return 1;
    }
    g_guest_cursor = g_guest_lo;
#else
    g_fixed_lo = map_aligned(g_fixed_area, 16u << 20, true);
#endif
    g_fixed_hi = g_fixed_lo + g_fixed_area;
    if (g_thp && g_fixed_lo) madvise((void*)(uintptr_t)g_fixed_lo, g_fixed_area, MADV_HUGEPAGE);
    logf("[linux] fixed-address reservation area %08x-%08x\n", g_fixed_lo, g_fixed_hi);
#if FNV_HOST64
    logf("[linux] guest low arena %08x-%08x (%u MB)\n", g_guest_lo, g_guest_hi, (g_guest_hi - g_guest_lo) >> 20);
    // FNV_MLOCK=1: keep the process resident (no swap-out). Needs a raised RLIMIT_MEMLOCK hard limit
    // (default 8 MB on the clone: setrlimit fails with EPERM for unprivileged users, so this is opt-in and logs).
    if (getenv("FNV_MLOCK") && atoi(getenv("FNV_MLOCK")))
    {
        struct rlimit cur, want { RLIM_INFINITY, RLIM_INFINITY };
        getrlimit(RLIMIT_MEMLOCK, &cur);
        if (setrlimit(RLIMIT_MEMLOCK, &want)) logf("[linux] FNV_MLOCK: setrlimit failed (%s) -- hard limit is %ld KB\n", strerror(errno), (long)cur.rlim_max >> 10);
        // MCL_CURRENT only: MCL_FUTURE locks every faulted page and OOM-kills the game on a 977 MB box (seen
        // 2026-12-27); future heap pages rely on swappiness=0 instead.
        else if (mlockall(MCL_CURRENT)) logf("[linux] FNV_MLOCK: mlockall failed (%s)\n", strerror(errno));
        else logf("[linux] FNV_MLOCK: process locked in RAM\n");
    }
#endif
    std::string dir = g_exe_path.substr(0, g_exe_path.find_last_of('/'));
    pal_fs_chdir(dir.c_str());
    if (chdir(dir.c_str())) logf("[linux] cannot enter %s\n", dir.c_str());
    int w = getenv("FNV_WIDTH") ? atoi(getenv("FNV_WIDTH")) : 640, h = getenv("FNV_HEIGHT") ? atoi(getenv("FNV_HEIGHT")) : 480;
    seed_ini();
    seed_prefs(w, h);
    if (const char* pc = getenv("FNV_PIN_MAIN")) if (*pc) g_pin_core = atoi(pc);
    // boot stages and memory, every second (and on every stage change)
    // FNV_BENCH=<seconds>: 10 s after reaching the porch (FNV_START=quick), measure that long, log "[bench]", exit
    fnv_host_spawn([](void*) {
        uint32_t last = 0;
        const double bench = getenv("FNV_BENCH") ? atof(getenv("FNV_BENCH")) : 0;
        double porch_at = 0, last_t = 0, bench_t0 = 0;
        uint64_t last_frames = 0, bench_f0 = 0;
        // instrumented PGO builds: SIGTERM (a test script stopping the game) writes the profile first, here, then exits
        static volatile sig_atomic_t g_term = 0;
        if (__llvm_profile_write_file) signal(SIGTERM, [](int) { g_term = 1; });
        for (int tick = 0;; ++tick)
        {
            if (g_term) { logf("[pgo] SIGTERM: writing the profile\n"); fflush(nullptr); pgo_write(); _exit(0); }
            // and every minute (each write replaces the file: pgo_write): the counters are cumulative, so a rare crash on
            // a long collection route (the teleport-time pool race, docs/skyrim.md) keeps everything up to the last write
            if (__llvm_profile_write_file && tick && tick % 240 == 0) pgo_write();
            if (tick % 8 == 0) pin_sweep();             // FNV_PIN_MAIN: keep new threads off the main thread's core
            usleep(250000);
            sysstat::tick();
            uint32_t stage = g_pal_boot.stage;
            double now = elapsed();
            uint64_t frames = g_present_count;
            if (stage == kBootPorch && !porch_at) porch_at = now;
            if (tick % 4 == 0)                          // the game's reclaim GC: once a second, from the kernel's view
            {
                extern volatile bool g_fnv_mem_pressure;   // fnv_hooks.cpp
                static MemPressure mp;
                g_fnv_mem_pressure = mp.update();
                static const bool do_trim = [] { const char* v = getenv("FNV_MALLOC_TRIM"); return v && atoi(v); }();  // FNV_MALLOC_TRIM=0 disables
                if (do_trim && g_fnv_mem_pressure)      // return brk-top free chunks from transient churn, at most every 30 s
                {
                    static double last_trim = 0.0;
                    if (now - last_trim >= 30.0)
                    {
                        last_trim = now;
                        const uint64_t b0 = (uint64_t)(uintptr_t)sbrk(0) >> 20;
#ifdef __GLIBC__
                        malloc_trim(0);
#endif
                        logf("[mem] malloc_trim: brk %llu -> %llu MB\n", (unsigned long long)b0,
                             (unsigned long long)((uint64_t)(uintptr_t)sbrk(0) >> 20));
                    }
                }
            }
            if (stage != last || tick % 20 == 0)
            {
                long rss, swap;
                mem_kb(&rss, &swap);
                static const char* names[] = {"start", "main", "main menu", "in the world", "on the porch"};
                static uint32_t last_draws, last_prims;
                uint32_t draws = g_draw_stats[0], prims = g_draw_stats[1];
                double nf = (double)(frames - last_frames);
#if FNV_HOST64
                uint64_t brk_mb = (uint64_t)(uintptr_t)sbrk(0) >> 20;
                uint64_t arena_mb = (uint64_t)(g_guest_cursor - g_guest_lo - g_guest_free_bytes) >> 20;
                logf("[boot] stage: %s, rss %ld MB, swap %ld MB, %.2f fps, %.0f draws %.0f prims per frame, brk %llu MB, arena %llu/%llu MB\n",
                     stage < 5 ? names[stage] : "?", rss >> 10, swap >> 10, last_t ? nf / (now - last_t) : 0.0,
                     nf ? (draws - last_draws) / nf : 0.0, nf ? (prims - last_prims) / nf : 0.0, brk_mb, arena_mb,
                     (uint64_t)(g_guest_hi - g_guest_lo) >> 20);
                { void fnv_heapprof_dump(double); static double hp_last; if (now - hp_last >= 60.0) { hp_last = now; fnv_heapprof_dump(now); } }
                // the platform layer's pools (pal.h PAL_MEM_*): CPU copies of textures and vertex/index buffers, sound
                logf("[mem] pal heap %lld MB, textures %lld MB, buffers %lld MB, vorbis %lld MB (%lld streams), sound %lld MB\n",
                     (long long)(g_pal_mem[PAL_MEM_HEAP] >> 20), (long long)(g_pal_mem[PAL_MEM_TEX] >> 20),
                     (long long)(g_pal_mem[PAL_MEM_BUF] >> 20), (long long)(g_pal_mem[PAL_MEM_VORBIS] >> 20),
                     (long long)g_pal_mem[PAL_MEM_VORBIS_N], (long long)(g_pal_mem[PAL_MEM_SOUND] >> 20));
                static const bool malloc_stats = [] { const char* v = getenv("FNV_MALLOC_STATS"); return v && atoi(v); }();
                if (malloc_stats)  // glibc main-arena attribution: used vs free vs top chunk vs mmap'd (libmali/SDL)
                {
                    struct mallinfo2 mi = mallinfo2();
                    logf("[mem] malloc arena %.1f MB, used %.1f, free %.1f, keepcost %.1f, mmap %.1f MB (%zu regions)\n",
                         (double)mi.arena / 1048576.0, (double)mi.uordblks / 1048576.0, (double)mi.fordblks / 1048576.0,
                         (double)mi.keepcost / 1048576.0, (double)mi.hblkhd / 1048576.0, mi.hblks);
                }
#else
                logf("[boot] stage: %s, rss %ld MB, swap %ld MB, %.2f fps, %.0f draws %.0f prims per frame\n",
                     stage < 5 ? names[stage] : "?", rss >> 10, swap >> 10, last_t ? nf / (now - last_t) : 0.0,
                     nf ? (draws - last_draws) / nf : 0.0, nf ? (prims - last_prims) / nf : 0.0);
#endif
                sysstat::log(now);   // "[sys]": clocks, CPU/GPU use, temperatures over the interval
                last_draws = draws;
                last_prims = prims;
                last = stage;
                last_t = now;
                last_frames = frames;
            }
            if (bench > 0 && porch_at && !bench_t0 && now >= porch_at + 10) { bench_t0 = now; bench_f0 = frames; ALIGN_MARK(); }
            if (bench_t0 && now >= bench_t0 + bench)
            {
                long rss, swap;
                mem_kb(&rss, &swap);
                const char* st = getenv("FNV_START");
                const char* scene = st && !strcmp(st, "house")   ? "in the house"
                                    : st && !strcmp(st, "strip")   ? "on the Strip"
                                    : st && !strncmp(st, "at:", 3) ? st
                                                                    : "on the porch";
                logf("[bench] %.2f fps over %.0f s %s (arrived at %.1f s), rss %ld MB, swap %ld MB\n",
                     (frames - bench_f0) / (now - bench_t0), now - bench_t0, scene, porch_at, rss >> 10, swap >> 10);
#if defined(__arm__)
                logf("[bench] misaligned VFP accesses during the bench window: %u\n", g_align_fixups.load() - g_align_mark);
                logf("[bench] misaligned VFP accesses emulated: %u\n", g_align_fixups.load());
                for (int i = 0; i < 64 && g_align_pc[i].load(); ++i)
                    logf("[bench]   host pc %08x: %u\n", g_align_pc[i].load(), g_align_n[i].load());
#endif
                fflush(nullptr);
                pgo_write();   // instrumented PGO builds: flush before _exit
                _exit(0);
            }
        }
    }, nullptr);
    if (fnv_linux_frontend_enabled()) fnv_linux_frontend_start();
    else if (getenv("FNV_DRAIN_RING")) fnv_linux_drain_ring();   // headless: no ring at all is cheapest (draws dropped)
    if (const char* sp = getenv("FNV_STACK_PROFILE")) fnv_linux_stack_profile(sp);
    if (const char* sc = getenv("FNV_INPUT_SCRIPT")) pal_input_script(sc);
    // FNV_INPUT_FIFO=<path>: a named pipe (made here); each line written to it runs as an FNV_INPUT_SCRIPT (remote key
    // presses for tests, e.g. `echo 0:3f > /tmp/fnv_input` = F5, Skyrim's quicksave)
    if (const char* fp = getenv("FNV_INPUT_FIFO"))
    {
        std::string path(fp);
        mkfifo(path.c_str(), 0600);
        std::thread([path]() {
            for (;;)
            {
                FILE* f = fopen(path.c_str(), "r");
                if (!f) return;
                char line[4096];
                while (fgets(line, sizeof line, f))
                {
                    size_t n = strlen(line);
                    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
                    extern void fnv_teleport_request(const char*) __attribute__((weak));
                    extern void fnv_console_request(const char*) __attribute__((weak));
                    if (n > 4 && !strncmp(line, "coc ", 4) && fnv_teleport_request) fnv_teleport_request(line + 4);   // Skyrim: teleport
                    else if (n > 4 && !strncmp(line, "con ", 4) && fnv_console_request) fnv_console_request(line + 4);   // Skyrim: console command
                    else if (n) pal_input_script(line);
                }
                fclose(f);
            }
        }).detach();
    }
    if (const char* st = getenv("FNV_START")) if (*st)   // empty: no scripted start (plain main menu)
    {
        if (!strcmp(st, "quick")) pal_start_quick();
        else if (!strcmp(st, "house")) pal_start_house();    // stay in Doc Mitchell's house (interior benchmark)
        else if (!strcmp(st, "strip")) pal_start_strip();    // the Strip (worst-case exterior benchmark)
        else if (!strncmp(st, "at:", 3))                      // anywhere: moveto a persistent ref, then setpos/setangle
        {
            if (!pal_start_at(st + 3)) { logf("[linux] FNV_START=at:<ref>[,x,y,z[,angle]], got %s\n", st); return 1; }
        }
        else if (!strncmp(st, "load:", 5) && pal_start_load(st + 5)) {}   // a save made with FNV_SAVE
        else { logf("[linux] unknown FNV_START=%s (quick, house, strip, at:..., load:<save>)\n", st); return 1; }
    }
    if (const char* sv = getenv("FNV_SAVE")) pal_start_save(sv);
    game_main(nullptr);
    return 0;
}

const char* fnv_host_docs() { return g_docs.c_str(); }

// ---- heap profiler (diagnosis builds only: FNV_CFLAGS=-DFNV_HEAPPROF=1, a separate FNV_VARIANT) -------------------------
// Replaces malloc & co. (the executable's definitions win over libc's for every library, libmali's GL driver included;
// the link exports them: FNV_LDFLAGS=-Wl,--export-dynamic) and keeps, for every live block, its size and a call site
// (4 return addresses through the frame records). fnv_heapprof_dump writes the sites holding the most bytes to
// /tmp/heapprof.txt with each address as module+offset (symbolize ours on the PC with llvm-symbolizer).
#if FNV_HEAPPROF
#include <dlfcn.h>
extern "C" void* __libc_malloc(size_t);
extern "C" void __libc_free(void*);
extern "C" void* __libc_calloc(size_t, size_t);
extern "C" void* __libc_realloc(void*, size_t);
extern "C" void* __libc_memalign(size_t, size_t);
namespace heapprof
{
const int kSites = 1 << 16, kSlots = 1 << 22, kDepth = 4;
struct Site { uintptr_t pc[kDepth]; int64_t bytes, blocks; };
struct Slot { uintptr_t p; uint32_t size, site; };
static Site* sites; static Slot* slots;        // mmap'd, never freed
static std::atomic_flag lk = ATOMIC_FLAG_INIT;
static thread_local bool busy;
static thread_local uintptr_t stk_lo, stk_hi;
static std::atomic<long> dropped;
static void lock() { while (lk.test_and_set(std::memory_order_acquire)) {} }
static void unlock() { lk.clear(std::memory_order_release); }
static bool init()
{
    if (slots) return true;
    void* a = mmap(nullptr, sizeof(Site) * kSites, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* b = mmap(nullptr, sizeof(Slot) * (size_t)kSlots, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) return false;
    sites = (Site*)a; slots = (Slot*)b;
    return true;
}
static uint32_t site_of(const uintptr_t* pc)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < kDepth; ++i) h = (h ^ pc[i]) * 1099511628211ull;
    for (uint32_t i = (uint32_t)(h >> 20) & (kSites - 1), n = 0; n < 64; ++n, i = (i + 1) & (kSites - 1))
    {
        Site& s = sites[i];
        if (!s.pc[0]) { memcpy(s.pc, pc, sizeof s.pc); return i; }
        if (!memcmp(s.pc, pc, sizeof s.pc)) return i;
    }
    return 0;
}
static uint32_t slot_hash(uintptr_t p) { return (uint32_t)((p >> 4) * 2654435761u) & (kSlots - 1); }
__attribute__((noinline)) static void stack(uintptr_t* pc)
{
    if (!stk_hi)
    {
        pthread_attr_t at;
        void* lo = nullptr; size_t sz = 0;
        if (pthread_getattr_np(pthread_self(), &at) == 0) { pthread_attr_getstack(&at, &lo, &sz); pthread_attr_destroy(&at); }
        stk_lo = (uintptr_t)lo; stk_hi = (uintptr_t)lo + sz;
        if (!stk_hi) stk_hi = 1;
    }
    uintptr_t* fp = (uintptr_t*)__builtin_frame_address(0);
    fp = (uintptr_t*)fp[0];                       // add()'s frame
    fp = (uintptr_t*)fp[0];                       // the malloc wrapper's frame: its record holds the caller's address
    for (int i = 0; i < kDepth; ++i)
    {
        if (!fp || ((uintptr_t)fp & 7) || (uintptr_t)fp < stk_lo || (uintptr_t)fp + 16 > stk_hi) { pc[i] = 0; continue; }
        pc[i] = fp[1];
        uintptr_t* nfp = (uintptr_t*)fp[0];
        fp = nfp > fp ? nfp : nullptr;
    }
}
__attribute__((noinline)) static void add(void* p, size_t n)
{
    if (!p || busy) return;
    busy = true;
    uintptr_t pc[kDepth];
    stack(pc);
    lock();
    if (init())
    {
        const uint32_t si = site_of(pc);
        uint32_t i = slot_hash((uintptr_t)p), k = 0;
        for (; k < 256 && slots[i].p && slots[i].p != 1; ++k) i = (i + 1) & (kSlots - 1);
        if (k < 256) { slots[i] = {(uintptr_t)p, (uint32_t)n, si}; sites[si].bytes += n; ++sites[si].blocks; }
        else dropped.fetch_add(1);
    }
    unlock();
    busy = false;
}
static void del(void* p)
{
    if (!p || !slots) return;
    lock();
    uint32_t i = slot_hash((uintptr_t)p);
    for (int k = 0; k < 256 && slots[i].p; ++k, i = (i + 1) & (kSlots - 1))
        if (slots[i].p == (uintptr_t)p)
        {
            sites[slots[i].site].bytes -= slots[i].size; --sites[slots[i].site].blocks;
            slots[i].p = 1;                       // tombstone
            break;
        }
    unlock();
}
}
extern "C" void* malloc(size_t n) { void* p = __libc_malloc(n); heapprof::add(p, n); return p; }
extern "C" void free(void* p) { heapprof::del(p); __libc_free(p); }
extern "C" void* calloc(size_t a, size_t b) { void* p = __libc_calloc(a, b); heapprof::add(p, a * b); return p; }
extern "C" void* realloc(void* o, size_t n)
{
    heapprof::del(o);
    void* p = __libc_realloc(o, n);
    if (p) heapprof::add(p, n);
    else if (o && n) heapprof::add(o, malloc_usable_size(o));   // failed: the old block lives on
    return p;
}
extern "C" void* memalign(size_t al, size_t n) { void* p = __libc_memalign(al, n); heapprof::add(p, n); return p; }
extern "C" void* aligned_alloc(size_t al, size_t n) { return memalign(al, n); }
extern "C" int posix_memalign(void** out, size_t al, size_t n)
{
    void* p = __libc_memalign(al, n);
    if (!p) return ENOMEM;
    heapprof::add(p, n); *out = p; return 0;
}
extern "C" void* valloc(size_t n) { return memalign(4096, n); }
extern "C" void* pvalloc(size_t n) { return memalign(4096, (n + 4095) & ~(size_t)4095); }
void fnv_heapprof_dump(double now)
{
    using namespace heapprof;
    if (!sites) return;
    busy = true;
    static std::vector<std::pair<int64_t, uint32_t>> top;
    std::vector<Site> snap;
    top.clear(); top.reserve(kSites); snap.reserve(40);   // no allocation (or free: del() locks) while the lock is held
    lock();
    int64_t total = 0, nblocks = 0;
    for (uint32_t i = 0; i < (uint32_t)kSites; ++i)
        if (sites[i].pc[0] || sites[i].bytes) { total += sites[i].bytes; nblocks += sites[i].blocks; if (sites[i].bytes > 65536) top.push_back({sites[i].bytes, i}); }
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    if (top.size() > 40) top.erase(top.begin() + 40, top.end());
    for (auto& t : top) snap.push_back(sites[t.second]);
    unlock();
    if (FILE* f = fopen("/tmp/heapprof.txt", "a"))
    {
        fprintf(f, "=== t=%.0f live %.1f MB in %lld blocks (dropped %ld) ===\n", now, total / 1048576.0, (long long)nblocks, dropped.load());
        for (auto& s : snap)
        {
            fprintf(f, "%8.2f MB %7lld", s.bytes / 1048576.0, (long long)s.blocks);
            for (int k = 0; k < kDepth; ++k)
            {
                Dl_info di{};
                if (s.pc[k] && dladdr((void*)s.pc[k], &di) && di.dli_fname)
                {
                    const char* b = strrchr(di.dli_fname, '/');
                    fprintf(f, "  %s+%lx", b ? b + 1 : di.dli_fname, (unsigned long)(s.pc[k] - (uintptr_t)di.dli_fbase));
                }
                else fprintf(f, "  %lx", (unsigned long)s.pc[k]);
            }
            fputc('\n', f);
        }
        fclose(f);
    }
    busy = false;
}
#else
void fnv_heapprof_dump(double) {}
#endif
