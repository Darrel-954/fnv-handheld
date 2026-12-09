// PAL DirectShow: the filter graph the game's music player builds around its own decoder filter (RunAudioChannel
// 0x830b30). The graph accepts the filter, runs on a clock and reports position, duration and completion, so the music
// logic advances tracks as on Windows. CoCreateInstance(CLSID_FilterGraph) creates it. The track is played by a sink:
// the page's player in the browser; natively (pal_dshow_enable_sink) libmpg123, loaded with dlopen, decodes it into the
// DirectSound mixer (pal_sound_set_music), and the decoded length becomes the graph's duration.
#include "pal_com.h"

#include <string.h>

#include <string>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include <algorithm>
#include <chrono>
#include <mutex>
#ifndef __EMSCRIPTEN__
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <algorithm>
#include <vector>
#include "pal_sound.h"
#endif

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))
const double kTrackSeconds = 120.0;          // nominal length (the decoder filter is not asked)

double now_s()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool g_sink;                                 // a music player is attached (browser)

// the page's player (web/recomp/index.html fnvMusic): 1 play from position, 2 pause, 3 stop, 4 volume, 5 seek
void native_sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos);
void sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos)
{
#ifdef __EMSCRIPTEN__
    if (!g_sink) return;
    MAIN_THREAD_EM_ASM({
        if (globalThis.fnvMusic) globalThis.fnvMusic($0, $1, UTF8ToString($2), $3, $4);
    }, (uint32_t)id, cmd, file.c_str(), volume, pos);
#else
    if (g_sink) native_sink(id, cmd, file, volume, pos);
#endif
}

struct Graph
{
    uint32_t filter = 0;
    std::string file;                        // the track (pal_media_last_open when the graph was made)
    double duration = 0;                     // from the page once it has decoded the file (0: not known yet)
    int state = 0;                           // 0 stopped, 1 paused, 2 running
    double pos = 0, started = 0;             // position at the last state change, and when it started running
    bool completed = false, reported = false;
    int32_t volume = 0, balance = 0;
    uint32_t obj[6] = {};                    // filter graph/builder, control, audio, position, event, seeking
    uint32_t refs = 1;                       // across all six interfaces (COM identity); 0: released, playback stopped
    std::mutex mx;
    double position()
    {
        double p = state == 2 ? pos + now_s() - started : pos;
        double len = duration > 0 ? duration : kTrackSeconds;
        if (p >= len) { p = len; completed = true; }
        return p;
    }
};

#ifndef __EMSCRIPTEN__
// ---- native music player: libmpg123 (dlopen) into the DirectSound mixer -------------------------------------------
namespace mp3 {
struct H;
int (*init)();
H* (*make)(const char*, int*);
int (*open)(H*, const char*);
int (*close)(H*);
void (*del)(H*);
int (*getformat)(H*, long*, int*, int*);
int (*format_none)(H*);
int (*format)(H*, long, int, int);
int (*read)(H*, void*, size_t, size_t*);
int64_t (*length64)(H*);
int64_t (*seek64)(H*, int64_t, int);
bool ok;
bool load()
{
    static bool tried;
    if (tried) return ok;
    tried = true;
    void* l = dlopen("libmpg123.so.0", RTLD_NOW);
    if (!l) { fnv_host_log("[music] libmpg123 not found: no music\n"); return false; }
#define SYM(v, n) v = (decltype(v))dlsym(l, n)
    SYM(init, "mpg123_init"); SYM(make, "mpg123_new"); SYM(open, "mpg123_open"); SYM(close, "mpg123_close");
    SYM(del, "mpg123_delete"); SYM(getformat, "mpg123_getformat"); SYM(format_none, "mpg123_format_none");
    SYM(format, "mpg123_format"); SYM(read, "mpg123_read"); SYM(length64, "mpg123_length64"); SYM(seek64, "mpg123_seek64");
    if (!length64) SYM(length64, "mpg123_length");       // 64-bit hosts: off_t is 64 bits
    if (!seek64) SYM(seek64, "mpg123_seek");
#undef SYM
    ok = init && make && open && close && del && getformat && format_none && format && read && length64 && seek64;
    if (ok) init();
    fnv_host_log(ok ? "[music] libmpg123 loaded\n" : "[music] libmpg123 lacks symbols: no music\n");
    return ok;
}
}  // namespace mp3

