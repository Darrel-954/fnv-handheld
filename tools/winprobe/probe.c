/* Stub steam_api.dll for running the stock (Steamless) FalloutNV.exe under Wine,
 * plus a probe at BSTempEffectParticle::AttachModel's "use master model or clone"
 * check (0x006893ed: cmp eax,2 / ja). Logs model name, refcount, attach flags.
 * Same Steam behaviour as the port (pal_user.cpp: everything returns 0). */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static FILE *g_log;
#define S(n) __declspec(dllexport) int __cdecl n(void) { return 0; }
S(SteamAPI_Init) S(SteamAPI_IsSteamRunning) S(SteamAPI_RegisterCallback)
S(SteamAPI_UnregisterCallback) S(SteamAPI_RunCallbacks) S(SteamAPI_Shutdown)
S(SteamApps) S(SteamFriends) S(SteamUser) S(SteamUserStats) S(SteamUtils)

static DWORD g_t0;
static volatile LONG n_attach, n_cache, n_master, n_clear, n_clear_nonempty;

/* called with eax = refcount, ecx = model (NiAVObject*), edx = BSTempEffectParticle* (this) */
void __cdecl probe_log(unsigned rc, const unsigned char *model, const unsigned char *self, unsigned flags)
{
    InterlockedIncrement(&n_master);
    if (!g_log) return;
    const char *name = *(const char *const *)(model + 8);
    fprintf(g_log, "%7lu attach rc=%u %s model=%p flags=%x name=%s\n",
            GetTickCount() - g_t0, rc, rc <= 2 ? "MASTER" : "clone ", model, flags,
            name ? name : "?");
    fflush(g_log);
}

/* At 0x6893ed: eax = refcount, ecx = model, ebp = frame (this at [ebp-0x10c], flags at [ebp+0x40]). */
__attribute__((naked)) void probe_stub(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "pushl 0x40(%%ebp)\n\t"
        "pushl -0x10c(%%ebp)\n\t"
        "pushl %%ecx\n\t"
        "pushl %%eax\n\t"
        "call _probe_log\n\t"
        "addl $16, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "cmpl $2, %%eax\n\t"
        "ja 1f\n\t"
        "pushl $0x6893f2\n\t"
        "ret\n"
        "1:\n\t"
        "pushl $0x689406\n\t"
        "ret\n" ::: "memory");
}

/* BSMasterParticleSystem::ClearUnreferencedEmitters (0x00c5e080) entry: dump the emitter list
 * of each master system about once a second. List node: next at +0, object at +8. */
struct mps_seen { const unsigned char *sys; DWORD t; };
static struct mps_seen g_seen[64];

void __cdecl mps_log(const unsigned char *sys)
{
    DWORD now = GetTickCount();
    int i, slot = -1;
    InterlockedIncrement(&n_clear);
    if (*(const unsigned *)(sys + 0xb4)) InterlockedIncrement(&n_clear_nonempty);
    if (!g_log) return;
    for (i = 0; i < 64; i++) {
        if (g_seen[i].sys == sys) { slot = i; break; }
        if (!g_seen[i].sys && slot < 0) slot = i;
    }
    if (slot < 0) return;
    if (g_seen[slot].sys == sys && now - g_seen[slot].t < 1000) return;
    g_seen[slot].sys = sys; g_seen[slot].t = now;
    unsigned size = *(const unsigned *)(sys + 0xb4);
    if (!size) return;
    const char *sname = *(const char *const *)(sys + 8);
    fprintf(g_log, "%7lu [mps] %p %s list %u live %u\n", now - g_t0, sys, sname ? sname : "?", size,
            *(const unsigned short *)(sys + 0xb8));
    const unsigned char *node = *(const unsigned char *const *)(sys + 0xac);
    for (i = 0; node && i < 16; i++, node = *(const unsigned char *const *)node) {
        const unsigned char *o = *(const unsigned char *const *)(node + 8);
        if (!o) continue;
        const char *on = *(const char *const *)(o + 8);
        fprintf(g_log, "          emitter %p rc=%u flags=%x name=%s chain:", o, *(const unsigned *)(o + 4),
                *(const unsigned *)(o + 0x30), on ? on : "?");
        const unsigned char *p = *(const unsigned char *const *)(o + 0x18);
        int d;
        for (d = 0; p && d < 24; d++) {
            const char *pn = *(const char *const *)(p + 8);
            fprintf(g_log, " %s(rc%u,f%x)", pn ? pn : "-", *(const unsigned *)(p + 4), *(const unsigned *)(p + 0x30));
            p = *(const unsigned char *const *)(p + 0x18);
        }
        fprintf(g_log, "\n");
    }
    fflush(g_log);
}

__attribute__((naked)) void mps_stub(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "pushl %%ecx\n\t"
        "call _mps_log\n\t"
        "addl $4, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "pushl %%ebp\n\t"
        "movl %%esp, %%ebp\n\t"
        "subl $0x38, %%esp\n\t"
        "pushl $0xc5e086\n\t"
        "ret\n" ::: "memory");
}

/* 0x006893d8: cmp dword [ebp-0x18],0 / jne 0x68944e. [ebp-0x18] = particle-cache object (or 0),
 * [ebp-0x10] = loaded model (NiPointer), [ebp+0x40] = attach flags. */
