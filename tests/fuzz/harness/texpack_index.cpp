/* The texture pack index reader (kit/source/runtime/src/kernel/nv2a_texture_pack.cpp: index.json through jsmn, the
 * resource checks, and the merge of the PC sprite pack's index): both packs read the fuzz input. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#define JSMN_STATIC
#define JSMN_STRICT
#include "vendor/jsmn/jsmn.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "fuzz_common.h"

#include "slice0.inc"

static std::filesystem::path g_root;
static int fuzz_one(const uint8_t *data, size_t size)
{
    if (g_root.empty()) {
        g_root = std::filesystem::u8path(fuzz_temp_path("_texpack"));
        for (const char *d : {"main/2x", "pc/2x", "main/4x", "pc/4x"}) std::filesystem::create_directories(g_root / d);
        _putenv_s("RECOMP_TEXTURE_PACK_DIR", (g_root / "main").string().c_str());
        _putenv_s("RECOMP_PC_TEXTURE_PACK_DIR", (g_root / "pc").string().c_str());
    }
    for (const char *d : {"main/2x/index.json", "pc/2x/index.json", "main/4x/index.json", "pc/4x/index.json"}) {
        std::ofstream f(g_root / d, std::ios::binary | std::ios::trunc);
        f.write((const char *)data, (std::streamsize)size);
    }
    for (int scale : {2, 4}) {
        Pack p;
        load_index(p, scale);
        /* what the lookups use later: every entry names a resource */
        for (auto &m : p.matches) if (m.second >= p.entries.size() || p.entries[m.second].resource >= p.resources.size()) abort();
    }
    return 0;
}
