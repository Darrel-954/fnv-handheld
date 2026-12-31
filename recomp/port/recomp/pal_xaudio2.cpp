// PAL sound group, part 2: XAudio2 2.6/2.7 and X3DAudio 1.7 (Skyrim). (Claude, 2026-12-24)
// XAudio2 is a COM engine object (CoCreateInstance, pal_user.cpp) with plain-vtable voices. An engine thread (a guest
// thread, so the game's IXAudio2VoiceCallback / IXAudio2EngineCallback methods run on it as on Windows) processes
// 10 ms passes of 480 frames at 48 kHz: source voices (16-bit / 8-bit / float PCM read from the game's buffers; xWMA
// decoded with the system's libavcodec, loaded with dlopen) are resampled (linear), filtered (XAudio2's state-variable
// filter), scaled by voice and channel volumes and routed through their output matrices into submix voices (by
// processing stage) and the mastering voice, which is folded to stereo. The result goes into a small ring that the
// DirectSound mixer adds to its output (pal_sound_set_extra), so the Linux SDL sink plays both. Effects (reverb) are
// accepted and not run: a voice with an effect passes its input through. Operation sets apply at once.
// Callbacks are collected under the engine lock and run after it is released (the game may submit buffers from them).
// FNV_XAUDIO_LOG=1: voice creation, formats and the routing to the log.
#include "pal_com.h"
#include "pal_sound.h"

#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

FnvCpu* fnv_host_guest_thread_cpu(uint32_t stack_size) __attribute__((weak));