struct Track
{
    uintptr_t id = 0;
    std::string file;
    mp3::H* h = nullptr;
    long rate = 44100;
    int channels = 2;
    std::vector<int16_t> pcm;          // decoded, not yet played
    size_t at = 0;                     // frames of pcm consumed
    double frac = 0;                   // resampling phase
    float gain = 1, cur = 0;           // target and current gain (ramped: no clicks)
    bool playing = false, eof = false;
};
std::mutex g_tmx;
std::vector<Track*> g_tracks;

float vol_gain(int32_t v) { return v <= -10000 ? 0.f : v >= 0 ? 1.f : powf(10.f, v / 2000.f); }

Track* track_for(uintptr_t id)
{
    for (Track* t : g_tracks) if (t->id == id) return t;
    return nullptr;
}
bool track_open(Track* t, double pos)
{
    if (t->h) { mp3::close(t->h); mp3::del(t->h); t->h = nullptr; }
    int err = 0;
    t->h = mp3::make(nullptr, &err);
    if (!t->h) return false;
    mp3::format_none(t->h);
    for (long r : {8000L, 11025L, 12000L, 16000L, 22050L, 24000L, 32000L, 44100L, 48000L}) mp3::format(t->h, r, 1 | 2, 0xd0);   // mono|stereo, s16
    if (mp3::open(t->h, t->file.c_str()) != 0) { mp3::del(t->h); t->h = nullptr; return false; }
    int enc = 0;
    mp3::getformat(t->h, &t->rate, &t->channels, &enc);
    if (pos > 0) mp3::seek64(t->h, (int64_t)(pos * t->rate), 0);
    t->pcm.clear(); t->at = 0; t->frac = 0; t->eof = false;
    return true;
}
double track_length(Track* t)
{
    int64_t n = t->h ? mp3::length64(t->h) : -1;
    return n > 0 && t->rate > 0 ? (double)n / t->rate : 0;
}

void music_mix(float* out, uint32_t n)                    // mixer thread
{
    std::lock_guard<std::mutex> lk(g_tmx);
    for (Track* t : g_tracks)
    {
        if (!t->playing || !t->h) continue;
        double step = (double)t->rate / PAL_AUDIO_RATE;
        for (uint32_t i = 0; i < n; ++i)
        {
            size_t f = t->at + (size_t)t->frac;
            while (f + 1 >= t->pcm.size() / t->channels && !t->eof)
            {                                              // refill: drop what was played, decode the next chunk
                size_t used = std::min(t->at, t->pcm.size() / t->channels);
                t->pcm.erase(t->pcm.begin(), t->pcm.begin() + used * t->channels);
                t->at -= used; f = t->at + (size_t)t->frac;
                int16_t tmp[4608];
                size_t got = 0;
                int r = mp3::read(t->h, tmp, sizeof tmp, &got);
                t->pcm.insert(t->pcm.end(), tmp, tmp + got / 2);
                if (r != 0 && r != -10 && got == 0) t->eof = true;   // -10: MPG123_NEW_FORMAT
            }
            size_t frames = t->pcm.size() / t->channels;
            if (f >= frames) { t->playing = false; break; }    // end of the track
            size_t f2 = f + 1 < frames ? f + 1 : f;
            float x = (float)(t->frac - floor(t->frac));
            t->cur += (t->gain - t->cur) * 0.002f;
            for (int c = 0; c < 2; ++c)
            {
                int ch = t->channels > 1 ? c : 0;
                float a = t->pcm[f * t->channels + ch] / 32768.f, b = t->pcm[f2 * t->channels + ch] / 32768.f;
                out[2 * i + c] += (a + (b - a) * x) * t->cur;
            }
            t->frac += step;
            size_t whole = (size_t)t->frac;
            t->at += whole; t->frac -= whole;
        }
    }
}

