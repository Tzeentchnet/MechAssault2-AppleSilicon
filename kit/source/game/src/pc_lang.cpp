// 1.2.2: the game's language setting and the PC-added text in six languages (see pc_lang.h).
#include "pc_lang.h"
#include "pc_storage.h"        // ma2_pc_ini_put: pc_settings.ini written whole
#include <windows.h>
#include "ma2_startup_policy.h"    // ma2_key_name_scan
#include "platform/pc_frontend.h"  // PC_VK_WHEEL_UP / DOWN
#include "pc_path.h"               // 1.2.4: PC_PATH_BYTES (UTF-8 paths)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void xbox_set_language(unsigned long language);          // kernel_xbox.c: XC_LANGUAGE
extern "C" BOOL xbox_translate_path(const char *xbox_path, WCHAR *host_path_buf, DWORD buf_size);

namespace {
struct Row { uint32_t game; const wchar_t *text[MA2_PC_LANG_COUNT]; };
const Row rows[MA2_T_COUNT] = {
#include "lang/pc_strings.inc"
};
// enum Ma2Language order -> the ini value, the Xbox XC_LANGUAGE value, the disc's folder name
const char *const ini_names[MA2_PC_LANG_COUNT] = {"English", "French", "German", "Italian", "Japanese", "Spanish"};
const unsigned long xbox_values[MA2_PC_LANG_COUNT] = {1, 4, 3, 6, 2, 5};

int running = MA2_PC_LANG_EN, chosen = MA2_PC_LANG_EN;
char ini_path[PC_PATH_BYTES];

int parse_language(const char *value)
{
    if (!value || !*value) return -1;
    for (int i = 0; i < MA2_PC_LANG_COUNT; i++)
        if (!_stricmp(value, ini_names[i])) return i;
    static const char *const codes[MA2_PC_LANG_COUNT] = {"en", "fr", "de", "it", "ja", "es"};
    for (int i = 0; i < MA2_PC_LANG_COUNT; i++)
        if (!_stricmp(value, codes[i])) return i;
    return -1;
}

// The disc's Persistent.mgText for the running language: an uncompressed 'mgf ' archive (text.mgf) holding
// interface/Text/<Language>/Persistent.mgText, an 'MGIc' container whose 'data' block is u32 count, lowest id,
// highest id, header size, then count x (id, offset) and zero-terminated UTF-16LE strings.
std::once_flag game_once;
std::unordered_map<uint32_t, std::wstring> game_words;
// The running language's ArialUnicodeMSBold14 (interface/fonts/<Language>/..., the settings pages' row font):
// each glyph line "glyph = code, flags, A, B, C, A+B+C, ..." gives its advance in font pixels.
std::unordered_map<uint32_t, int> font_advance;

uint32_t rd32(const std::vector<uint8_t> &b, size_t at) { return at + 4 <= b.size() ? b[at] | b[at + 1] << 8 | b[at + 2] << 16 | (uint32_t)b[at + 3] << 24 : 0; }

void load_game_text()
{
    WCHAR host[MAX_PATH];
    if (!xbox_translate_path("D:\\text.mgf", host, MAX_PATH)) return;
    HANDLE h = CreateFileW(host, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { fprintf(stderr, "[LANG] text.mgf not found; our own text only\n"); return; }
    LARGE_INTEGER size{};
    std::vector<uint8_t> d;
    if (GetFileSizeEx(h, &size) && size.QuadPart > 64 && size.QuadPart < (64 << 20)) {
        d.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(h, d.data(), (DWORD)d.size(), &got, nullptr) || got != d.size()) d.clear();
    }
    CloseHandle(h);
    if (d.size() < 44 || memcmp(d.data(), "mgf ", 4)) { fprintf(stderr, "[LANG] text.mgf: unknown format\n"); return; }
    const uint32_t nf = rd32(d, 12), of = rd32(d, 20), nd = rd32(d, 24), od = rd32(d, 32), ls = rd32(d, 36), os = rd32(d, 40);
    // A damaged archive costs no more than a real one (130 rows, names under 32 characters, texts under 400).
    if ((uint64_t)of + nf * 32ull > d.size() || (uint64_t)od + nd * 24ull > d.size() || (uint64_t)os + ls > d.size() || nd > 4096) return;
    auto name = [&](uint32_t off) { std::string s; for (uint32_t i = off; i < ls && i - off < 256 && d[os + i]; i++) s += (char)d[os + i]; return s; };
    std::string want = std::string("interface/text/") + ini_names[running] + "/persistent.mgtext";
    std::string want_font = std::string("interface/fonts/") + ini_names[running] + "/arialunicodemsbold14.mgfont";
    for (auto &c : want) c = (char)tolower((unsigned char)c);
    for (auto &c : want_font) c = (char)tolower((unsigned char)c);
    std::vector<uint8_t> t, font;
    for (uint32_t i = 0; i < nd && (t.empty() || font.empty()); i++) {
        int32_t file = (int32_t)rd32(d, od + i * 24 + 20);
        if (file < 0 || (uint32_t)file >= nf) continue;
        std::string path;
        for (int32_t at = (int32_t)i, guard = 0; at >= 0 && (uint32_t)at < nd && guard < 64 && path.size() < 512; guard++) {
            std::string part = name(rd32(d, od + at * 24 + 16));
            while (!part.empty() && (part.back() == '\\' || part.back() == '/')) part.pop_back();
            while (!part.empty() && (part.front() == '\\' || part.front() == '/')) part.erase(part.begin());
            if (!part.empty()) path = path.empty() ? part : part + "/" + path;
            at = (int32_t)rd32(d, od + at * 24 + 4);
        }
        for (auto &c : path) c = c == '\\' ? '/' : (char)tolower((unsigned char)c);
        if (path != want && path != want_font) continue;
        const uint32_t at = rd32(d, of + file * 32 + 24), n = rd32(d, of + file * 32 + 12);
        if ((uint64_t)at + n <= d.size()) (path == want ? t : font).assign(d.begin() + at, d.begin() + at + n);
    }
    for (size_t p = 0; p < font.size();) {
        size_t e = p;
        while (e < font.size() && font[e] != '\n') e++;
        std::string line(font.begin() + p, font.begin() + e);
        unsigned code = 0, flags = 0;
        int a = 0, b = 0, c = 0, abc = 0;
        if (line.compare(0, 5, "glyph") == 0) {
            size_t eq = line.find('=');
            if (eq != std::string::npos && sscanf_s(line.c_str() + eq + 1, " %x , %x , %d , %d , %d , %d", &code, &flags, &a, &b, &c, &abc) == 6)
                font_advance[code] = abc;
        }
        p = e + 1;
    }
    size_t base = 0;
    for (size_t i = 0; i + 8 <= t.size() && i < 256; i++)
        if (!memcmp(t.data() + i, "data", 4)) { base = i + 8; break; }
    if (!base) { fprintf(stderr, "[LANG] %s not found in text.mgf\n", want.c_str()); return; }
    const uint32_t count = rd32(t, base), head = rd32(t, base + 12);
    if (head < 16 || count > 65536 || base + head + (uint64_t)count * 8 > t.size()) return;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t id = rd32(t, base + head + i * 8), at = rd32(t, base + head + i * 8 + 4);
        std::wstring w;
        for (size_t k = base + at; k + 1 < t.size() && w.size() < 1024; k += 2) {
            wchar_t c = (wchar_t)(t[k] | t[k + 1] << 8);
            if (!c) break;
            w.push_back(c);
        }
        game_words.emplace(id, std::move(w));
    }
    fprintf(stderr, "[LANG] %s: %zu game texts\n", ini_names[running], game_words.size());
}

