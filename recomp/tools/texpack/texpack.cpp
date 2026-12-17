// texpack: transcode the game's DXT textures to ETC2 for the GLES front end (port/recomp/gfx_texpack.h).
//
// Reads Fallout 3/New Vegas BSA archives (version 104) and loose folders of .dds files, and writes one pack: every
// DXT1/3/5 level (2D and cube maps) as ETC2 RGB8 (DXT1 without transparency) or ETC2 RGBA8+EAC (DXT1 with
// transparency, DXT3, DXT5), keyed by a hash of the original level bytes, which is what the renderer sees when the game
// uploads the level. ATI1/ATI2 are left to the renderer's run-time fallback. Encoder: etcpak (BSD-3, dl/etcpak).
//
// usage: texpack --out <file> [--skip N] [--max N] [--keymax N] [--stream-list FILE] [--jobs N] [--verify]
//                <archive.bsa | folder> ...
//   --skip N   leave out the top N levels of textures whose largest side is >= 512 (default 1: the renderer drops
//              them too, FNV_TEX_SKIP); --skip 0 keeps everything
//   --max N    leave out levels larger than N pixels (default 0: no limit)
//   --keymax N mip chains (version 2, gfx_texpack.h) for 2D textures larger than N, keyed by their levels of N or
//              less (default 64; 0: no chains)
//   --stream-list FILE   write "<archive>\t<path>" for every archived texture whose chain the renderer can find from
//              its level of --keymax or less: those may be cut down to that level (mobile_archives.py --stream-list)
//   --verify   decode every encoded level again and report the PSNR against the source
// The output is derived from the game's data: keep it out of git.
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <set>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../port/recomp/gfx_texpack.h"
#include "Decode.hpp"
#include "ProcessRGB.hpp"

using texpack::fourcc;

namespace {

struct Source
{
    std::string name;       // for messages
    std::string archive, path;  // BSA file name and the path inside it (lower case; empty: loose file)
    const uint8_t* base = nullptr;    // BSA mapping (null: loose file)
    uint64_t offset = 0;
    uint32_t size = 0;
    bool compressed = false, embedded_name = false;
};

struct Mapped { const uint8_t* p = nullptr; size_t n = 0; };
Mapped map_file(const std::string& path)
{
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return {};
    struct stat st;
    fstat(fd, &st);
    void* p = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return {};
    return {(const uint8_t*)p, (size_t)st.st_size};
}

bool ends_with_dds(const std::string& s)
{
    return s.size() > 4 && !strcasecmp(s.c_str() + s.size() - 4, ".dds");
}

// BSA version 104 (Fallout 3 / New Vegas): header, folder records, per-folder name + file records, file names, data
bool scan_bsa(const std::string& path, std::vector<Source>& out)
{
    size_t before = out.size();
    Mapped m = map_file(path);
    if (!m.p || m.n < 36 || memcmp(m.p, "BSA\0", 4)) { fprintf(stderr, "%s: not a BSA\n", path.c_str()); return false; }
    auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, m.p + o, 4); return v; };
    uint32_t version = u32(4), folder_off = u32(8), flags = u32(12), folders = u32(16), files = u32(20);
    uint32_t file_names_len = u32(28);
    if (version != 104) { fprintf(stderr, "%s: BSA version %u (want 104)\n", path.c_str(), version); return false; }
    // file records follow the folder records; each folder block starts with its name (bzstring) when flag 1 is set
    size_t rec = folder_off + (size_t)folders * 16;
    std::vector<std::pair<std::string, size_t>> recs;          // folder name, file record offset
    std::vector<std::string> folder_of;
    for (uint32_t f = 0; f < folders; ++f)
    {
        uint32_t count = u32(folder_off + f * 16 + 8);
        std::string folder;
        if (flags & 1)
        {
            uint8_t len = m.p[rec];
            folder.assign((const char*)m.p + rec + 1, len ? len - 1 : 0);
            rec += 1 + len;
        }
        for (uint32_t i = 0; i < count; ++i, rec += 16) recs.push_back({folder, rec});
    }
    const char* names = (const char*)m.p + rec;                   // file names block (flag 2)
    size_t np = 0;
    for (auto& r : recs)
    {
        std::string name = (flags & 2) && np < file_names_len ? std::string(names + np) : std::string();
        np += name.size() + 1;
        uint32_t size = u32(r.second + 8), off = u32(r.second + 12);
        if (!ends_with_dds(name)) continue;
        Source s;
        s.archive = path.substr(path.find_last_of('/') + 1);
        s.path = r.first + "\\" + name;
        for (auto& c : s.path) c = (char)tolower((unsigned char)c);
        s.name = s.archive + ":" + s.path;
        s.base = m.p;
        s.offset = off;
        s.size = size & 0x3fffffff;
        s.compressed = ((flags & 4) != 0) != ((size & 0x40000000) != 0);
        s.embedded_name = (flags & 0x100) != 0;
        if (s.offset + s.size <= m.n) out.push_back(s);
    }
    printf("%s: %zu textures (%u files, flags %03x)\n", path.c_str(), out.size() - before, files, flags);
    return true;
}