void native_sink(uintptr_t id, int cmd, const std::string& file, int32_t volume, double pos)
{
    if (!mp3::load()) return;
    std::lock_guard<std::mutex> lk(g_tmx);
    Track* t = track_for(id);
    if (!t)
    {
        if (cmd != 1) return;
        t = new Track;
        t->id = id;
        t->file = file;
        g_tracks.push_back(t);
    }
    switch (cmd)
    {
    case 1:                                                // play from pos
        if (!t->h && !track_open(t, pos))
        {
            char m[300];
            snprintf(m, sizeof m, "[music] cannot open %s\n", file.c_str());
            fnv_host_log(m);
            return;
        }
        t->gain = vol_gain(volume);
        t->playing = true;
        {
            Graph* g = (Graph*)id;
            double len = track_length(t);
            if (len > 0) g->duration = len;              // the caller holds g->mx
            char m[300];
            snprintf(m, sizeof m, "[music] play %s at %.1f s (%.1f s, %ld Hz, volume %d)\n", file.c_str(), pos, len, t->rate, volume);
            fnv_host_log(m);
        }
        break;
    case 2: t->playing = false; break;                     // pause
    case 3:                                                // stop: rewind
        t->playing = false;
        if (t->h) { mp3::close(t->h); mp3::del(t->h); t->h = nullptr; }
        {
            char m[300];
            snprintf(m, sizeof m, "[music] stop %s\n", t->file.c_str());
            fnv_host_log(m);
        }
        break;
    case 6:                                                // graph released
        t->playing = false;
        if (t->h) { mp3::close(t->h); mp3::del(t->h); t->h = nullptr; }
        g_tracks.erase(std::find(g_tracks.begin(), g_tracks.end(), t));
        delete t;
        break;
    case 4: t->gain = vol_gain(volume); break;
    case 5: if (t->h) track_open(t, pos); break;           // seek
    }
}

#endif

Graph* G(FnvCpu& s) { return (Graph*)com_host(A(0)); }

void qi(FnvCpu& s)
{
    Graph* g = G(s);
    uint32_t d1 = M32(A(1)), out = A(2);
    int i = d1 == 0x56a868a9u || d1 == 0x56a8689fu || d1 == 0 ? 0 : d1 == 0x56a868b1u ? 1 : d1 == 0x56a868b3u ? 2 :
            d1 == 0x56a868b2u ? 3 : (d1 == 0x56a868b6u || d1 == 0x56a868c0u) ? 4 : d1 == 0x36b73880u ? 5 : -1;
    if (i < 0 || !g->obj[i]) { M32(out) = 0; RET(0x80004002u, 3); }
    M32(out) = g->obj[i];
    ++M32(g->obj[i] + 8);
    ++g->refs;
    RET(0, 3);
}
// AddRef/Release count for the whole graph. Windows stops a graph that is destroyed while running: the game releases
// the main menu theme's graph without Stop when a new game starts, and the theme played on to its end over the
// game's own music.
void g_AddRef(FnvCpu& s) { Graph* g = G(s); ++M32(A(0) + 8); RET(++g->refs, 1); }
void g_Release(FnvCpu& s)
{
    Graph* g = G(s);
    if (M32(A(0) + 8)) --M32(A(0) + 8);
    if (g->refs && !--g->refs)
    {
        std::lock_guard<std::mutex> lk(g->mx);
        if (g->state != 0) { g->state = 0; sink((uintptr_t)g, 3, g->file, g->volume, 0); }
        sink((uintptr_t)g, 6, g->file, g->volume, 0);                 // forget the track
    }
    RET(g->refs, 1);
}
void ok(FnvCpu& s, int n) { hret(s, 0, n); }
void ok1(FnvCpu& s) { ok(s, 1); }
void ok2(FnvCpu& s) { ok(s, 2); }
void ok3(FnvCpu& s) { ok(s, 3); }
void ok4(FnvCpu& s) { ok(s, 4); }
void ok6(FnvCpu& s) { ok(s, 6); }
void ok9(FnvCpu& s) { ok(s, 9); }
void notimpl(FnvCpu& s, int n) { hret(s, 0x80004001u, n); }

// IFilterGraph / IGraphBuilder
void gb_AddFilter(FnvCpu& s) { Graph* g = G(s); g->filter = A(1); if (A(1)) ++M32(A(1) + 8); RET(0, 3); }