void __cdecl cache_log(const unsigned char *cached, const unsigned char *model, unsigned flags)
{
    const char *name = model ? *(const char *const *)(model + 8) : 0;
    InterlockedIncrement(&n_cache);
    if (!g_log) return;
    fprintf(g_log, "%7lu cache %s flags=%x cachePtr=%p tes=%p model=%p rc=%u name=%s\n", GetTickCount() - g_t0,
            cached ? "HIT " : "miss", flags, cached, *(void **)0x11dea10, model, model ? *(const unsigned *)(model + 4) : 0,
            name ? name : "?");
    fflush(g_log);
}

__attribute__((naked)) void cache_stub(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "pushl 0x40(%%ebp)\n\t"
        "pushl -0x10(%%ebp)\n\t"
        "pushl -0x18(%%ebp)\n\t"
        "call _cache_log\n\t"
        "addl $12, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "cmpl $0, -0x18(%%ebp)\n\t"
        "jne 1f\n\t"
        "pushl $0x6893de\n\t"
        "ret\n"
        "1:\n\t"
        "pushl $0x68944e\n\t"
        "ret\n" ::: "memory");
}

__attribute__((naked)) void attach_stub(void)
{
    __asm__ volatile(
        "lock incl _n_attach\n\t"
        "pushl %%ebp\n\t"
        "movl %%esp, %%ebp\n\t"
        "pushl $-1\n\t"
        "pushl $0x689315\n\t"
        "ret\n" ::: "memory");
}

void __cdecl add_log(const unsigned char *model)
{
    const char *name = model ? *(const char *const *)(model + 8) : 0;
    if (!g_log) return;
    fprintf(g_log, "%7lu cache add model=%p rc=%u name=%s\n", GetTickCount() - g_t0, model,
            model ? *(const unsigned *)(model + 4) : 0, name ? name : "?");
    fflush(g_log);
}

__attribute__((naked)) void add_stub(void)
{
    __asm__ volatile(
        "pushal\n\t"
        "pushfl\n\t"
        "pushl 0x28(%%esp)\n\t"
        "call _add_log\n\t"
        "addl $4, %%esp\n\t"
        "popfl\n\t"
        "popal\n\t"
        "pushl %%ebp\n\t"
        "movl %%esp, %%ebp\n\t"
        "pushl $-1\n\t"
        "pushl $0x45a9a5\n\t"
        "ret\n" ::: "memory");
}

static DWORD WINAPI heartbeat(LPVOID p)
{
    LONG last[5] = {-1};
    (void)p;
    for (;;) {
        Sleep(2000);
        LONG c[5] = {n_attach, n_cache, n_master, n_clear, n_clear_nonempty};
        if (memcmp(c, last, sizeof c) && g_log) {
            fprintf(g_log, "%7lu [hits] attach %ld cache %ld master %ld clear %ld clear_nonempty %ld\n",
                    GetTickCount() - g_t0, c[0], c[1], c[2], c[3], c[4]);
            fflush(g_log);
            memcpy(last, c, sizeof c);
        }
    }
    return 0;
}

static void patch_jmp(unsigned addr, void *to)
{
    DWORD old;
    unsigned char *p = (unsigned char *)addr;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xe9;
    *(int *)(p + 1) = (int)((unsigned char *)to - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID r)
{
    (void)h; (void)r;
    if (reason == DLL_PROCESS_ATTACH) {
        const unsigned char *site = (const unsigned char *)0x6893ed;
        g_t0 = GetTickCount();
        g_log = fopen("probe.log", "w");
        /* expect 83 f8 02 77 14 */
        if (site[0] == 0x83 && site[1] == 0xf8 && site[2] == 0x02 && site[3] == 0x77) {
            patch_jmp(0x6893ed, (void *)probe_stub);
            if (g_log) fprintf(g_log, "probe installed\n");
        } else if (g_log) fprintf(g_log, "unexpected bytes, probe not installed\n");
        {
            const unsigned char *a = (const unsigned char *)0x689310;
            if (a[0] == 0x55 && a[1] == 0x8b && a[2] == 0xec && a[3] == 0x6a && a[4] == 0xff) {
                patch_jmp(0x689310, (void *)attach_stub);
                if (g_log) fprintf(g_log, "attach probe installed\n");
            }
            CreateThread(0, 0, heartbeat, 0, 0, 0);
            const unsigned char *d = (const unsigned char *)0x45a9a0;
            if (d[0] == 0x55 && d[1] == 0x8b && d[2] == 0xec && d[3] == 0x6a && d[4] == 0xff) {
                patch_jmp(0x45a9a0, (void *)add_stub);
                if (g_log) fprintf(g_log, "add probe installed\n");
            }
        }
        {
            const unsigned char *c = (const unsigned char *)0x6893d8;
            if (c[0] == 0x83 && c[1] == 0x7d && c[2] == 0xe8 && c[3] == 0x00 && c[4] == 0x75) {
                patch_jmp(0x6893d8, (void *)cache_stub);
                if (g_log) fprintf(g_log, "cache probe installed\n");
            }
        }
        {
            const unsigned char *m = (const unsigned char *)0xc5e080;
            if (m[0] == 0x55 && m[1] == 0x8b && m[2] == 0xec && m[3] == 0x83 && m[4] == 0xec && m[5] == 0x38) {
                patch_jmp(0xc5e080, (void *)mps_stub);
                if (g_log) fprintf(g_log, "mps probe installed\n");
            }
        }
        if (g_log) fflush(g_log);
    }
    return TRUE;
}
