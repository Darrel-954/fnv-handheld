// Texture streaming (step 2): a fixed budget for textures built from texture-pack mip chains (gfx_texpack.h), their
// large levels read from the SD card on demand. Shared by the renderers (gfx_gles.cpp, gfx_vk.cpp), which own the GPU
// side; this file has the parts that do not touch the graphics API:
//
//   - a chained texture starts as a one-texel placeholder (its average colour) and its small levels (the "tail", the
//     level the game uploaded and below: <= 64 px, a few KB) come from the loader ahead of any other read, so the
//     renderer thread never waits for the SD card (evictions back to the tail are reads too);
//   - a draw that samples it asks for its full size (the FNV_TEX_MAX cap, `want`); at the end of the frame the renderer
//     turns the asks into requests for the largest top level that fits in the budget (evicting textures unused for
//     a while first), and the Loader thread reads those levels from the pack (pread, off the renderer thread);
//   - finished reads are swapped in at the end of a frame (a new GPU texture with the new top level and everything
//     below it; the old one is freed), at most FNV_TEX_UPLOAD_KB per frame;
//   - a read grows a texture by at most FNV_TEX_STEP levels (default 2: 64 -> 256 -> 1024), so a short budget is
//     shared by everything on screen;
//   - when the budget is short, textures not drawn for FNV_TEX_MIN_AGE frames go back to their tail, the oldest first.
//
// Step 3: each draw carries how large its object can appear (OP_TEX_NEED: the projected diameter of the geometry's world
// bound, fnv_hooks.cpp); a texture keeps the largest of the last FNV_TEX_MIN_AGE frames (`hold`) and grows only to the
// level that covers it (`target()`). Short of budget, after the unused textures, textures resident above their target
// are shrunk to it (a read of the smaller levels, like a growth). FNV_TEX_NEED=0: every texture wants its full size.
//
// The budget is the game's Texture Size option (Large 96, Medium 64, Small 32 MB; g_pal_tex_pool, fnv_hooks.cpp
// texpool), live. With streaming on, chained textures are not capped (FNV_TEX_MAX default 0: the pack's 1024) and the
// FNV_TEX_SKIP rule does not apply to them: their size comes from the screen and the budget.
//
// Settings (environment; port.ini later): FNV_TEX_STREAM (default 1; 0 = build chained textures whole at creation,
// step 1), FNV_TEX_BUDGET_MB (overrides the option: chained textures' GPU bytes, tails included), FNV_TEX_UPLOAD_KB (per frame,
// default 4096), FNV_TEX_MIN_AGE (frames, default 60).
#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include <chrono>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "gfx_texpack.h"