void scan_dir(const std::string& dir, std::vector<Source>& out)
{
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    while (struct dirent* e = readdir(d))
    {
        if (e->d_name[0] == '.') continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st)) continue;
        if (S_ISDIR(st.st_mode)) scan_dir(p, out);
        else if (ends_with_dds(p)) { Source s; s.name = p; s.size = (uint32_t)st.st_size; out.push_back(s); }
    }
    closedir(d);
}

bool load(const Source& s, std::vector<uint8_t>& out)
{
    if (!s.base)
    {
        FILE* f = fopen(s.name.c_str(), "rb");
        if (!f) return false;
        out.resize(s.size);
        bool ok = fread(out.data(), 1, s.size, f) == s.size;
        fclose(f);
        return ok;
    }
    const uint8_t* p = s.base + s.offset;
    uint32_t n = s.size;
    if (s.embedded_name) { uint32_t l = p[0]; p += 1 + l; n -= 1 + l; }
    if (!s.compressed) { out.assign(p, p + n); return true; }
    uint32_t orig;
    memcpy(&orig, p, 4);
    out.resize(orig);
    uLongf dl = orig;
    return uncompress(out.data(), &dl, p + 4, n - 4) == Z_OK && dl == orig;
}

struct Result { texpack::Entry e; std::vector<uint8_t> data; };

std::mutex g_out_mx;
FILE* g_data;                        // the data section (temporary file)
uint64_t g_data_off;
std::map<std::tuple<uint64_t, uint16_t, uint16_t, uint32_t>, texpack::Entry> g_entries;
std::atomic<uint64_t> g_levels{0}, g_dups{0}, g_bytes_in{0}, g_bytes_out{0}, g_skipped_fmt{0}, g_bad{0};
std::atomic<double> g_psnr_sum{0};
std::atomic<uint64_t> g_psnr_n{0};
uint32_t g_skip = 1, g_max = 0, g_keymax = 64;
bool g_verify = false;

using LevelKey = std::tuple<uint64_t, uint16_t, uint16_t, uint32_t>;   // an index entry: hash, w, h, glfmt
using KeyId = std::tuple<uint64_t, uint16_t, uint16_t>;               // a chain key: hash, w, h
struct ChainRec { texpack::Chain c; std::vector<LevelKey> levels; };
std::map<LevelKey, uint32_t> g_chain_of_top;      // a chain's top level -> its number (identical textures share one)
std::vector<ChainRec> g_chains;
std::map<KeyId, uint32_t> g_keys;                 // -> chain, or ~0u when two chains have that level
struct Streamable { std::string archive, path; KeyId key; };
std::vector<Streamable> g_streamable;             // archived textures with a chain, and the level they would keep

void put(Result& r)
{
    std::lock_guard<std::mutex> lk(g_out_mx);
    auto key = std::make_tuple(r.e.hash, r.e.w, r.e.h, r.e.glfmt);
    if (g_entries.count(key)) { ++g_dups; return; }
    r.e.offset = g_data_off;
    fwrite(r.data.data(), 1, r.data.size(), g_data);
    g_data_off += r.data.size();
    g_entries[key] = r.e;
    g_bytes_out += r.data.size();
}