// IMediaControl
void mc_set(FnvCpu& s, int st)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->pos = g->position();
    if (st == 0) g->pos = g->completed ? 0 : g->pos;
    int was = g->state;
    g->state = st;
    g->started = now_s();
    if (st == 2 && was != 2) sink((uintptr_t)g, 1, g->file, g->volume, g->pos);
    else if (st == 1 && was == 2) sink((uintptr_t)g, 2, g->file, g->volume, g->pos);
    else if (st == 0 && was != 0) sink((uintptr_t)g, 3, g->file, g->volume, 0);
}
void mc_Run(FnvCpu& s) { mc_set(s, 2); RET(0, 1); }
void mc_Pause(FnvCpu& s) { mc_set(s, 1); RET(0, 1); }
void mc_Stop(FnvCpu& s) { mc_set(s, 0); RET(0, 1); }
void mc_GetState(FnvCpu& s) { M32(A(2)) = (uint32_t)G(s)->state; RET(0, 3); }

// IBasicAudio
void ba_put_Volume(FnvCpu& s)
{
    Graph* g = G(s);
    if (g->volume != (int32_t)A(1)) { g->volume = (int32_t)A(1); sink((uintptr_t)g, 4, g->file, g->volume, 0); }
    RET(0, 2);
}
void ba_get_Volume(FnvCpu& s) { M32(A(1)) = (uint32_t)G(s)->volume; RET(0, 2); }
void ba_put_Balance(FnvCpu& s) { G(s)->balance = (int32_t)A(1); RET(0, 2); }
void ba_get_Balance(FnvCpu& s) { M32(A(1)) = (uint32_t)G(s)->balance; RET(0, 2); }

// IMediaPosition (REFTIME = double seconds; by-value doubles take two stack words)
void put_double(uint32_t p, double v) { memcpy((void*)(uintptr_t)p, &v, 8); }
double arg_double(FnvCpu& s, int i) { double v; uint32_t w[2] = {A(i), A(i + 1)}; memcpy(&v, w, 8); return v; }
void mp_get_Duration(FnvCpu& s) { Graph* g = G(s); put_double(A(1), g->duration > 0 ? g->duration : kTrackSeconds); RET(0, 2); }
void mp_put_CurrentPosition(FnvCpu& s)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->pos = arg_double(s, 1);
    g->started = now_s();
    g->completed = g->reported = false;
    if (g->state == 2) sink((uintptr_t)g, 5, g->file, g->volume, g->pos);
    RET(0, 3);
}
void mp_get_CurrentPosition(FnvCpu& s) { Graph* g = G(s); std::lock_guard<std::mutex> lk(g->mx); put_double(A(1), g->position()); RET(0, 2); }
void mp_get_double_zero(FnvCpu& s) { put_double(A(1), 0); RET(0, 2); }
void mp_get_Rate(FnvCpu& s) { put_double(A(1), 1.0); RET(0, 2); }
void mp_put_double(FnvCpu& s) { RET(0, 3); }
void mp_Can(FnvCpu& s) { M32(A(1)) = 0xffffffffu; RET(0, 2); }       // OATRUE

// IMediaEvent(Ex)
void me_GetEventHandle(FnvCpu& s) { M32(A(1)) = 0; RET(0, 2); }
void me_GetEvent(FnvCpu& s)
{
    Graph* g = G(s);
    std::lock_guard<std::mutex> lk(g->mx);
    g->position();
    if (g->completed && !g->reported)
    {
        g->reported = true;
        M32(A(1)) = 1;                                                // EC_COMPLETE
        M32(A(2)) = 0;
        M32(A(3)) = 0;
        RET(0, 5);
    }
    RET(0x80004004u, 5);                                              // E_ABORT: no event
}
void me_WaitForCompletion(FnvCpu& s) { M32(A(2)) = 0; RET(0x80040013u, 3); }

// IDispatch's four methods, shared by the dispatch-based interfaces
ComCustom disp(const char* n, uint32_t b) { return ComCustom{n, b, [](FnvCpu& s) { hret(s, 0x80004001u, 0); }}; }