namespace texstream {

struct Settings
{
    bool on = true;
    uint64_t budget = 64ull << 20;
    bool budget_env = false;    // FNV_TEX_BUDGET_MB given: the Texture Size option does not change it
    uint64_t upload_cap = 4096ull << 10;
    double upload_ms = 4.0;         // time budget per frame for swap-ins (NVForever-NewVitas UPLOAD_BUDGET_MS); 0: bytes only
    uint32_t min_age = 60;
    uint32_t step = 2;          // levels a texture grows by per read (0: straight to its wanted size)
    void load()
    {
        if (const char* s = getenv("FNV_TEX_STREAM")) on = atoi(s) != 0;
        if (const char* s = getenv("FNV_TEX_BUDGET_MB")) { budget = (uint64_t)atoll(s) << 20; budget_env = true; }
        if (const char* s = getenv("FNV_TEX_UPLOAD_KB")) upload_cap = (uint64_t)atoll(s) << 10;
        if (const char* s = getenv("FNV_TEX_UPLOAD_MS")) upload_ms = atof(s);
        if (const char* s = getenv("FNV_TEX_MIN_AGE")) min_age = (uint32_t)atoi(s);
        if (const char* s = getenv("FNV_TEX_STEP")) step = (uint32_t)atoi(s);
    }
};

// bytes of chain levels [top, levels)
inline uint64_t chain_bytes(const texpack::PackFile& pk, const texpack::Chain& c, uint32_t top)
{
    uint64_t n = 0;
    for (uint32_t i = top; i < c.levels; ++i) n += pk.level(c, i).size;
    return n;
}

// the chain index of the level the game uploaded (its tail's top), or ~0u
inline uint32_t chain_level_of(const texpack::PackFile& pk, const texpack::Chain& c, uint32_t w, uint32_t h)
{
    for (uint32_t i = 0; i < c.levels; ++i)
    {
        const texpack::Entry& e = pk.level(c, i);
        if (e.w == w && e.h == h) return i;
    }
    return ~0u;
}

// read chain levels [top, levels) into one buffer, level after level; false on a short read
inline bool read_levels(const texpack::PackFile& pk, const texpack::Chain& c, uint32_t top, std::vector<uint8_t>& out)
{
    out.resize(chain_bytes(pk, c, top));
    size_t at = 0;
    for (uint32_t i = top; i < c.levels; ++i)
    {
        const texpack::Entry& e = pk.level(c, i);
        if (pread(pk.fd, out.data() + at, e.size, (off_t)e.offset) != (ssize_t)e.size) return false;
        // big levels are read once per swap-in: keep them out of the page cache (the game's own files need it more)
        if (e.size >= (64u << 10)) posix_fadvise(pk.fd, (off_t)e.offset, e.size, POSIX_FADV_DONTNEED);
        at += e.size;
    }
    return true;
}

struct Request
{
    uint32_t id;            // the renderer's texture id
    uint64_t uid;           // and its creation number (the id may be reused by then)
    const texpack::PackFile* pk;
    const texpack::Chain* c;
    uint32_t top;           // chain index of the new top level
    uint64_t bytes;         // its GPU bytes (levels top..end)
    bool first = false;     // the texture's first levels (its tail): read before anything else, not held by the cap
    uint8_t kind = 0;       // stats: 0 growth, 1 drop (eviction or shrink, back to smaller levels), 2 regrowth of a dropped texture
};
struct Done
{
    Request r;
    bool ok = false;
    std::vector<uint8_t> data;      // levels top..end, packed
};

// one thread reading requested levels from the packs
class Loader
{
public:
    ~Loader() { stop(); }
    void push(const Request& r)
    {
        start();
        { std::lock_guard<std::mutex> lk(mx_); (r.first ? uq_ : q_).push_back(r); }
        cv_.notify_one();
    }
    // finished reads, oldest first (moved out)
    void take(std::deque<Done>& out)
    {
        std::lock_guard<std::mutex> lk(mx_);
        while (!done_.empty()) { out.push_back(std::move(done_.front())); done_.pop_front(); }
    }
    double read_ms() const { return read_us_.load(std::memory_order_relaxed) / 1000.0; }
    double kind_ms(int k) const { return kind_us_[k].load(std::memory_order_relaxed) / 1000.0; }
    double kind_mb(int k) const { return kind_bytes_[k].load(std::memory_order_relaxed) / 1048576.0; }
    uint64_t read_bytes() const { return read_bytes_.load(std::memory_order_relaxed); }

private:
    void start()
    {
        if (th_.joinable()) return;
        th_ = std::thread([this] { run(); });
    }
    void stop()
    {
        { std::lock_guard<std::mutex> lk(mx_); quit_ = true; }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }
    void run()
    {
        for (;;)
        {
            Request r;
            {
                std::unique_lock<std::mutex> lk(mx_);
                cv_.wait(lk, [&] { return quit_ || !q_.empty() || !uq_.empty(); });
                if (quit_) return;
                std::deque<Request>& from = uq_.empty() ? q_ : uq_;
                r = from.front();
                from.pop_front();
            }
            Done d;
            d.r = r;
            auto t0 = std::chrono::steady_clock::now();
            d.ok = read_levels(*r.pk, *r.c, r.top, d.data);
            const uint64_t us = (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            read_us_ += us;
            read_bytes_ += d.data.size();
            kind_us_[r.kind < 3 ? r.kind : 0] += us;
            kind_bytes_[r.kind < 3 ? r.kind : 0] += d.data.size();
            std::lock_guard<std::mutex> lk(mx_);
            done_.push_back(std::move(d));
        }
    }
    std::thread th_;
    std::mutex mx_;
    std::condition_variable cv_;
    std::deque<Request> q_, uq_;    // reads; first levels (uq_) go first
    std::deque<Done> done_;
    bool quit_ = false;
    std::atomic<uint64_t> read_us_{0}, read_bytes_{0};   // stats
    std::atomic<uint64_t> kind_us_[3] = {}, kind_bytes_[3] = {};   // per Request::kind
};

// A new streamed texture's stand-in until its first levels arrive from the loader: one texel, the average colour of
// the level the game uploaded (DXT, decoded); alpha 0 when the texture has any (alpha-tested foliage stays invisible
// for a frame or two instead of showing as solid cards). RGBA8.
inline void placeholder(uint32_t fourcc, const uint8_t* data, uint32_t dlen, uint32_t w, uint32_t h, uint8_t out[4])
{
    std::vector<uint8_t> px((size_t)w * h * 4);
    texpack::decode(fourcc, data, dlen, w, h, ((w + 3) / 4) * texpack::block_bytes(fourcc), px.data());
    uint64_t sum[3] = {0, 0, 0};
    bool alpha = false;
    for (size_t i = 0; i < px.size(); i += 4)
    {
        sum[0] += px[i]; sum[1] += px[i + 1]; sum[2] += px[i + 2];
        alpha |= px[i + 3] < 255;
    }
    size_t n = (size_t)w * h;
    for (int c = 0; c < 3; ++c) out[c] = (uint8_t)(n ? sum[c] / n : 128);
    out[3] = alpha ? 0 : 255;
}

// per-texture streaming state (a member of the renderers' Tex)
struct State
{
    const texpack::PackFile* pk = nullptr;     // null: not streamed
    const texpack::Chain* c = nullptr;
    uint64_t uid = 0;
    uint32_t res = 0;           // chain index of the resident top level (c->levels: only the placeholder)
    uint32_t tail = 0;          // chain index of the smallest top it may drop to
    uint32_t want = 0;          // chain index of the top it should have (the FNV_TEX_MAX cap)
    uint32_t last_used = 0;     // frame of its last draw
    uint64_t bytes = 0;         // resident GPU bytes
    uint64_t pending = 0;       // bytes of a request in flight (0: none)
    bool asked = false;         // in this frame's ask list
    bool in_flight = false;     // a read (growth or shrink) is on its way
    // step 3: how large it shows (OP_TEX_NEED, pixels; ~0u = unknown / full), the largest of the last min_age frames
    uint32_t hold = 0, hold_until = 0;
    // stats: the top it had before its last drop (~0u: not dropped, or grown back to that size) and when
    uint32_t dropped_from = ~0u, dropped_at = 0;