// a texture's chain: levels [first, mips) of a 2D texture, keyed by its levels of g_keymax or less
void put_chain(const Source& s, uint32_t w, uint32_t h, uint32_t mips, uint32_t first, uint32_t glfmt,
               const std::vector<uint64_t>& hashes)
{
    std::lock_guard<std::mutex> lk(g_out_mx);
    auto lw = [&](uint32_t l) { return (uint16_t)(w >> l ? w >> l : 1); };
    auto lh = [&](uint32_t l) { return (uint16_t)(h >> l ? h >> l : 1); };
    LevelKey top = std::make_tuple(hashes[first], lw(first), lh(first), glfmt);
    uint32_t id;
    auto it = g_chain_of_top.find(top);
    if (it != g_chain_of_top.end()) id = it->second;
    else
    {
        id = (uint32_t)g_chains.size();
        ChainRec c = {};
        c.c.w = lw(first); c.c.h = lh(first); c.c.glfmt = glfmt; c.c.levels = (uint16_t)(mips - first);
        uint32_t md = w > h ? w : h, lg = 0;
        while ((1u << lg) < md) ++lg;
        c.c.src_log2 = (uint16_t)lg;
        // normal maps and distant terrain: capped lower by the renderer (kChainLow, as mobile_archives.py's --low-cap)
        std::string n = s.path.empty() ? s.name : s.path;
        for (auto& ch : n) ch = (char)tolower((unsigned char)ch);
        for (auto& ch : n) if (ch == '/') ch = '\\';
        bool low = (n.size() > 6 && n.compare(n.size() - 6, 6, "_n.dds") == 0) || n.find("textures\\landscape\\lod") != std::string::npos;
        if (low) c.c.src_log2 |= texpack::kChainLow;
        for (uint32_t l = first; l < mips; ++l) c.levels.push_back(std::make_tuple(hashes[l], lw(l), lh(l), glfmt));
        g_chains.push_back(std::move(c));
        g_chain_of_top[top] = id;
    }
    bool have_trunc = false;
    KeyId trunc;
    for (uint32_t l = first; l < mips; ++l)
    {
        uint32_t m = lw(l) > lh(l) ? lw(l) : lh(l);
        if (m > g_keymax) continue;
        KeyId k = std::make_tuple(hashes[l], lw(l), lh(l));
        if (!have_trunc) { trunc = k; have_trunc = true; }      // the level the shrunk archive keeps
        if (m < texpack::kKeyMin) continue;
        auto kt = g_keys.find(k);
        if (kt == g_keys.end()) g_keys[k] = id;
        else if (kt->second != id) kt->second = ~0u;
    }
    if (have_trunc && !s.archive.empty()) g_streamable.push_back({s.archive, s.path, trunc});
}

double psnr(const uint8_t* a, const uint32_t* b, uint32_t w, uint32_t h, uint32_t pw, bool alpha)
{
    double se = 0;
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
        {
            const uint8_t* s = a + ((size_t)y * pw + x) * 4;         // BGRA (the encoder's input)
            uint32_t d = b[(size_t)y * pw + x];                       // RGBA (etcpak's decoder output)
            int dr = (int)(d & 255) - s[2], dg = (int)((d >> 8) & 255) - s[1], db = (int)((d >> 16) & 255) - s[0];
            se += dr * dr + dg * dg + db * db;
            if (alpha) { int da = (int)(d >> 24) - s[3]; se += da * da; }
        }
    double mse = se / ((double)w * h * (alpha ? 4 : 3));
    return mse <= 0 ? 99.0 : 10 * log10(255.0 * 255.0 / mse);
}

