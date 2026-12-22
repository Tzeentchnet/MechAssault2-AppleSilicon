// The installer stub's kit reader (installer-exe/stub.cpp): the trailer (also behind an Authenticode table), the
// "MA2KIT01" index and LZMA unpacking (lzma_dec.h). Every file the stub would write must land inside the unpack folder;
// writes go to NUL. The input is the whole installer file.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <compressapi.h>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>
#include <atomic>
#include <algorithm>
#include <cwctype>
#include "lzma_dec.h"
#include "fuzz_common.h"

namespace fs = std::filesystem;
static fs::path g_dest;

static bool inside_dest(const fs::path &p, bool or_equal) {
    std::wstring n = p.lexically_normal().wstring(), d = g_dest.lexically_normal().wstring();
    for (auto &c : n) c = (wchar_t)towlower(c == L'/' ? L'\\' : c);
    for (auto &c : d) c = (wchar_t)towlower(c == L'/' ? L'\\' : c);
    while (!n.empty() && n.back() == L'\\') n.pop_back();
    if (or_equal && n == d) return true;
    return n.size() > d.size() && !n.compare(0, d.size(), d) && n[d.size()] == L'\\';
}
static HANDLE fuzz_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE templ) {
    if (access & GENERIC_WRITE) {
        if (!inside_dest(fs::path(name), false)) { fwprintf(stderr, L"write outside the unpack folder: %ls\n", name); abort(); }
        return CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    return CreateFileW(name, access, share, sa, disp, flags, templ);
}
namespace std::filesystem {
inline bool fuzz_create_directories(const path &p, std::error_code &ec) {
    if (!inside_dest(p, true)) { fwprintf(stderr, L"folder outside the unpack folder: %ls\n", p.c_str()); abort(); }
    ec.clear();
    return true;
}
}
#define CreateFileW fuzz_CreateFileW
#define create_directories fuzz_create_directories

#include "slice0.inc"

static int fuzz_one(const uint8_t *data, size_t size) {
    const char *path = fuzz_temp_path(".exe");
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    if (size) fwrite(data, 1, size, f);
    fclose(f);
    if (g_dest.empty()) g_dest = fs::absolute(fs::path(path).parent_path() / L"unpacked").lexically_normal();
    Unpack u;
    u.exe = widen(path);
    u.dest = g_dest.wstring();
    Trailer t{};
    if (!read_trailer(u.exe, t)) { t.offset = 0; t.size = size; }   // also the payload on its own
    unpack(&u, t);
    if (!u.finished) { fprintf(stderr, "unpack returned unfinished\n"); abort(); }
    return 0;
}