    uint32_t side(uint32_t i) const
    {
        uint32_t w = c->w >> i ? c->w >> i : 1, h = c->h >> i ? c->h >> i : 1;
        return w > h ? w : h;
    }
    // the chain index that covers `hold` pixels: the smallest level at least that large, within [want, tail]
    uint32_t target() const
    {
        uint32_t i = tail;
        while (i > want && side(i) < hold) --i;
        return i;
    }
    // a draw shows it at up to `need` pixels (0 = unknown: full size) in frame `frame`
    void note(uint32_t need, uint32_t frame, uint32_t hold_frames)
    {
        uint32_t n = need ? need : ~0u;
        if (n >= hold || frame >= hold_until) { hold = n; hold_until = frame + hold_frames; }
    }
};

// the bookkeeping: budget, asks, eviction order, stats
struct Budget
{
    Settings set;
    uint64_t resident = 0, pending = 0;
    uint64_t requests = 0, swaps = 0, evictions = 0, dropped = 0, swap_bytes = 0, partial = 0, shrinks = 0, firsts = 0;
    // reload stats (what drops cost): drop reads, regrowth reads of dropped textures (and those within kFast frames of
    // the drop), upload time on the renderer thread per Request::kind
    static constexpr uint32_t kFast = 100;
    uint64_t drop_reads = 0, regrows = 0, regrow_fast = 0;
    double up_ms[3] = {0, 0, 0};
    // a drop read of s (eviction or shrink) is being sent
    uint8_t note_drop(State& s, uint32_t frame)
    {
        if (s.dropped_from == ~0u || s.res < s.dropped_from) s.dropped_from = s.res;
        s.dropped_at = frame;
        ++drop_reads;
        return 1;
    }
    // a growth read of s is being sent: a regrowth when s was dropped and has not got back to that size
    uint8_t grow_kind(const State& s, uint32_t frame)
    {
        if (s.dropped_from == ~0u) return 0;
        ++regrows;
        if (frame - s.dropped_at <= kFast) ++regrow_fast;
        return 2;
    }
    // a read landed (s.res updated)
    static void landed(State& s) { if (s.dropped_from != ~0u && s.res <= s.dropped_from) s.dropped_from = ~0u; }
    uint64_t next_uid = 1;

    // the largest top (chain index, >= want, < res, at most `step` levels above res) whose bytes fit in `room`, or res
    // if none. Growing in steps spreads a short budget over everything on screen instead of the first textures drawn.
    uint32_t fit(const State& s, uint64_t room) const
    {
        uint32_t want = s.target();
        uint32_t lo = set.step && s.res > want + set.step ? s.res - set.step : want;
        if (lo > s.tail) lo = s.tail;           // (from the placeholder: at least the tail)
        for (uint32_t top = lo; top < s.res; ++top)
            if (chain_bytes(*s.pk, *s.c, top) - s.bytes <= room) return top;
        return s.res;
    }
    // the Texture Size option's budget (unless FNV_TEX_BUDGET_MB): true when it changed
    bool follow_option(uint32_t pool)
    {
        if (set.budget_env) return false;
        static const uint64_t mb[3] = {96, 32, 16};   // Large / Medium / Small (2026-12-26: Medium and Small halved)
        uint64_t b = mb[pool > 2 ? 2 : pool] << 20;
        if (b == set.budget) return false;
        set.budget = b;
        return true;
    }
    uint64_t room() const
    {
        uint64_t used = resident + pending;
        return used < set.budget ? set.budget - used : 0;
    }
};

}  // namespace texstream