void process(const Source& s)
{
    std::vector<uint8_t> f;
    if (!load(s, f) || f.size() < 128 || memcmp(f.data(), "DDS ", 4)) { ++g_bad; return; }
    auto u32 = [&](size_t o) { uint32_t v; memcpy(&v, f.data() + o, 4); return v; };
    uint32_t h = u32(12), w = u32(16), mips = u32(28), pf_flags = u32(80), fcc = u32(84), caps2 = u32(112);
    if (!(pf_flags & 4)) return;                                  // not a fourCC format (uncompressed: no work)
    bool dxt = fcc == fourcc("DXT1") || fcc == fourcc("DXT2") || fcc == fourcc("DXT3") || fcc == fourcc("DXT4") || fcc == fourcc("DXT5");
    if (!dxt) { if (texpack::is_block_format(fcc)) ++g_skipped_fmt; return; }
    if (caps2 & 0x200000) return;                                 // volume
    if (!mips) mips = 1;
    uint32_t faces = (caps2 & 0x200) ? 6 : 1;
    size_t data0 = 128;
    // the level layout: per face, the whole mip chain
    std::vector<size_t> level_off;
    size_t off = data0;
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t l = 0; l < mips; ++l)
        {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            level_off.push_back(off);
            off += texpack::level_bytes(fcc, lw, lh);
        }
    if (off > f.size()) { ++g_bad; return; }
    uint32_t maxdim = w > h ? w : h;
    uint32_t first = g_skip && mips > g_skip && maxdim >= 512 ? g_skip : 0;
    if (g_max)
        while (first + 1 < mips && ((w >> first) > g_max || (h >> first) > g_max)) ++first;
    std::vector<uint64_t> hashes(mips);
    bool dxt1 = fcc == fourcc("DXT1");
    // DXT1: ETC2 RGB unless any texel is transparent (then RGBA for every level, so the texture stays one format)
    std::vector<std::vector<uint8_t>> rgba(faces * mips);
    bool has_alpha = !dxt1;
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t l = first; l < mips; ++l)
        {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            size_t i = face * mips + l;
            uint32_t pw = (lw + 3) & ~3u, ph = (lh + 3) & ~3u;
            std::vector<uint8_t> px((size_t)lw * lh * 4);
            texpack::decode(fcc, f.data() + level_off[i], texpack::level_bytes(fcc, lw, lh), lw, lh,
                            ((lw + 3) / 4) * texpack::block_bytes(fcc), px.data());
            // padded to whole blocks (edge texels repeated), BGRA as etcpak's ETC encoders expect
            std::vector<uint8_t>& o = rgba[i];
            o.resize((size_t)pw * ph * 4);
            for (uint32_t y = 0; y < ph; ++y)
                for (uint32_t x = 0; x < pw; ++x)
                {
                    const uint8_t* sp = &px[((size_t)(y < lh ? y : lh - 1) * lw + (x < lw ? x : lw - 1)) * 4];
                    uint8_t* d = &o[((size_t)y * pw + x) * 4];
                    d[0] = sp[2]; d[1] = sp[1]; d[2] = sp[0]; d[3] = sp[3];
                    if (dxt1 && sp[3] < 255) has_alpha = true;
                }
        }
    for (uint32_t face = 0; face < faces; ++face)
        for (uint32_t l = first; l < mips; ++l)
        {
            uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            size_t i = face * mips + l;
            uint32_t pw = (lw + 3) & ~3u, ph = (lh + 3) & ~3u, blocks = (pw / 4) * (ph / 4);
            Result r;
            r.e.hash = texpack::hash(f.data() + level_off[i], texpack::level_bytes(fcc, lw, lh));
            if (face == 0) hashes[l] = r.e.hash;
            r.e.w = (uint16_t)lw; r.e.h = (uint16_t)lh; r.e.fourcc = fcc;
            r.e.glfmt = has_alpha ? texpack::GL_ETC2_RGBA8_EAC : texpack::GL_ETC2_RGB8;
            r.data.resize((size_t)blocks * (has_alpha ? 16 : 8));
            const uint32_t* src = (const uint32_t*)rgba[i].data();
            if (has_alpha) CompressEtc2Rgba(src, (uint64_t*)r.data.data(), blocks, pw, true);
            else CompressEtc2Rgb(src, (uint64_t*)r.data.data(), blocks, pw, true);
            r.e.size = (uint32_t)r.data.size();
            if (g_verify)
            {
                std::vector<uint32_t> dec((size_t)pw * ph);
                if (has_alpha) DecodeRGBA((const uint64_t*)r.data.data(), dec.data(), pw, ph);
                else DecodeRGB((const uint64_t*)r.data.data(), dec.data(), pw, ph);
                double p = psnr(rgba[i].data(), dec.data(), lw, lh, pw, has_alpha);
                double cur = g_psnr_sum.load();
                while (!g_psnr_sum.compare_exchange_weak(cur, cur + p)) {}
                ++g_psnr_n;
            }
            g_bytes_in += texpack::level_bytes(fcc, lw, lh);
            ++g_levels;
            put(r);
        }
    uint32_t tw = w >> first ? w >> first : 1, th = h >> first ? h >> first : 1;
    if (g_keymax && faces == 1 && mips - first >= 2 && (tw > g_keymax || th > g_keymax))
        put_chain(s, w, h, mips, first, has_alpha ? texpack::GL_ETC2_RGBA8_EAC : texpack::GL_ETC2_RGB8, hashes);
}

}  // namespace