std::once_flag utf8_once;
std::string utf8[MA2_T_COUNT];
}  // namespace

extern "C" void ma2_lang_initialize(const char *ini)
{
    if (ini) GetFullPathNameA(ini, sizeof(ini_path), ini_path, nullptr);
    char value[32] = "";
    if (ini_path[0]) GetPrivateProfileStringA("Language", "Language", "English", value, sizeof value, ini_path);
    int saved = parse_language(value);
    if (saved < 0) {
        if (value[0]) fprintf(stderr, "[LANG] [Language] Language=%s is not one of the six; English\n", value);
        saved = MA2_PC_LANG_EN;
    }
    chosen = running = saved;
    const char *forced = getenv("RECOMP_LANGUAGE");   // a test run: does not change the saved setting
    if (forced && *forced) {
        int f = parse_language(forced);
        if (f >= 0) running = f;
    }
    xbox_set_language(xbox_values[running]);
    fprintf(stderr, "[LANG] language %s (XC_LANGUAGE %lu)%s\n", ini_names[running], xbox_values[running],
            running != chosen ? " from RECOMP_LANGUAGE" : "");
}

extern "C" int ma2_lang(void) { return running; }
extern "C" int ma2_lang_chosen(void) { return chosen; }
extern "C" const char *ma2_lang_ini_name(int lang) { return lang >= 0 && lang < MA2_PC_LANG_COUNT ? ini_names[lang] : ini_names[0]; }

extern "C" void ma2_lang_choose(int lang)
{
    if (lang < 0 || lang >= MA2_PC_LANG_COUNT) return;
    chosen = lang;
    if (ini_path[0] && !ma2_pc_ini_put(ini_path, "Language", "Language", ini_names[lang]))
        fprintf(stderr, "[LANG] could not save the language (Windows error %lu)\n", GetLastError());
    else
        fprintf(stderr, "[LANG] %s chosen; applies at the next start\n", ini_names[lang]);
}

