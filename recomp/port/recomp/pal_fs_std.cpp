// pal_fs backend over stdio and std::filesystem (native test host, node). See pal_fs.h.
#include "pal_fs.h"

#include <stdio.h>
#include <sys/stat.h>

#include <stdlib.h>

#include <string.h>
#include <atomic>
#include <chrono>
#include <filesystem>

#ifdef _WIN32
#include <direct.h>
#define fseeko _fseeki64
#define ftello _ftelli64
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static std::atomic<uint64_t> g_changes;

#ifndef _WIN32
#include <dirent.h>
#include <map>
#include <mutex>
#include <string>
namespace {
// Windows paths are case-insensitive and the game spells the same folder several ways ("Data", "DATA", "data").
// When the exact path does not exist, each component is matched case-insensitively against its directory's
// listing. Listings are cached and dropped whenever this layer has changed a file (g_changes).
std::mutex g_ci_mx;
std::map<std::string, std::map<std::string, std::string>> g_ci_dirs;   // dir -> lower name -> real name
uint64_t g_ci_stamp = ~0ull;
std::string lower(const std::string& s)
{
    std::string r(s);
    for (char& c : r) c = (char)tolower((unsigned char)c);
    return r;
}
const std::map<std::string, std::string>& ci_list(const std::string& dir)
{
    auto it = g_ci_dirs.find(dir);
    if (it != g_ci_dirs.end()) return it->second;
    std::map<std::string, std::string>& m = g_ci_dirs[dir];
    if (DIR* d = opendir(dir.empty() ? "." : dir.c_str()))
    {
        while (dirent* e = readdir(d)) m.emplace(lower(e->d_name), e->d_name);
        closedir(d);
    }
    return m;
}
std::string ci_resolve(const std::string& s)
{
    std::lock_guard<std::mutex> lk(g_ci_mx);
    if (g_ci_stamp != g_changes.load()) { g_ci_dirs.clear(); g_ci_stamp = g_changes.load(); }
    std::string out = s[0] == '/' ? "/" : "";
    size_t i = s[0] == '/' ? 1 : 0;
    while (i <= s.size())
    {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string part = s.substr(i, j - i);
        if (!part.empty() && part != ".")
        {
            std::string dir = out.empty() ? std::string() : (out == "/" ? out : out.substr(0, out.size() - 1));
            const auto& m = ci_list(dir);
            auto hit = part == ".." ? m.end() : m.find(lower(part));
            out += (hit != m.end() ? hit->second : part);
            if (j < s.size()) out += '/';
        }
        i = j + 1;
    }
    return out;
}
} // namespace
#endif

namespace {
std::string norm(const char* p)
{
    std::string s(p ? p : "");
#ifndef _WIN32
    for (char& c : s)
        if (c == '\\') c = '/';
    struct stat st;
    if (!s.empty() && lstat(s.c_str(), &st) != 0) return ci_resolve(s);
#endif
    return s;
}
} // namespace
uint64_t pal_fs_change_count() { return g_changes.load(); }
PalFile* pal_fs_open(const char* path, const char* mode)
{
    if (strpbrk(mode, "wa+")) ++g_changes;
    return (PalFile*)fopen(norm(path).c_str(), mode);
}
size_t pal_fs_read(void* buf, size_t n, PalFile* f) { return fread(buf, 1, n, (FILE*)f); }
size_t pal_fs_write(const void* buf, size_t n, PalFile* f) { ++g_changes; return fwrite(buf, 1, n, (FILE*)f); }
int pal_fs_seek(PalFile* f, int64_t off, int whence) { return fseeko((FILE*)f, off, whence); }
int64_t pal_fs_tell(PalFile* f) { return ftello((FILE*)f); }
void pal_fs_flush(PalFile* f) { fflush((FILE*)f); }
void pal_fs_close(PalFile* f) { fclose((FILE*)f); }
bool pal_fs_stat(const char* path, PalStat* st)
{
#ifdef _WIN32
    struct _stat64 s;
    if (_stat64(norm(path).c_str(), &s)) return false;
#else
    struct stat s;
    if (stat(norm(path).c_str(), &s)) return false;
#endif
    st->dir = (s.st_mode & S_IFMT) == S_IFDIR;
    st->size = (uint64_t)s.st_size;
    st->mtime = (int64_t)s.st_mtime;
    return true;
}
bool pal_fs_list(const char* dir, std::vector<std::string>& names)
{
    static const bool log = getenv("FNV_FS_LOG") != nullptr;   // timing of directory scans (native vs wasm)
    static const auto t0 = std::chrono::steady_clock::now();
    if (log)
        fprintf(stderr, "[fs] %.2f list %s%c", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), dir, 10);
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(norm(dir)), ec)) names.push_back(e.path().filename().string());
    return !ec;
}
bool pal_fs_mkdir(const char* path)
{
#ifdef _WIN32
    return _mkdir(norm(path).c_str()) == 0;
#else
    return mkdir(norm(path).c_str(), 0777) == 0;
#endif
}
bool pal_fs_remove(const char* path) { ++g_changes; return remove(norm(path).c_str()) == 0; }
bool pal_fs_rename(const char* from, const char* to) { ++g_changes; return rename(norm(from).c_str(), norm(to).c_str()) == 0; }
bool pal_fs_copy(const char* from, const char* to, bool fail_if_exists)
{
    std::error_code ec;
    const auto options = fail_if_exists ? fs::copy_options::none : fs::copy_options::overwrite_existing;
    if (!fs::copy_file(norm(from), norm(to), options, ec)) return false;
    ++g_changes;
    return true;
}
std::string pal_fs_resolve(const char* path) { return norm(path); }
void pal_fs_chdir(const char* path)
{
    std::error_code ec;
    fs::current_path(fs::path(norm(path)), ec);
}
std::string pal_fs_cwd()
{
    std::error_code ec;
    return fs::current_path(ec).string();
}