int main(int argc, char** argv)
{
    std::string out, stream_list;
    unsigned jobs = std::thread::hardware_concurrency();
    std::vector<std::string> inputs;
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--skip" && i + 1 < argc) g_skip = (uint32_t)atoi(argv[++i]);
        else if (a == "--jobs" && i + 1 < argc) jobs = (unsigned)atoi(argv[++i]);
        else if (a == "--max" && i + 1 < argc) g_max = (uint32_t)atoi(argv[++i]);
        else if (a == "--keymax" && i + 1 < argc) g_keymax = (uint32_t)atoi(argv[++i]);
        else if (a == "--stream-list" && i + 1 < argc) stream_list = argv[++i];
        else if (a == "--verify") g_verify = true;
        else inputs.push_back(a);
    }
    if (out.empty() || inputs.empty())
    {
        fprintf(stderr, "usage: texpack --out <file> [--skip N] [--max N] [--keymax N] [--stream-list FILE] [--jobs N] [--verify] "
                        "<archive.bsa | folder> ...\n");
        return 2;
    }
    std::vector<Source> src;
    for (auto& in : inputs)
    {
        struct stat st;
        if (stat(in.c_str(), &st)) { fprintf(stderr, "%s: missing\n", in.c_str()); return 1; }
        if (S_ISDIR(st.st_mode)) { size_t n = src.size(); scan_dir(in, src); printf("%s: %zu textures\n", in.c_str(), src.size() - n); }
        else if (!scan_bsa(in, src)) return 1;
    }
    std::string tmp = out + ".data.tmp";
    g_data = fopen(tmp.c_str(), "wb");
    if (!g_data) { perror(tmp.c_str()); return 1; }
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < jobs; ++t)
        pool.emplace_back([&] {
            for (size_t i; (i = next++) < src.size();)
            {
                process(src[i]);
                if (i % 2000 == 0) { printf("  %zu / %zu\n", i, src.size()); fflush(stdout); }
            }
        });
    for (auto& t : pool) t.join();
    fclose(g_data);

    // header + sorted index + data
    std::vector<texpack::Entry> idx;
    for (auto& kv : g_entries) idx.push_back(kv.second);
    std::sort(idx.begin(), idx.end(), [](const texpack::Entry& a, const texpack::Entry& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.w != b.w ? a.w < b.w : a.h != b.h ? a.h < b.h : a.glfmt < b.glfmt;
    });
    texpack::Header hd = {};
    memcpy(hd.magic, texpack::kMagic, 8);
    hd.version = texpack::kVersion;
    hd.count = (uint32_t)idx.size();
    hd.skip = g_skip;
    // v2 tables: chains (refs = index positions), keys that name one chain
    std::map<LevelKey, uint32_t> pos;
    for (uint32_t i = 0; i < idx.size(); ++i) pos[std::make_tuple(idx[i].hash, idx[i].w, idx[i].h, idx[i].glfmt)] = i;
    std::vector<texpack::Chain> chains;
    std::vector<uint32_t> refs;
    for (auto& c : g_chains)
    {
        texpack::Chain x = c.c;
        x.first_ref = (uint32_t)refs.size();
        for (auto& l : c.levels) refs.push_back(pos.at(l));
        chains.push_back(x);
    }
    std::vector<texpack::Key> keys;
    size_t ambiguous = 0;
    for (auto& kv : g_keys)
    {
        if (kv.second == ~0u) { ++ambiguous; continue; }
        texpack::Key k = {std::get<0>(kv.first), std::get<1>(kv.first), std::get<2>(kv.first), kv.second};
        keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end(), [](const texpack::Key& a, const texpack::Key& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.w != b.w ? a.w < b.w : a.h < b.h;
    });
    texpack::ExtV2 ext = {};
    ext.chains = (uint32_t)chains.size(); ext.keys = (uint32_t)keys.size(); ext.refs = (uint32_t)refs.size();
    ext.keymax = g_keymax; ext.max_size = g_max;
    ext.chain_off = sizeof hd + sizeof ext + idx.size() * sizeof(texpack::Entry);
    ext.key_off = ext.chain_off + chains.size() * sizeof(texpack::Chain);
    ext.ref_off = ext.key_off + keys.size() * sizeof(texpack::Key);
    uint64_t base = ext.ref_off + refs.size() * sizeof(uint32_t);
    base = (base + 15) & ~15ull;
    for (auto& e : idx) e.offset += base;
    FILE* o = fopen(out.c_str(), "wb");
    if (!o) { perror(out.c_str()); return 1; }
    fwrite(&hd, sizeof hd, 1, o);
    fwrite(&ext, sizeof ext, 1, o);
    fwrite(idx.data(), sizeof(texpack::Entry), idx.size(), o);
    fwrite(chains.data(), sizeof(texpack::Chain), chains.size(), o);
    fwrite(keys.data(), sizeof(texpack::Key), keys.size(), o);
    fwrite(refs.data(), sizeof(uint32_t), refs.size(), o);
    for (uint64_t p = ext.ref_off + refs.size() * sizeof(uint32_t); p < base; ++p) fputc(0, o);
    FILE* d = fopen(tmp.c_str(), "rb");
    std::vector<char> buf(1 << 20);
    for (size_t n; (n = fread(buf.data(), 1, buf.size(), d)) > 0;) fwrite(buf.data(), 1, n, o);
    fclose(d);
    fclose(o);
    unlink(tmp.c_str());
    printf("%s: %zu levels (%llu duplicates), %.1f MB DXT -> %.1f MB ETC2; skipped ATI levels %llu, unreadable %llu, skip %u\n",
           out.c_str(), idx.size(), (unsigned long long)g_dups.load(), g_bytes_in / 1e6, g_bytes_out / 1e6,
           (unsigned long long)g_skipped_fmt.load(), (unsigned long long)g_bad.load(), g_skip);
    printf("chains %zu (keys %zu, %zu levels named by two textures left out), refs %zu\n", chains.size(), keys.size(),
           ambiguous, refs.size());
    if (!stream_list.empty())
    {
        FILE* sl = fopen(stream_list.c_str(), "w");
        if (!sl) { perror(stream_list.c_str()); return 1; }
        size_t n = 0, no = 0;
        for (auto& st : g_streamable)
        {
            auto kt = g_keys.find(st.key);
            uint16_t m = std::get<1>(st.key) > std::get<2>(st.key) ? std::get<1>(st.key) : std::get<2>(st.key);
            if (m < texpack::kKeyMin || kt == g_keys.end() || kt->second == ~0u) { ++no; continue; }
            fprintf(sl, "%s\t%s\n", st.archive.c_str(), st.path.c_str());
            ++n;
        }
        fclose(sl);
        printf("%s: %zu streamable textures (%zu without a unique key)\n", stream_list.c_str(), n, no);
    }
    if (g_verify && g_psnr_n) printf("verify: mean PSNR %.2f dB over %llu levels\n", g_psnr_sum / g_psnr_n, (unsigned long long)g_psnr_n.load());
    return 0;
}
