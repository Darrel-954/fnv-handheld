// Shader bytecode from the game's own files (gfx_shsrc.h).
#include "gfx_shsrc.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <unordered_map>

void fnv_host_log(const char* s);

namespace {
struct Code { uint32_t stage; std::vector<uint32_t> words; };
std::unordered_map<std::string, Code> g_code;   // written by the scan thread only, read after g_done
std::atomic<bool> g_done{false};

// the files that hold shaders: FNV_SHADER_SRC=<file>,<file>,.. overrides; =0 turns the scan off
std::vector<std::string> sources()
{
    std::vector<std::string> v;
    if (const char* e = getenv("FNV_SHADER_SRC"))
    {
        std::string a = e;
        if (a == "0") return v;
        for (size_t i = 0; i < a.size();)
        {
            size_t c = a.find(',', i);
            if (c == std::string::npos) c = a.size();
            if (c > i) v.push_back(a.substr(i, c - i));
            i = c + 1;
        }
        return v;
    }
    struct stat st;
    for (const char* p : {"Data/Skyrim - Shaders.bsa", "data/Skyrim - Shaders.bsa", "Data/skyrim - shaders.bsa"})
        if (stat(p, &st) == 0) { v.push_back(p); break; }
    if (v.empty()) return v;   // not Skyrim: its executable alone is not worth a scan
    for (const char* p : {"TESV.exe", "tesv.exe"})
        if (stat(p, &st) == 0) { v.push_back(p); break; }
    return v;
}

// every D3D9 shader 3.0 token stream in [d, d + n) (any 4-byte alignment): the version token, then words until the
// end token, as pal_d3d9.cpp's new_shader() measures one
size_t scan(const uint8_t* d, size_t n, const std::unordered_set<std::string>& need, size_t& found)
{
    size_t streams = 0;
    for (size_t a = 0; a < 4; ++a)
    {
        const size_t nw = (n - a) / 4;
        auto word = [&](size_t i) { uint32_t w; memcpy(&w, d + a + i * 4, 4); return w; };
        for (size_t i = 0; i < nw;)
        {
            const uint32_t v = word(i);
            if (v != 0xFFFE0300u && v != 0xFFFF0300u) { ++i; continue; }
            size_t j = i + 1;
            while (j < nw && j - i < (1u << 18) && word(j) != 0x0000FFFFu) ++j;
            if (j >= nw || word(j) != 0x0000FFFFu) { ++i; continue; }
            ++streams;
            const uint32_t bytes = (uint32_t)((j + 1 - i) * 4);
            uint32_t h[5];
            pal_sha1(d + a + i * 4, bytes, h);
            char key[48];
            snprintf(key, sizeof key, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
            if (need.count(key) && !g_code.count(key))
            {
                Code& c = g_code[key];
                c.stage = v == 0xFFFF0300u ? 1 : 0;
                c.words.resize(bytes / 4);
                memcpy(c.words.data(), d + a + i * 4, bytes);
                ++found;
            }
            i = j + 1;
        }
    }
    return streams;
}

void run(std::unordered_set<std::string> need)
{
    timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    size_t streams = 0, found = 0;
    std::string names;
    for (const std::string& path : sources())
    {
        int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size > 0)
        {
            void* m = mmap(nullptr, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (m != MAP_FAILED)
            {
                madvise(m, (size_t)st.st_size, MADV_SEQUENTIAL);
                streams += scan((const uint8_t*)m, (size_t)st.st_size, need, found);
                munmap(m, (size_t)st.st_size);
                names += (names.empty() ? "" : ", ") + path;
            }
        }
        close(fd);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!names.empty())
    {
        char b[512];
        snprintf(b, sizeof b, "[gfx] shaders from the game files (%s): %zu found, %zu of the %zu listed (%.0f ms)\n",
                 names.c_str(), streams, found, need.size(), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
        fnv_host_log(b);
    }
    g_done.store(true, std::memory_order_release);
}
} // namespace

// renderer thread: once at start, and again after a shader-related setting changed (a new list of shaders to load;
// a scan still running keeps going and this request is dropped)
void shsrc_start(const std::unordered_set<std::string>& need)
{
    static bool started = false;
    if (started && !g_done.load(std::memory_order_acquire)) return;
    started = true;
    if (need.empty()) { g_done.store(true, std::memory_order_release); return; }
    g_done.store(false, std::memory_order_release);
    std::unordered_map<std::string, Code>().swap(g_code);
    std::thread(run, need).detach();
}
bool shsrc_done() { return g_done.load(std::memory_order_acquire); }
const std::vector<uint32_t>* shsrc_find(const std::string& key, uint32_t* stage)
{
    if (!shsrc_done()) return nullptr;
    auto it = g_code.find(key);
    if (it == g_code.end()) return nullptr;
    if (stage) *stage = it->second.stage;
    return &it->second.words;
}
void shsrc_release()
{
    if (shsrc_done()) std::unordered_map<std::string, Code>().swap(g_code);
}