extern "C" const wchar_t *ma2_game_text(uint32_t id)
{
    std::call_once(game_once, load_game_text);
    auto it = game_words.find(id);
    return it == game_words.end() || it->second.empty() ? nullptr : it->second.c_str();
}

extern "C" int ma2_game_font_width(const wchar_t *text)
{
    std::call_once(game_once, load_game_text);
    if (!text || font_advance.empty()) return -1;
    int width = 0;
    for (; *text; text++) {
        auto it = font_advance.find((uint32_t)*text);
        if (it == font_advance.end()) return -1;
        width += it->second;
    }
    return width;
}

extern "C" const wchar_t *ma2_text(enum Ma2PcText id)
{
    if ((unsigned)id >= MA2_T_COUNT) return L"";
    const Row &r = rows[id];
    // English is always our own column: exactly the 1.2.1 text.
    if (running != MA2_PC_LANG_EN && r.game)
        if (const wchar_t *g = ma2_game_text(r.game)) return g;
    return r.text[running];
}

extern "C" void ma2_key_display_name(int vk, wchar_t *out, size_t size)
{
    if (!out || !size) return;
    Ma2PcText id = MA2_T_COUNT;
    switch (vk) {
    case VK_LBUTTON: id = MA2_T_KEY_MOUSE_LEFT; break;
    case VK_RBUTTON: id = MA2_T_KEY_MOUSE_RIGHT; break;
    case VK_MBUTTON: id = MA2_T_KEY_MOUSE_MIDDLE; break;
    case VK_XBUTTON1: id = MA2_T_KEY_MOUSE4; break;
    case VK_XBUTTON2: id = MA2_T_KEY_MOUSE5; break;
    case VK_RETURN: id = MA2_T_KEY_ENTER; break;
    case VK_ESCAPE: id = MA2_T_KEY_ESC; break;
    case PC_VK_WHEEL_UP: id = MA2_T_KEY_WHEEL_UP; break;     /* 1.2.2: the wheel can be bound (QTE lane) */
    case PC_VK_WHEEL_DOWN: id = MA2_T_KEY_WHEEL_DOWN; break;
    }
    if (id == MA2_T_COUNT && running != MA2_PC_LANG_EN) switch (vk) {
    case VK_SPACE: id = MA2_T_KEY_SPACE; break;
    case VK_TAB: id = MA2_T_KEY_TAB; break;
    case VK_BACK: id = MA2_T_KEY_BACKSPACE; break;
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: id = MA2_T_KEY_SHIFT; break;
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: id = MA2_T_KEY_CTRL; break;
    case VK_MENU: case VK_LMENU: case VK_RMENU: id = MA2_T_KEY_ALT; break;
    case VK_CAPITAL: id = MA2_T_KEY_CAPS; break;
    case VK_UP: id = MA2_T_KEY_UP; break;
    case VK_DOWN: id = MA2_T_KEY_DOWN; break;
    case VK_LEFT: id = MA2_T_KEY_LEFT; break;
    case VK_RIGHT: id = MA2_T_KEY_RIGHT; break;
    case VK_PRIOR: id = MA2_T_KEY_PGUP; break;
    case VK_NEXT: id = MA2_T_KEY_PGDN; break;
    case VK_HOME: id = MA2_T_KEY_HOME; break;
    case VK_END: id = MA2_T_KEY_END; break;
    case VK_INSERT: id = MA2_T_KEY_INSERT; break;
    case VK_DELETE: id = MA2_T_KEY_DELETE; break;
    }
    if (id != MA2_T_COUNT) { wcsncpy_s(out, size, ma2_text(id), _TRUNCATE); return; }
    if (!GetKeyNameTextW((LONG)(ma2_key_name_scan(vk) << 16), out, (int)size))
        swprintf_s(out, size, ma2_text(MA2_T_KEY_UNKNOWN), (unsigned)vk);
}

extern "C" const wchar_t *ma2_text_in(enum Ma2PcText id, int lang)
{
    return (unsigned)id < MA2_T_COUNT && lang >= 0 && lang < MA2_PC_LANG_COUNT ? rows[id].text[lang] : L"";
}

extern "C" const char *ma2_text8(enum Ma2PcText id)
{
    std::call_once(utf8_once, [] {
        for (int i = 0; i < MA2_T_COUNT; i++) {
            const wchar_t *w = ma2_text((enum Ma2PcText)i);
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
            std::string s(n > 0 ? n - 1 : 0, '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
            utf8[i] = std::move(s);
        }
    });
    return (unsigned)id < MA2_T_COUNT ? utf8[id].c_str() : "";
}