namespace {
#define A(i) harg(s, (i))
#define RET(v, n) return hret(s, (uint32_t)(v), (n))
#define RETC(v) do { s.eax = (uint32_t)(v); s.esp += 4; return; } while (0)

const uint32_t kQuantum = 480;                     // frames per pass (10 ms at 48 kHz)
const int g_xlog = getenv("FNV_XAUDIO_LOG") ? atoi(getenv("FNV_XAUDIO_LOG")) : 0;   // 2: every source-voice call

float F(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
uint32_t U(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
void xlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void xlog(const char* fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fnv_host_log(buf);
}

double tnow() { using namespace std::chrono; return duration<double>(steady_clock::now().time_since_epoch()).count(); }
#define XT(...) do { if (g_xlog >= 2) xlog(__VA_ARGS__); } while (0)

// ---- xWMA through libavcodec (dlopen; the struct fields used are the stable leading ones, the rest go by AVOption) --
struct Av
{
    bool tried = false, ok = false;
    void* (*find_by_name)(const char*);
    void* (*alloc_ctx)(const void*);
    int (*open2)(void*, const void*, void**);
    void (*free_ctx)(void**);
    void* (*params_alloc)();
    void (*params_free)(void**);
    int (*params_to_ctx)(void*, const void*);
    void* (*packet_alloc)();
    void (*packet_free)(void**);
    int (*send_packet)(void*, const void*);
    int (*receive_frame)(void*, void*);
    void (*flush)(void*);
    void* (*frame_alloc)();
    void (*frame_free)(void**);
    int (*opt_set_int)(void*, const char*, int64_t, int);
    int (*opt_set)(void*, const char*, const char*, int);
    void* (*mallocz)(size_t);
} g_av;

bool av_load()
{
    if (g_av.tried) return g_av.ok;
    g_av.tried = true;
    void* h = nullptr;
    for (const char* n : {"libavcodec.so", "libavcodec.so.63", "libavcodec.so.62", "libavcodec.so.61", "libavcodec.so.60",
                          "libavcodec.so.59", "libavcodec.so.58"})
        if ((h = dlopen(n, RTLD_NOW | RTLD_GLOBAL))) break;
    if (!h) { xlog("[xaudio] libavcodec not found: xWMA (music) is silent%c", 10); return false; }
#define SYM(f, n) (*(void**)&g_av.f = dlsym(h, n))
    bool ok = SYM(find_by_name, "avcodec_find_decoder_by_name") && SYM(alloc_ctx, "avcodec_alloc_context3") &&
              SYM(open2, "avcodec_open2") && SYM(free_ctx, "avcodec_free_context") &&
              SYM(params_alloc, "avcodec_parameters_alloc") && SYM(params_free, "avcodec_parameters_free") &&
              SYM(params_to_ctx, "avcodec_parameters_to_context") && SYM(packet_alloc, "av_packet_alloc") &&
              SYM(packet_free, "av_packet_free") && SYM(send_packet, "avcodec_send_packet") &&
              SYM(receive_frame, "avcodec_receive_frame") && SYM(flush, "avcodec_flush_buffers") &&
              SYM(frame_alloc, "av_frame_alloc") && SYM(frame_free, "av_frame_free") &&
              SYM(opt_set_int, "av_opt_set_int") && SYM(opt_set, "av_opt_set") && SYM(mallocz, "av_mallocz");
#undef SYM
    if (!ok) { xlog("[xaudio] libavcodec lacks a needed function: xWMA is silent%c", 10); return false; }
    g_av.ok = true;
    xlog("[xaudio] libavcodec loaded for xWMA%c", 10);
    return true;
}

struct Wma
{
    void* ctx = nullptr;
    void* pkt = nullptr;
    void* frame = nullptr;
    uint32_t channels = 2, block = 0;
};

Wma* wma_open(uint32_t tag, uint32_t ch, uint32_t rate, uint32_t avg, uint32_t block)
{
    if (!av_load()) return nullptr;
    const void* codec = g_av.find_by_name(tag == 0x162 ? "wmapro" : "wmav2");
    if (!codec) { xlog("[xaudio] no %s decoder%c", tag == 0x162 ? "wmapro" : "wmav2", 10); return nullptr; }
    void* ctx = g_av.alloc_ctx(codec);
    void* par = g_av.params_alloc();
    // AVCodecParameters: codec_type, codec_id, codec_tag, extradata, extradata_size (unchanged since FFmpeg 3)
    *(int32_t*)par = 1;                                                   // AVMEDIA_TYPE_AUDIO
    *(int32_t*)((char*)par + 4) = *(const int32_t*)((const char*)codec + 20);   // AVCodec.id
    uint8_t* extra = (uint8_t*)g_av.mallocz(6 + 64);                     // xWMA's WMAv2 flags (FFmpeg xwma.c): 31
    extra[4] = 31;
    *(uint8_t**)((char*)par + 16) = extra;
    *(int32_t*)((char*)par + 24) = 6;
    g_av.params_to_ctx(ctx, par);
    g_av.params_free(&par);
    g_av.opt_set_int(ctx, "ar", rate, 0);
    g_av.opt_set_int(ctx, "b", (int64_t)avg * 8, 0);
    g_av.opt_set_int(ctx, "block_align", block, 0);
    if (g_av.opt_set(ctx, "ch_layout", ch == 1 ? "mono" : "stereo", 0) < 0) g_av.opt_set_int(ctx, "ac", ch, 0);
    if (g_av.open2(ctx, codec, nullptr) < 0) { xlog("[xaudio] xWMA decoder did not open (%u ch %u Hz block %u)%c", ch, rate, block, 10); g_av.free_ctx(&ctx); return nullptr; }
    Wma* w = new Wma;
    w->ctx = ctx; w->pkt = g_av.packet_alloc(); w->frame = g_av.frame_alloc(); w->channels = ch; w->block = block;
    return w;
}

// one buffer's packets -> interleaved float
void wma_decode(Wma* w, const uint8_t* data, uint32_t bytes, std::vector<float>& out)
{
    std::vector<uint8_t> pad(w->block + 64);
    for (uint32_t off = 0; off + w->block <= bytes; off += w->block)
    {
        memcpy(pad.data(), data + off, w->block);
        memset(pad.data() + w->block, 0, 64);
        // AVPacket: buf, pts, dts, data, size
        *(uint8_t**)((char*)w->pkt + 24) = pad.data();
        *(int32_t*)((char*)w->pkt + 32) = (int32_t)w->block;
        if (g_av.send_packet(w->ctx, w->pkt) < 0) continue;
        while (g_av.receive_frame(w->ctx, w->frame) == 0)
        {
            // AVFrame: data[8], linesize[8], extended_data, width, height, nb_samples, format
            uint8_t** ext = *(uint8_t***)((char*)w->frame + 96);
            int n = *(int32_t*)((char*)w->frame + 112), fmt = *(int32_t*)((char*)w->frame + 116);
            size_t at = out.size();
            out.resize(at + (size_t)n * w->channels);
            for (int i = 0; i < n; ++i)
                for (uint32_t c = 0; c < w->channels; ++c)
                {
                    float v = 0;
                    if (fmt == 8) v = ((const float*)ext[c])[i];                                 // FLTP
                    else if (fmt == 3) v = ((const float*)ext[0])[i * w->channels + c];          // FLT
                    else if (fmt == 6) v = ((const int16_t*)ext[c])[i] / 32768.f;                // S16P
                    else if (fmt == 1) v = ((const int16_t*)ext[0])[i * w->channels + c] / 32768.f;  // S16
                    out[at + (size_t)i * w->channels + c] = v;
                }
        }
    }
}

// ---- voices -----------------------------------------------------------------------------------------------------
struct XBuf
{
    uint32_t flags, bytes, data, begin, length, loop_begin, loop_len, loop_count, ctx;
    bool started = false, decoded = false;
    std::vector<float> pcm;                         // decoded xWMA (interleaved): a window starting at frame win_base
    uint32_t frames = 0;                            // total frames in the buffer
    // xWMA: XAUDIO2_BUFFER_WMA's packet table (guest pointer to cumulative decoded bytes, 16-bit PCM, per packet), so
    // the length is known without decoding and packets are decoded as playback reaches them (a whole music track
    // decoded at its start was ~70-90 MB of floats and seconds of CPU on the H700: a memory-pressure stall, 2026-12-24)
    uint32_t cum = 0, npk = 0, next_pk = 0, win_base = 0;
};

struct Voice;
struct Send { Voice* dst; std::vector<float> matrix; bool set; };

struct Voice
{
    int kind = 0;                                   // 0 source, 1 submix, 2 mastering
    uint32_t obj = 0, flags = 0, in_ch = 2, in_rate = 48000, stage = 0;
    float volume = 1;
    std::vector<float> chvol;                       // per channel
    std::vector<Send> sends;
    bool has_effect = false;
    int ftype = 0; float ffreq = 1, foneoverq = 1;  // XAUDIO2_FILTER_PARAMETERS (LowPass, max frequency: off)
    std::vector<float> flow, fband;
    // source
    uint32_t tag = 1, bits = 16, block = 4, avg = 0, callback = 0;
    float ratio = 1, max_ratio = 2;
    bool started = false, dead = false;
    std::deque<XBuf> queue;
    double pos = 0;                                 // frame position in the current buffer
    double played = 0;                              // samples played (XAUDIO2_VOICE_STATE)
    Wma* wma = nullptr;
    std::vector<float> acc;                         // submix / mastering input for this pass (in_ch x kQuantum)
};

std::recursive_mutex g_xm;
std::vector<Voice*> g_voices;
uint64_t g_created = 0;                             // voices ever made (the log: against the live ones)
Voice* g_master = nullptr;
uint32_t g_engine_cb = 0;
bool g_engine_started = false, g_thread_started = false;
uint32_t g_engine_obj = 0;
std::atomic<uint64_t> g_passes{0}, g_submits{0};

// the output ring the DirectSound mixer drains (pal_sound_set_extra)
const uint32_t kRing = 8192;
float g_ring[kRing * 2];
std::atomic<uint32_t> g_rw{0}, g_rr{0};

Voice* voice(FnvCpu& s) { return (Voice*)com_host(A(0)); }
Voice* voice_of(uint32_t obj) { return obj ? (Voice*)com_host(obj) : nullptr; }

uint32_t out_channels(const Voice* v) { return v->in_ch; }

std::vector<float> default_matrix(uint32_t src, uint32_t dst)
{
    std::vector<float> m(src * dst, 0.f);
    if (src == 1) { for (uint32_t d = 0; d < dst && d < 2; ++d) m[d] = dst == 1 ? 1.f : 0.7071f; }
    else for (uint32_t c = 0; c < src && c < dst; ++c) m[src * c + c] = 1.f;
    return m;
}

void set_sends(Voice* v, uint32_t list)
{
    v->sends.clear();
    if (!list)
    {
        if (g_master && v != g_master) v->sends.push_back({g_master, default_matrix(out_channels(v), g_master->in_ch), false});
        return;
    }
    uint32_t n = M32(list), p = M32(list + 4);
    for (uint32_t i = 0; i < n; ++i)
        if (Voice* d = voice_of(M32(p + 8 * i + 4)))
            v->sends.push_back({d, default_matrix(out_channels(v), d->in_ch), false});
}

// ---- pending callbacks (run after the lock is released) ---------------------------------------------------------
struct Cb { uint32_t obj, slot, a1; int nargs; };
std::vector<Cb> g_cbs;
void queue_cb(uint32_t obj, uint32_t slot, uint32_t a1, int nargs) { if (obj) g_cbs.push_back({obj, slot, a1, nargs}); }
enum { kPassStart, kPassEnd, kStreamEnd, kBufferStart, kBufferEnd, kLoopEnd, kVoiceError };

void run_cb(FnvCpu* cpu, const Cb& c)
{
    uint32_t fn = M32(M32(c.obj) + 4 * c.slot);
    uint32_t args[2] = {c.obj, c.a1};
    fnv_guest_call(*cpu, fn, args, c.nargs);
}

// ---- mixing -------------------------------------------------------------------------------------------------------
// xWMA with a packet table: make frame f decoded (the window keeps a little history for the interpolation)
uint32_t wma_start(const Voice* v, const XBuf& b, uint32_t k) { return k ? M32(b.cum + 4 * (k - 1)) / (2 * v->in_ch) : 0; }
void wma_need(Voice* v, XBuf& b, uint32_t f)
{
    const uint32_t ch = v->in_ch;
    if (f < b.win_base)                             // a jump back (loop): restart at the packet holding f
    {
        uint32_t k = 0;
        while (k + 1 < b.npk && wma_start(v, b, k + 1) <= f) ++k;
        g_av.flush(v->wma->ctx);
        b.pcm.clear(); b.next_pk = k; b.win_base = wma_start(v, b, k);
    }
    while (f >= b.win_base + b.pcm.size() / ch && b.next_pk < b.npk)
    {
        uint32_t have = (uint32_t)(b.pcm.size() / ch);
        if (have > 8192 && f > b.win_base + 4096)   // drop what has played, keeping 64 frames
        {
            uint32_t drop = std::min(f - b.win_base - 64, have);
            b.pcm.erase(b.pcm.begin(), b.pcm.begin() + (size_t)drop * ch);
            b.win_base += drop;
        }
        uint32_t off = b.next_pk * v->wma->block;
        if (off + v->wma->block > b.bytes) { b.next_pk = b.npk; break; }
        wma_decode(v->wma, (const uint8_t*)(uintptr_t)b.data + off, v->wma->block, b.pcm);
        ++b.next_pk;
    }
}
float sample(const Voice* v, const XBuf& b, uint32_t f, uint32_t c)
{
    if (v->wma)
    {
        if (f < b.win_base) return 0.f;
        size_t i = (size_t)(f - b.win_base) * v->in_ch + c;
        return i < b.pcm.size() ? b.pcm[i] : 0.f;
    }
    uint32_t a = b.data + f * v->block;
    if (v->tag == 3) return F(M32(a + 4 * c));
    if (v->bits == 8) return ((int)M8(a + c) - 128) / 128.f;
    return (int16_t)M16(a + 2 * c) / 32768.f;
}

void prepare(Voice* v, XBuf& b)
{
    if (v->wma && !b.decoded)
    {
        b.decoded = true;
        if (b.cum && b.npk)                         // streamed: length from the packet table, packets on demand
        {
            b.frames = M32(b.cum + 4 * (b.npk - 1)) / (2 * v->in_ch);
            b.pcm.clear(); b.next_pk = 0; b.win_base = 0;
            g_av.flush(v->wma->ctx);
            xlog("[xaudio] xWMA streamed: %u packets of %u bytes, %u frames (%.0f s at %u Hz)%c", b.npk, v->wma->block, b.frames,
                 (double)b.frames / v->in_rate, v->in_rate, 10);
        }
        else
        {
            wma_decode(v->wma, (const uint8_t*)(uintptr_t)b.data, b.bytes, b.pcm);
            b.frames = (uint32_t)(b.pcm.size() / v->in_ch);
        }
    }
    else if (!v->wma) b.frames = v->block ? b.bytes / v->block : 0;
}

// one pass of a source voice into tmp (in_ch x kQuantum); false: nothing produced. The reference version (sample() per
// channel and output frame); mix_source below produces the same floats in runs (FNV_XAUDIO_REF=1 uses this one).
bool mix_source_ref(Voice* v, float* tmp)
{
    if (!v->started || v->queue.empty()) return false;
    const uint32_t ch = v->in_ch;
    double step = (double)v->in_rate * v->ratio / PAL_AUDIO_RATE;
    bool any = false;
    int guard = 0;
    for (uint32_t i = 0; i < kQuantum && !v->queue.empty();)
    {
        XBuf& b = v->queue.front();
        if (!b.started) { b.started = true; prepare(v, b); v->pos = b.begin; queue_cb(v->callback, kBufferStart, b.ctx, 2); }
        uint32_t end = b.length ? b.begin + b.length : b.frames;
        if (end > b.frames) end = b.frames;
        uint32_t lend = b.loop_count ? (b.loop_len ? b.loop_begin + b.loop_len : end) : end;
        if (lend > end) lend = end;
        uint32_t f = (uint32_t)v->pos;
        if (f >= lend)
        {
            if (b.loop_count && lend > b.loop_begin)
            {
                v->pos -= lend - b.loop_begin;
                if (b.loop_count != 255) --b.loop_count;
                queue_cb(v->callback, kLoopEnd, b.ctx, 2);
                if (++guard > 64) break;
                continue;
            }
            uint32_t ctx = b.ctx, fl = b.flags;
            XT("[xt] %.3f %08x buffer end (ctx %08x, %u frames)%c", tnow(), v->obj, ctx, b.frames, 10);
            v->queue.pop_front();
            v->pos = 0;
            queue_cb(v->callback, kBufferEnd, ctx, 2);
            if (fl & 0x40) queue_cb(v->callback, kStreamEnd, 0, 1);    // XAUDIO2_END_OF_STREAM
            if (++guard > 64) break;
            continue;
        }
        uint32_t f2 = f + 1 < lend ? f + 1 : f;
        if (v->wma && b.npk) wma_need(v, b, f2);
        float t = (float)(v->pos - f);
        for (uint32_t c = 0; c < ch; ++c)
        {
            float a = sample(v, b, f, c);
            tmp[i * ch + c] = a + (sample(v, b, f2, c) - a) * t;
        }
        any = true;
        v->pos += step;
        v->played += step;
        ++i;
    }
    return any;
}

// Runs of output frames from one buffer while the source frame stays inside it (and, for xWMA, inside the decoded
// window), the sample format picked once per run: the same arithmetic as mix_source_ref frame by frame (position in
// double, t = (float)(pos - f), a + (b - a) * t), so the output is bit-identical. The clone's intro profile had the
// engine thread at 19% of a core, nearly all of it the per-frame buffer checks and format dispatch (2026-12-31).
template <int FMT>   // 0: 16-bit PCM, 1: float PCM, 2: 8-bit PCM, 3: decoded xWMA window
static uint32_t mix_run(Voice* v, XBuf& b, float* tmp, uint32_t i, uint32_t lend, double step)
{
    const uint32_t ch = v->in_ch, blk = v->block;
    const uint8_t* data = (const uint8_t*)(uintptr_t)b.data;
    auto load = [&](uint32_t f, uint32_t c) -> float {
        if (FMT == 3)
        {
            if (f < b.win_base) return 0.f;
            size_t k = (size_t)(f - b.win_base) * ch + c;
            return k < b.pcm.size() ? b.pcm[k] : 0.f;
        }
        const uint8_t* q = data + (size_t)f * blk;
        if (FMT == 1) { float x; memcpy(&x, q + 4 * c, 4); return x; }
        if (FMT == 2) return ((int)q[c] - 128) / 128.f;
        int16_t x; memcpy(&x, q + 2 * c, 2); return x / 32768.f;
    };
    const uint32_t i0 = i;
    while (i < kQuantum)
    {
        const uint32_t f = (uint32_t)v->pos;
        if (f >= lend) break;
        const uint32_t f2 = f + 1 < lend ? f + 1 : f;
        if (FMT == 3 && b.npk && (f2 < b.win_base || f2 >= b.win_base + b.pcm.size() / ch) && (f2 < b.win_base || b.next_pk < b.npk))
            wma_need(v, b, f2);
        const float t = (float)(v->pos - f);
        float* o = tmp + (size_t)i * ch;
        for (uint32_t c = 0; c < ch; ++c)
        {
            const float a = load(f, c);
            o[c] = a + (load(f2, c) - a) * t;
        }
        v->pos += step;
        v->played += step;
        ++i;
    }
    return i - i0;
}

static const bool g_xaudio_ref = getenv("FNV_XAUDIO_REF") && atoi(getenv("FNV_XAUDIO_REF"));
bool mix_source_fast(Voice* v, float* tmp);
// FNV_XAUDIO_CHECK=1 (testing): PCM voices also run the reference on a copy each pass; any difference in the samples,
// position or callbacks is logged (xWMA voices are left out: the copy would share the decoder)
static const bool g_xaudio_check = getenv("FNV_XAUDIO_CHECK") && atoi(getenv("FNV_XAUDIO_CHECK"));
static uint64_t g_check_passes = 0, g_check_bad = 0;
bool mix_source(Voice* v, float* tmp)
{
    if (g_xaudio_ref) return mix_source_ref(v, tmp);
    if (!g_xaudio_check || v->wma) return mix_source_fast(v, tmp);
    Voice copy = *v;
    std::vector<float> ref(v->in_ch * kQuantum, 0.f);
    const size_t ncb = g_cbs.size();
    bool ra = mix_source_ref(&copy, ref.data());
    std::vector<Cb> refcb(g_cbs.begin() + ncb, g_cbs.end());
    g_cbs.resize(ncb);
    bool fa = mix_source_fast(v, tmp);
    bool same = ra == fa && copy.pos == v->pos && copy.played == v->played && copy.queue.size() == v->queue.size() &&
                refcb.size() == g_cbs.size() - ncb && !memcmp(ref.data(), tmp, ref.size() * 4);
    for (size_t k = 0; same && k < refcb.size(); ++k)
        same = refcb[k].obj == g_cbs[ncb + k].obj && refcb[k].slot == g_cbs[ncb + k].slot && refcb[k].a1 == g_cbs[ncb + k].a1;
    ++g_check_passes;
    if (!same && g_check_bad++ < 20) xlog("[xaudio] check: voice %08x differs from the reference (tag %u, %u bits, %u ch)%c", v->obj, v->tag, v->bits, v->in_ch, 10);
    if (g_check_passes % 20000 == 0) xlog("[xaudio] check: %llu voice passes compared, %llu differ%c", (unsigned long long)g_check_passes, (unsigned long long)g_check_bad, 10);
    return fa;
}
bool mix_source_fast(Voice* v, float* tmp)
{
    if (!v->started || v->queue.empty()) return false;
    double step = (double)v->in_rate * v->ratio / PAL_AUDIO_RATE;
    bool any = false;
    int guard = 0;
    for (uint32_t i = 0; i < kQuantum && !v->queue.empty();)
    {
        XBuf& b = v->queue.front();
        if (!b.started) { b.started = true; prepare(v, b); v->pos = b.begin; queue_cb(v->callback, kBufferStart, b.ctx, 2); }
        uint32_t end = b.length ? b.begin + b.length : b.frames;
        if (end > b.frames) end = b.frames;
        uint32_t lend = b.loop_count ? (b.loop_len ? b.loop_begin + b.loop_len : end) : end;
        if (lend > end) lend = end;
        uint32_t f = (uint32_t)v->pos;
        if (f >= lend)
        {
            if (b.loop_count && lend > b.loop_begin)
            {
                v->pos -= lend - b.loop_begin;
                if (b.loop_count != 255) --b.loop_count;
                queue_cb(v->callback, kLoopEnd, b.ctx, 2);
                if (++guard > 64) break;
                continue;
            }
            uint32_t ctx = b.ctx, fl = b.flags;
            XT("[xt] %.3f %08x buffer end (ctx %08x, %u frames)%c", tnow(), v->obj, ctx, b.frames, 10);
            v->queue.pop_front();
            v->pos = 0;
            queue_cb(v->callback, kBufferEnd, ctx, 2);
            if (fl & 0x40) queue_cb(v->callback, kStreamEnd, 0, 1);    // XAUDIO2_END_OF_STREAM
            if (++guard > 64) break;
            continue;
        }
        uint32_t n = v->wma ? mix_run<3>(v, b, tmp, i, lend, step) : v->tag == 3 ? mix_run<1>(v, b, tmp, i, lend, step)
                   : v->bits == 8 ? mix_run<2>(v, b, tmp, i, lend, step) : mix_run<0>(v, b, tmp, i, lend, step);
        if (n) any = true;
        i += n;
    }
    return any;
}

void filter(Voice* v, float* buf, uint32_t ch)
{
    if (v->ftype == 0 && v->ffreq >= 1.f) return;   // low-pass at the maximum frequency: off
    if (v->flow.size() != ch) { v->flow.assign(ch, 0.f); v->fband.assign(ch, 0.f); }
    const float f = v->ffreq, q = v->foneoverq;
    // the state variable filter per channel, the output tap picked once (was per sample; same arithmetic)
    auto run = [&](auto tap) {
        for (uint32_t c = 0; c < ch; ++c)
        {
            float lo = v->flow[c], bp = v->fband[c];
            for (uint32_t i = 0; i < kQuantum; ++i)
            {
                float in = buf[i * ch + c];
                lo += f * bp;
                float hi = in - lo - q * bp;
                bp += f * hi;
                buf[i * ch + c] = tap(lo, bp, hi);
            }
            v->flow[c] = lo; v->fband[c] = bp;
        }
    };
    if (v->ftype == 0) run([](float lo, float, float) { return lo; });
    else if (v->ftype == 1) run([](float, float bp, float) { return bp; });
    else if (v->ftype == 2) run([](float, float, float hi) { return hi; });
    else run([](float lo, float, float hi) { return hi + lo; });
}

void route(Voice* v, const float* buf, uint32_t ch)
{
    for (Send& sd : v->sends)
    {
        Voice* d = sd.dst;
        if (d->dead) continue;
        uint32_t dc = d->in_ch;
        if (d->acc.size() != dc * kQuantum) d->acc.assign(dc * kQuantum, 0.f);
        if (sd.matrix.size() != ch * dc) sd.matrix = default_matrix(ch, dc);
        for (uint32_t o = 0; o < dc; ++o)
            for (uint32_t c = 0; c < ch; ++c)
            {
                float g = sd.matrix[ch * o + c] * v->volume * (c < v->chvol.size() ? v->chvol[c] : 1.f);
                if (g == 0.f) continue;
                for (uint32_t i = 0; i < kQuantum; ++i) d->acc[i * dc + o] += buf[i * ch + c] * g;
            }
    }
}

// one 10 ms pass into out (stereo x kQuantum)
void pass(float* out)
{
    std::vector<float> tmp;
    for (Voice* v : g_voices)
        if (v->kind != 0 && !v->dead) v->acc.assign(v->in_ch * kQuantum, 0.f);
    for (Voice* v : g_voices)
    {
        if (v->kind != 0 || v->dead) continue;
        tmp.assign(v->in_ch * kQuantum, 0.f);
        if (!mix_source(v, tmp.data())) continue;
        filter(v, tmp.data(), v->in_ch);
        route(v, tmp.data(), v->in_ch);
    }
    // submixes by processing stage (low first)
    std::vector<Voice*> subs;
    for (Voice* v : g_voices) if (v->kind == 1 && !v->dead) subs.push_back(v);
    std::stable_sort(subs.begin(), subs.end(), [](Voice* a, Voice* b) { return a->stage < b->stage; });
    for (Voice* v : subs)
    {
        filter(v, v->acc.data(), v->in_ch);
        route(v, v->acc.data(), v->in_ch);
    }
    memset(out, 0, kQuantum * 8);
    if (!g_master || g_master->acc.empty()) return;
    const float* m = g_master->acc.data();
    uint32_t mc = g_master->in_ch;
    float g = g_master->volume;
    for (uint32_t i = 0; i < kQuantum; ++i)
    {
        const float* f = m + i * mc;
        float l, r;
        if (mc == 1) l = r = f[0];
        else if (mc >= 6) { l = f[0] + 0.7071f * (f[2] + f[4]); r = f[1] + 0.7071f * (f[2] + f[5]); }
        else { l = f[0]; r = f[1]; }
        out[2 * i] = l * g * (mc > 0 && g_master->chvol.size() ? g_master->chvol[0] : 1.f);
        out[2 * i + 1] = r * g * (mc > 1 && g_master->chvol.size() > 1 ? g_master->chvol[1] : 1.f);
    }
}

std::atomic<uint64_t> g_short{0};
// The DirectSound mixer pulls in bursts (SDL takes a whole device buffer at once, the mixer refills its ring chunk by
// chunk), so the engine's small lead runs out within a burst: wait for the engine (up to ~30 ms) instead of mixing
// silence into the middle of the sound.
void extra_mix(float* out, uint32_t n)
{
    uint32_t r = g_rr.load(std::memory_order_acquire), w = g_rw.load(std::memory_order_acquire);
    for (int i = 0; i < 60 && w - r < n; ++i)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(500));
        w = g_rw.load(std::memory_order_acquire);
    }
    uint32_t have = w - r, k = have < n ? have : n;
    if (k < n) ++g_short;
    for (uint32_t i = 0; i < k; ++i)
    {
        uint32_t at = (r + i) % kRing;
        out[2 * i] += g_ring[2 * at];
        out[2 * i + 1] += g_ring[2 * at + 1];
    }
    g_rr.store(r + k, std::memory_order_release);
}

void engine_thread(void*)
{
    FnvCpu* cpu = fnv_host_guest_thread_cpu ? fnv_host_guest_thread_cpu(1u << 20) : nullptr;
    if (!cpu) xlog("[xaudio] no guest thread for callbacks: they are skipped%c", 10);
    float out[kQuantum * 2];
    auto next = std::chrono::steady_clock::now();
    uint64_t last_log = 0;
    for (;;)
    {
        bool sink = pal_sound_ring()->enabled;
        if (sink)
        {
            uint32_t fill = g_rw.load() - g_rr.load();
            if (fill + kQuantum > 3 * kQuantum) { std::this_thread::sleep_for(std::chrono::microseconds(500)); continue; }
        }
        else
        {                                                   // no sink: passes on the clock, output dropped
            std::this_thread::sleep_until(next);
            next += std::chrono::milliseconds(10);
        }
        std::vector<Cb> cbs;
        std::vector<std::pair<uint32_t, uint32_t>> starts;  // (callback, bytes required)
        {
            std::lock_guard<std::recursive_mutex> lk(g_xm);
            if (!g_engine_started) { memset(out, 0, sizeof out); goto emit; }
            for (Voice* v : g_voices)
                if (v->kind == 0 && !v->dead && v->callback && v->started)
                {
                    uint32_t q = 0;
                    for (const XBuf& b : v->queue) q += b.bytes;
                    uint32_t need = (uint32_t)(kQuantum * v->in_rate * v->ratio / PAL_AUDIO_RATE + 1) * v->block;
                    starts.push_back({v->callback, q >= need ? 0 : need - q});
                }
        }
        if (cpu)
        {
            if (g_engine_cb) run_cb(cpu, {g_engine_cb, 0, 0, 1});            // OnProcessingPassStart
            for (auto& p : starts) run_cb(cpu, {p.first, kPassStart, p.second, 2});
        }
        {
            std::lock_guard<std::recursive_mutex> lk(g_xm);
            g_cbs.clear();
            pass(out);
            cbs.swap(g_cbs);
        }
        if (cpu)
        {
            for (const Cb& c : cbs) run_cb(cpu, c);
            for (auto& p : starts) run_cb(cpu, {p.first, kPassEnd, 0, 1});
            if (g_engine_cb) run_cb(cpu, {g_engine_cb, 1, 0, 1});            // OnProcessingPassEnd
        }
        ++g_passes;
    emit:
        {   // FNV_XAUDIO_DUMP=<file>: the mixed stereo float output of the first FNV_XAUDIO_DUMP_PASSES (3000 = 30 s) passes
            static FILE* df = getenv("FNV_XAUDIO_DUMP") ? fopen(getenv("FNV_XAUDIO_DUMP"), "wb") : nullptr;
            static uint32_t dleft = getenv("FNV_XAUDIO_DUMP_PASSES") ? (uint32_t)atoi(getenv("FNV_XAUDIO_DUMP_PASSES")) : 3000u;
            if (df && dleft) { fwrite(out, sizeof out, 1, df); if (--dleft == 0) { fclose(df); df = nullptr; } }
        }
        if (sink)
        {
            uint32_t w = g_rw.load(std::memory_order_relaxed);
            for (uint32_t i = 0; i < kQuantum; ++i) { g_ring[2 * ((w + i) % kRing)] = out[2 * i]; g_ring[2 * ((w + i) % kRing) + 1] = out[2 * i + 1]; }
            g_rw.store(w + kQuantum, std::memory_order_release);
        }
        uint64_t p = g_passes.load();
        if (p >= last_log + 3000)                          // every 30 s of audio
        {
            last_log = p;
            std::lock_guard<std::recursive_mutex> lk(g_xm);
            int src = 0, playing = 0, sub = 0;
            for (Voice* v : g_voices) if (!v->dead) { if (v->kind == 0) { ++src; if (v->started && !v->queue.empty()) ++playing; } else if (v->kind == 1) ++sub; }
            xlog("[xaudio] %d source voices (%d playing), %d submixes (%llu made, %zu listed), %llu buffers submitted, %llu short mixes%c", src,
                 playing, sub, (unsigned long long)g_created, g_voices.size(), (unsigned long long)g_submits.load(), (unsigned long long)g_short.load(), 10);
        }
    }
}

void start_thread()
{
    if (g_thread_started) return;
    g_thread_started = true;
    pal_sound_set_extra(extra_mix);
    fnv_host_spawn(engine_thread, nullptr);
}

// ---- IXAudio2Voice -----------------------------------------------------------------------------------------------
void v_GetVoiceDetails(FnvCpu& s)
{
    Voice* v = voice(s);
    uint32_t p = A(1);
    M32(p) = v->flags; M32(p + 4) = v->in_ch; M32(p + 8) = v->in_rate;
    RET(0, 2);
}
void v_SetOutputVoices(FnvCpu& s) { std::lock_guard<std::recursive_mutex> lk(g_xm); set_sends(voice(s), A(1)); XT("[xt] %.3f %08x sends %u%c", tnow(), A(0), (unsigned)voice(s)->sends.size(), 10); RET(0, 2); }
void v_SetEffectChain(FnvCpu& s) { voice(s)->has_effect = A(1) && M32(A(1)); RET(0, 2); }
void v_EnableEffect(FnvCpu& s) { RET(0, 3); }
void v_DisableEffect(FnvCpu& s) { RET(0, 3); }
void v_GetEffectState(FnvCpu& s) { if (A(2)) M32(A(2)) = 1; RET(0, 3); }
void v_SetEffectParameters(FnvCpu& s) { RET(0, 5); }
void v_GetEffectParameters(FnvCpu& s) { RET(0, 4); }
void v_SetFilterParameters(FnvCpu& s)
{
    Voice* v = voice(s);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    v->ftype = (int)M32(A(1)); v->ffreq = F(M32(A(1) + 4)); v->foneoverq = F(M32(A(1) + 8));
    if (v->ffreq > 1.f) v->ffreq = 1.f;
    RET(0, 3);
}
void v_GetFilterParameters(FnvCpu& s)
{
    Voice* v = voice(s);
    M32(A(1)) = (uint32_t)v->ftype; M32(A(1) + 4) = U(v->ffreq); M32(A(1) + 8) = U(v->foneoverq);
    RET(0, 2);
}
void v_SetOutputFilterParameters(FnvCpu& s) { RET(0, 4); }
void v_GetOutputFilterParameters(FnvCpu& s) { if (A(2)) { M32(A(2)) = 0; M32(A(2) + 4) = U(1.f); M32(A(2) + 8) = U(1.f); } RET(0, 3); }
void v_SetVolume(FnvCpu& s) { voice(s)->volume = F(A(1)); if (voice(s)->kind == 0) XT("[xt] %.3f %08x volume %.3f%c", tnow(), A(0), F(A(1)), 10); RET(0, 3); }
void v_GetVolume(FnvCpu& s) { M32(A(1)) = U(voice(s)->volume); RET(0, 2); }
void v_SetChannelVolumes(FnvCpu& s)
{
    Voice* v = voice(s);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    uint32_t n = A(1), p = A(2);
    v->chvol.resize(n);
    for (uint32_t i = 0; i < n; ++i) v->chvol[i] = F(M32(p + 4 * i));
    RET(0, 4);
}
void v_GetChannelVolumes(FnvCpu& s)
{
    Voice* v = voice(s);
    for (uint32_t i = 0; i < A(1); ++i) M32(A(2) + 4 * i) = U(i < v->chvol.size() ? v->chvol[i] : 1.f);
    RET(0, 3);
}
void v_SetOutputMatrix(FnvCpu& s)
{
    Voice* v = voice(s);
    Voice* d = voice_of(A(1));
    uint32_t sc = A(2), dc = A(3), p = A(4);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    for (Send& sd : v->sends)
        if (!d || sd.dst == d)
        {
            sd.matrix.resize(sc * dc);
            for (uint32_t i = 0; i < sc * dc; ++i) sd.matrix[i] = F(M32(p + 4 * i));
            sd.set = true;
            if (v->kind == 0 && sc * dc) XT("[xt] %.3f %08x matrix to %08x %ux%u [0]=%.3f [1]=%.3f%c", tnow(), A(0), A(1), sc, dc, sd.matrix[0], sc * dc > 1 ? sd.matrix[1] : 0.f, 10);
            if (!d) break;
        }
    RET(0, 6);
}
void v_GetOutputMatrix(FnvCpu& s)
{
    Voice* v = voice(s);
    Voice* d = voice_of(A(1));
    uint32_t sc = A(2), dc = A(3), p = A(4);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    for (Send& sd : v->sends)
        if (!d || sd.dst == d)
        {
            std::vector<float> m = sd.matrix.size() == sc * dc ? sd.matrix : default_matrix(sc, dc);
            for (uint32_t i = 0; i < sc * dc; ++i) M32(p + 4 * i) = U(m[i]);
            break;
        }
    RET(0, 5);
}
void v_DestroyVoice(FnvCpu& s)
{
    Voice* v = voice(s);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    v->dead = true; v->started = false; v->queue.clear();
    // Out of the mixing list: Skyrim makes and destroys voices all the time, and every 10 ms pass walked the dead ones
    // too (H700 2026-12-24: after ~13 min the engine thread was at 100% of a core and the output underran). The Voice
    // itself stays allocated (small) since other voices' sends may still point at it (route() skips dead ones).
    g_voices.erase(std::remove(g_voices.begin(), g_voices.end(), v), g_voices.end());
    std::vector<float>().swap(v->acc);
    XT("[xt] %.3f %08x destroy%c", tnow(), A(0), 10);
    if (v == g_master) g_master = nullptr;
    RET(0, 1);
}

// ---- IXAudio2SourceVoice ----------------------------------------------------------------------------------------
void v_Start(FnvCpu& s) { std::lock_guard<std::recursive_mutex> lk(g_xm); voice(s)->started = true; XT("[xt] %.3f %08x start flags %x op %u, %u queued%c", tnow(), A(0), A(1), A(2), (unsigned)voice(s)->queue.size(), 10); RET(0, 3); }
void v_Stop(FnvCpu& s) { std::lock_guard<std::recursive_mutex> lk(g_xm); voice(s)->started = false; XT("[xt] %.3f %08x stop flags %x op %u, %u queued%c", tnow(), A(0), A(1), A(2), (unsigned)voice(s)->queue.size(), 10); RET(0, 3); }
void v_SubmitSourceBuffer(FnvCpu& s)
{
    Voice* v = voice(s);
    uint32_t p = A(1);
    XBuf b;
    b.flags = M32(p); b.bytes = M32(p + 4); b.data = M32(p + 8); b.begin = M32(p + 12); b.length = M32(p + 16);
    b.loop_begin = M32(p + 20); b.loop_len = M32(p + 24); b.loop_count = M32(p + 28); b.ctx = M32(p + 32);
    if (uint32_t w = A(2)) { b.cum = M32(w); b.npk = M32(w + 4); }   // XAUDIO2_BUFFER_WMA
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    XT("[xt] %.3f %08x submit flags %x bytes %u data %08x play %u+%u loop %u+%u x%u ctx %08x wma %08x%c", tnow(), A(0), b.flags, b.bytes, b.data, b.begin, b.length, b.loop_begin, b.loop_len, b.loop_count, b.ctx, A(2), 10);
    v->queue.push_back(std::move(b));
    ++g_submits;
    RET(0, 3);
}
void v_FlushSourceBuffers(FnvCpu& s)
{
    Voice* v = voice(s);
    std::vector<uint32_t> ctxs;
    {
        std::lock_guard<std::recursive_mutex> lk(g_xm);
        // a running voice keeps the buffer it is playing
        size_t keep = v->started && !v->queue.empty() && v->queue.front().started ? 1 : 0;
        while (v->queue.size() > keep) { ctxs.push_back(v->queue.back().ctx); v->queue.pop_back(); }
        std::reverse(ctxs.begin(), ctxs.end());
        if (!keep) v->pos = 0;
        XT("[xt] %.3f %08x flush: %u dropped, %u kept%c", tnow(), A(0), (unsigned)ctxs.size(), (unsigned)keep, 10);
        for (uint32_t c : ctxs) queue_cb(v->callback, kBufferEnd, c, 2);   // reported with the next pass
    }
    RET(0, 1);
}
void v_Discontinuity(FnvCpu& s) { RET(0, 1); }
void v_ExitLoop(FnvCpu& s)
{
    Voice* v = voice(s);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    if (!v->queue.empty()) v->queue.front().loop_count = 0;
    RET(0, 2);
}
void v_GetState(FnvCpu& s)
{
    Voice* v = voice(s);
    uint32_t p = A(1);
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    M32(p) = v->queue.empty() ? 0 : v->queue.front().ctx;
    M32(p + 4) = (uint32_t)v->queue.size();
    uint64_t n = (uint64_t)v->played;
    M32(p + 8) = (uint32_t)n; M32(p + 12) = (uint32_t)(n >> 32);
    RET(0, 2);
}
void v_SetFrequencyRatio(FnvCpu& s)
{
    Voice* v = voice(s);
    float r = F(A(1));
    if (r < 1.f / 1024) r = 1.f / 1024;
    if (r > v->max_ratio) r = v->max_ratio;
    v->ratio = r;
    XT("[xt] %.3f %08x ratio %.3f (asked %.3f)%c", tnow(), A(0), r, F(A(1)), 10);
    RET(0, 3);
}
void v_GetFrequencyRatio(FnvCpu& s) { M32(A(1)) = U(voice(s)->ratio); RET(0, 2); }
void v_SetSourceSampleRate(FnvCpu& s) { voice(s)->in_rate = A(1); RET(0, 2); }

#define VOICE_METHODS                                                                                                   \
    {"GetVoiceDetails", 8, v_GetVoiceDetails}, {"SetOutputVoices", 8, v_SetOutputVoices},                             \
        {"SetEffectChain", 8, v_SetEffectChain}, {"EnableEffect", 12, v_EnableEffect},                                \
        {"DisableEffect", 12, v_DisableEffect}, {"GetEffectState", 12, v_GetEffectState},                             \
        {"SetEffectParameters", 20, v_SetEffectParameters}, {"GetEffectParameters", 16, v_GetEffectParameters},       \
        {"SetFilterParameters", 12, v_SetFilterParameters}, {"GetFilterParameters", 8, v_GetFilterParameters},        \
        {"SetOutputFilterParameters", 16, v_SetOutputFilterParameters},                                               \
        {"GetOutputFilterParameters", 12, v_GetOutputFilterParameters}, {"SetVolume", 12, v_SetVolume},               \
        {"GetVolume", 8, v_GetVolume}, {"SetChannelVolumes", 16, v_SetChannelVolumes},                                \
        {"GetChannelVolumes", 12, v_GetChannelVolumes}, {"SetOutputMatrix", 24, v_SetOutputMatrix},                   \
        {"GetOutputMatrix", 20, v_GetOutputMatrix}, {"DestroyVoice", 4, v_DestroyVoice}

ComClass* source_class()
{
    static ComClass* c = com_class_custom("IXAudio2SourceVoice", {VOICE_METHODS,
        {"Start", 12, v_Start}, {"Stop", 12, v_Stop}, {"SubmitSourceBuffer", 12, v_SubmitSourceBuffer},
        {"FlushSourceBuffers", 4, v_FlushSourceBuffers}, {"Discontinuity", 4, v_Discontinuity},
        {"ExitLoop", 8, v_ExitLoop}, {"GetState", 8, v_GetState}, {"SetFrequencyRatio", 12, v_SetFrequencyRatio},
        {"GetFrequencyRatio", 8, v_GetFrequencyRatio}, {"SetSourceSampleRate", 8, v_SetSourceSampleRate}});
    return c;
}
ComClass* submix_class()
{
    static ComClass* c = com_class_custom("IXAudio2SubmixVoice", {VOICE_METHODS});
    return c;
}
ComClass* master_class()
{
    static ComClass* c = com_class_custom("IXAudio2MasteringVoice", {VOICE_METHODS});
    return c;
}

Voice* add_voice(ComClass* cls, int kind)
{
    Voice* v = new Voice;
    v->kind = kind;
    v->obj = com_new(cls, v);
    g_voices.push_back(v);
    ++g_created;
    return v;
}

// ---- IXAudio2 ----------------------------------------------------------------------------------------------------
void x_GetDeviceCount(FnvCpu& s) { M32(A(1)) = 1; RET(0, 2); }
void x_GetDeviceDetails(FnvCpu& s)
{
    uint32_t p = A(2);
    for (uint32_t i = 0; i < 1068; i += 4) M32(p + i) = 0;
    const char* name = "Speakers";
    for (int i = 0; name[i]; ++i) { M16(p + 2 * i) = (uint8_t)name[i]; M16(p + 512 + 2 * i) = (uint8_t)name[i]; }
    M32(p + 1024) = 0xF;                                   // GlobalDefaultDevice (DefaultConsole | ... )
    uint32_t f = p + 1028;                                 // WAVEFORMATEXTENSIBLE: 48 kHz stereo float
    M16(f) = 0xFFFE; M16(f + 2) = 2; M32(f + 4) = 48000; M32(f + 8) = 48000 * 8; M16(f + 12) = 8; M16(f + 14) = 32;
    M16(f + 16) = 22; M16(f + 18) = 32; M32(f + 20) = 3;   // valid bits, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT
    static const uint8_t kFloat[16] = {3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
    for (int i = 0; i < 16; ++i) M8(f + 24 + i) = kFloat[i];
    RET(0, 3);
}
void x_Initialize(FnvCpu& s) { RET(0, 3); }
void x_RegisterForCallbacks(FnvCpu& s) { g_engine_cb = A(1); RET(0, 2); }
void x_UnregisterForCallbacks(FnvCpu& s) { if (g_engine_cb == A(1)) g_engine_cb = 0; RET(0, 2); }
void x_CreateSourceVoice(FnvCpu& s)
{
    uint32_t out = A(1), fmt = A(2), flags = A(3), cb = A(5), sends = A(6);
    float maxr = F(A(4));
    uint32_t tag = M16(fmt), ch = M16(fmt + 2), rate = M32(fmt + 4), avg = M32(fmt + 8), block = M16(fmt + 12), bits = M16(fmt + 14);
    if (tag == 0xFFFE && M16(fmt + 16) >= 22) tag = M16(fmt + 24);   // WAVEFORMATEXTENSIBLE: SubFormat's tag
    if (!ch || ch > 8 || !rate)
    {
        char hx[100]; int o = 0;
        for (int i = 0; i < 32; i += 4) o += snprintf(hx + o, sizeof hx - o, " %08x", M32(fmt + i));
        xlog("[xaudio] CreateSourceVoice refused: format %04x %u ch %u Hz (from %08x, fmt %08x:%s)%c", tag, ch, rate,
             M32(s.esp), fmt, hx, 10);
        RET(0x88960001u, 8);                                          // XAUDIO2_E_INVALID_CALL
    }
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    Voice* v = add_voice(source_class(), 0);
    v->flags = flags; v->in_ch = ch; v->in_rate = rate; v->tag = tag; v->bits = bits; v->block = block; v->avg = avg;
    v->callback = cb; v->max_ratio = maxr > 0 ? maxr : 2.f;
    if (tag == 0x161 || tag == 0x162) v->wma = wma_open(tag, ch, rate, avg, block);
    else if (tag != 1 && tag != 3) xlog("[xaudio] source format %04x not supported: silent%c", tag, 10);
    if (v->wma && v->block == 0) v->block = 1;
    set_sends(v, sends);
    v->has_effect = A(7) && M32(A(7));
    static int logged;
    if (g_xlog || logged < 12)
    {
        ++logged;
        xlog("[xaudio] source voice %08x: format %04x %u ch %u Hz %u bit, block %u, callback %08x, %u sends%s%c", v->obj,
             tag, ch, rate, bits, block, cb, (unsigned)v->sends.size(), v->has_effect ? ", effects" : "", 10);
    }
    M32(out) = v->obj;
    RET(0, 8);
}
void x_CreateSubmixVoice(FnvCpu& s)
{
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    Voice* v = add_voice(submix_class(), 1);
    v->in_ch = A(2) ? A(2) : 2; v->in_rate = A(3) ? A(3) : 48000; v->flags = A(4); v->stage = A(5);
    set_sends(v, A(6));
    v->has_effect = A(7) && M32(A(7));
    xlog("[xaudio] submix voice %08x: %u ch %u Hz, stage %u, %u sends%s%c", v->obj, v->in_ch, v->in_rate, v->stage,
         (unsigned)v->sends.size(), v->has_effect ? ", effects" : "", 10);
    M32(A(1)) = v->obj;
    RET(0, 8);
}
void x_CreateMasteringVoice(FnvCpu& s)
{
    std::lock_guard<std::recursive_mutex> lk(g_xm);
    Voice* v = add_voice(master_class(), 2);
    v->in_ch = A(2) ? A(2) : 2; v->in_rate = A(3) ? A(3) : 48000; v->flags = A(4);
    v->sends.clear();
    g_master = v;
    xlog("[xaudio] mastering voice %08x: %u ch %u Hz%c", v->obj, v->in_ch, v->in_rate, 10);
    M32(A(1)) = v->obj;
    start_thread();
    RET(0, 7);
}
void x_StartEngine(FnvCpu& s) { g_engine_started = true; start_thread(); RET(0, 1); }
void x_StopEngine(FnvCpu& s) { g_engine_started = false; RET(0, 1); }
void x_CommitChanges(FnvCpu& s) { RET(0, 2); }
void x_GetPerformanceData(FnvCpu& s) { for (uint32_t i = 0; i < 64; i += 4) M32(A(1) + i) = 0; RET(0, 2); }
void x_SetDebugConfiguration(FnvCpu& s) { RET(0, 3); }

// an effect (AudioReverb, AudioVolumeMeter): IUnknown + IXAPO methods that do nothing
uint32_t new_effect()
{
    static ComClass* c = com_class_custom("IXAPO", {
        {"QueryInterface", 12, nullptr}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
        {"GetRegistrationProperties", 8, nullptr}, {"IsInputFormatSupported", 16, nullptr},
        {"IsOutputFormatSupported", 16, nullptr}, {"Initialize", 12, nullptr}, {"Reset", 4, nullptr},
        {"LockForProcess", 20, nullptr}, {"UnlockForProcess", 4, nullptr}, {"Process", 24, nullptr},
        {"CalcInputFrames", 8, nullptr}, {"CalcOutputFrames", 8, nullptr}});
    return com_new(c, nullptr);
}

// ---- X3DAudio 1.7 (cdecl) ------------------------------------------------------------------------------------------
struct V3 { float x, y, z; };
V3 v3(uint32_t p) { return {F(M32(p)), F(M32(p + 4)), F(M32(p + 8))}; }
V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len(V3 a) { return sqrtf(dot(a, a)); }

// X3DAUDIO_DISTANCE_CURVE {points*, count} at normalized distance d
float curve(uint32_t c, float d, float dflt)
{
    if (!c || !M32(c) || !M32(c + 4)) return dflt;
    uint32_t pts = M32(c), n = M32(c + 4);
    float d0 = F(M32(pts)), v0 = F(M32(pts + 4));
    if (d <= d0) return v0;
    for (uint32_t i = 1; i < n; ++i)
    {
        float d1 = F(M32(pts + 8 * i)), v1 = F(M32(pts + 8 * i + 4));
        if (d <= d1) return d1 > d0 ? v0 + (v1 - v0) * (d - d0) / (d1 - d0) : v1;
        d0 = d1; v0 = v1;
    }
    return v0;
}

void a_X3DAudioInitialize(FnvCpu& s)
{
    uint32_t h = A(2);
    M32(h) = A(0); M32(h + 4) = A(1);
    for (int i = 8; i < 20; i += 4) M32(h + i) = 0;
    RETC(0);
}
void a_X3DAudioCalculate(FnvCpu& s)
{
    uint32_t L = A(1), E = A(2), flags = A(3), D = A(4);
    V3 front = v3(L), top = v3(L + 12), lpos = v3(L + 24);
    V3 epos = v3(E + 28);
    uint32_t src = M32(D + 8), dst = M32(D + 12);
    float scaler = F(M32(E + 92));
    if (!(scaler > 0)) scaler = 1;
    V3 rel = sub(epos, lpos);
    float dist = len(rel), dn = dist / scaler;
    V3 right = cross(top, front);
    float rl = len(right);
    float x = rl > 0 ? dot(rel, right) / rl : 0, z = dot(rel, front) / (len(front) > 0 ? len(front) : 1);
    float pan = dist > 1e-4f ? x / dist : 0;                 // -1 left .. 1 right
    float inner = F(M32(E + 52));
    if (inner > 0 && dist < inner) pan *= dist / inner;
    (void)z;
    float vol = curve(M32(E + 72), dn, dn <= 1 ? 1.f : 1.f / dn);
    if (flags & 1)                                           // X3DAUDIO_CALCULATE_MATRIX
    {
        uint32_t m = M32(D);
        for (uint32_t i = 0; i < src * dst; ++i) M32(m + 4 * i) = 0;
        float ang = (pan + 1.f) * 0.78539816f;
        float gl = cosf(ang), gr = sinf(ang);
        for (uint32_t c = 0; c < src; ++c)
        {
            float g = vol / (src > 1 ? sqrtf((float)src) * 0.7071f : 1.f);
            if (dst == 1) M32(m + 4 * c) = U(g * 0.7071f * (gl + gr));
            else
            {
                float cl = gl, cr = gr;
                if (src == 2) { float w = c == 0 ? 1.f : 0.f; cl = gl * (0.5f + 0.5f * w) * 1.4142f; cr = gr * (1.f - 0.5f * w) * 1.4142f; }
                M32(m + 4 * (src * 0 + c)) = U(g * cl);
                M32(m + 4 * (src * 1 + c)) = U(g * cr);
            }
        }
    }
    if ((flags & 2) && M32(D + 4)) for (uint32_t i = 0; i < dst; ++i) M32(M32(D + 4) + 4 * i) = 0;
    if (flags & 4) M32(D + 16) = U(curve(M32(E + 80), dn, 1.f));                 // LPF direct
    if (flags & 8) M32(D + 20) = U(curve(M32(E + 84), dn, 1.f));                 // LPF reverb
    if (flags & 0x10) M32(D + 24) = U(curve(M32(E + 88), dn, 0.f));              // reverb level
    if (flags & 0x20) M32(D + 28) = U(1.f);                                       // Doppler factor
    if (flags & 0x40)
    {
        V3 ef = v3(E + 4);
        float el = len(ef);
        float c = dist > 1e-4f && el > 0 ? -dot(rel, ef) / (dist * el) : 1.f;
        M32(D + 32) = U(acosf(c < -1 ? -1 : c > 1 ? 1 : c));
    }
    M32(D + 36) = U(dist);
    if (g_xlog >= 3)
        xlog("[x3d] emitter %.0f %.0f %.0f listener %.0f %.0f %.0f: dist %.0f (scaler %.0f, curve %08x) vol %.3f pan %.2f, %u->%u ch, flags %x%c",
             epos.x, epos.y, epos.z, lpos.x, lpos.y, lpos.z, dist, scaler, M32(E + 72), vol, pan, src, dst, flags, 10);
    M32(D + 40) = 0; M32(D + 44) = 0;
    RETC(0);
}

const PalEntry kXAudio[] = {{"X3DAudioInitialize", a_X3DAudioInitialize}, {"X3DAudioCalculate", a_X3DAudioCalculate},
                            {nullptr, nullptr}};
} // namespace

#ifdef FNV_GAME_TES5
const PalEntry* pal_xaudio2_entries() { return kXAudio; }
#else
const PalEntry* pal_xaudio2_entries() { static const PalEntry none[] = {{nullptr, nullptr}}; (void)kXAudio; return none; }
#endif

// CoCreateInstance (pal_user.cpp): the XAudio2 engine (2.6 / 2.7, retail and debug) or an XAudio2 effect; 0 otherwise
uint32_t pal_xaudio2_create(uint32_t clsid)
{
#ifdef FNV_GAME_TES5
    uint32_t d0 = M32(clsid);
    if (d0 == 0x3eda9b49u || d0 == 0x47199894u || d0 == 0x5a508685u || d0 == 0xdb05ea35u)   // XAudio2 2.6 / 2.6 debug / 2.7 / 2.7 debug
    {
        std::lock_guard<std::recursive_mutex> lk(g_xm);
        if (!g_engine_obj)
        {
            static ComClass* c = com_class_custom("IXAudio2", {
                {"QueryInterface", 12, nullptr}, {"AddRef", 4, nullptr}, {"Release", 4, nullptr},
                {"GetDeviceCount", 8, x_GetDeviceCount}, {"GetDeviceDetails", 12, x_GetDeviceDetails},
                {"Initialize", 12, x_Initialize}, {"RegisterForCallbacks", 8, x_RegisterForCallbacks},
                {"UnregisterForCallbacks", 8, x_UnregisterForCallbacks}, {"CreateSourceVoice", 32, x_CreateSourceVoice},
                {"CreateSubmixVoice", 32, x_CreateSubmixVoice}, {"CreateMasteringVoice", 28, x_CreateMasteringVoice},
                {"StartEngine", 4, x_StartEngine}, {"StopEngine", 4, x_StopEngine}, {"CommitChanges", 8, x_CommitChanges},
                {"GetPerformanceData", 8, x_GetPerformanceData}, {"SetDebugConfiguration", 12, x_SetDebugConfiguration}});
            g_engine_obj = com_new(c, nullptr);
            g_engine_started = true;                      // XAudio2 runs from creation
            xlog("[xaudio] engine created (CLSID %08x)%c", d0, 10);
        }
        else ++M32(g_engine_obj + 8);
        return g_engine_obj;
    }
    // effects (AudioReverb, AudioVolumeMeter): FNV_XAUDIO_EFFECTS=<data1 hex,...> lists class ids answered with a
    // do-nothing effect; others are logged (pal_user.cpp) and fail as before
    if (const char* e = getenv("FNV_XAUDIO_EFFECTS"))
        for (const char* p = e; *p;)
        {
            char* end;
            uint32_t v = (uint32_t)strtoul(p, &end, 16);
            if (end == p) break;
            if (v == d0) { xlog("[xaudio] effect %08x created (not run)%c", d0, 10); return new_effect(); }
            p = *end ? end + 1 : end;
        }
#else
    (void)clsid;
#endif
    return 0;
}