ComClass* graph_class(int i)
{
    static ComClass* cls[6];
    if (cls[i]) return cls[i];
    switch (i)
    {
    case 0:
        cls[0] = com_class_custom("IGraphBuilder", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release}, {"AddFilter", 12, gb_AddFilter},
            {"RemoveFilter", 8, ok2}, {"EnumFilters", 8, [](FnvCpu& s) { notimpl(s, 2); }},
            {"FindFilterByName", 12, [](FnvCpu& s) { M32(A(2)) = 0; hret(s, 0x80040216u, 3); }},
            {"ConnectDirect", 16, ok4}, {"Reconnect", 8, ok2}, {"Disconnect", 8, ok2}, {"SetDefaultSyncSource", 4, ok1},
            {"Connect", 12, ok3}, {"Render", 8, ok2}, {"RenderFile", 12, ok3}, {"AddSourceFilter", 16, ok4},
            {"SetLogFile", 8, ok2}, {"Abort", 4, ok1}, {"ShouldOperationContinue", 4, ok1}});
        break;
    case 1:
        cls[1] = com_class_custom("IMediaControl", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"Run", 4, mc_Run}, {"Pause", 4, mc_Pause}, {"Stop", 4, mc_Stop}, {"GetState", 12, mc_GetState},
            {"RenderFile", 8, ok2}, {"AddSourceFilter", 12, ok3}, {"get_FilterCollection", 8, ok2},
            {"get_RegFilterCollection", 8, ok2}, {"StopWhenReady", 4, mc_Stop}});
        break;
    case 2:
        cls[2] = com_class_custom("IBasicAudio", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"put_Volume", 8, ba_put_Volume}, {"get_Volume", 8, ba_get_Volume}, {"put_Balance", 8, ba_put_Balance},
            {"get_Balance", 8, ba_get_Balance}});
        break;
    case 3:
        cls[3] = com_class_custom("IMediaPosition", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"get_Duration", 8, mp_get_Duration}, {"put_CurrentPosition", 12, mp_put_CurrentPosition},
            {"get_CurrentPosition", 8, mp_get_CurrentPosition}, {"get_StopTime", 8, mp_get_Duration},
            {"put_StopTime", 12, mp_put_double}, {"get_PrerollTime", 8, mp_get_double_zero},
            {"put_PrerollTime", 12, mp_put_double}, {"put_Rate", 12, mp_put_double}, {"get_Rate", 8, mp_get_Rate},
            {"CanSeekForward", 8, mp_Can}, {"CanSeekBackward", 8, mp_Can}});
        break;
    case 4:
        cls[4] = com_class_custom("IMediaEventEx", {
            {"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release},
            {"GetTypeInfoCount", 8, nullptr}, {"GetTypeInfo", 16, nullptr}, {"GetIDsOfNames", 24, nullptr}, {"Invoke", 36, nullptr},
            {"GetEventHandle", 8, me_GetEventHandle}, {"GetEvent", 20, me_GetEvent},
            {"WaitForCompletion", 12, me_WaitForCompletion}, {"CancelDefaultHandling", 8, ok2},
            {"RestoreDefaultHandling", 8, ok2}, {"FreeEventParams", 16, ok4}, {"SetNotifyWindow", 16, ok4},
            {"SetNotifyFlags", 8, ok2}, {"GetNotifyFlags", 8, [](FnvCpu& s) { M32(A(1)) = 0; hret(s, 0, 2); }}});
        break;
    default:
        cls[5] = com_class_custom("IMediaSeeking", {{"QueryInterface", 12, qi}, {"AddRef", 4, g_AddRef}, {"Release", 4, g_Release}});
        break;
    }
    (void)ok6; (void)ok9;
    return cls[i];
}
} // namespace

// CoCreateInstance(CLSID_FilterGraph, ...): the graph's IFilterGraph interface; 0 for other classes
uint32_t pal_dshow_create(uint32_t clsid)
{
    if (M32(clsid) != 0xe436ebb3u) return 0;
    Graph* g = new Graph;
    g->file = pal_media_last_open();
    for (int i = 0; i < 6; ++i) g->obj[i] = com_new(graph_class(i), g);
    return g->obj[0];
}

void pal_dshow_enable_sink()
{
    g_sink = true;
#ifndef __EMSCRIPTEN__
    pal_sound_set_music(music_mix);
#endif
}

// the page reports a track's length once decoded
extern "C"
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
void fnv_music_duration(uint32_t id, double seconds)
{
    Graph* g = (Graph*)(uintptr_t)id;
    std::lock_guard<std::mutex> lk(g->mx);
    g->duration = seconds;
}
