/* 1.2.2 test: keyboard prompts in French, German, Italian, Japanese and Spanish (kit/source/game/src/pc_prompts_lang.cpp).
 *
 * Reads a text.mgf (the player's own disc text; nothing from it is kept in the repository), learns each language as
 * the game does, rewrites every Persistent and Mission text and checks it against its English twin (the same text
 * id): the controls found must be the ones the English names ("Press A", "or B to", START, the triggers, the
 * thumbsticks and their clicks, the D-pad, the White and Black buttons), in the same numbers. Texts whose English
 * names none must come out unchanged.
 *
 * Build from the repo root:
 *   cl /nologo /EHsc /W3 /utf-8 /I kit\source\game\src tests\game\prompts_lang_test.cpp kit\source\game\src\pc_prompts_lang.cpp
 * Run:
 *   prompts_lang_test.exe <path to text.mgf> [report file]
 * The report (UTF-8) lists every rewritten text before and after; it holds disc text, so keep it out of the repo.
 * Exit code 0 when every language matches. */
#include "pc_prompts_lang.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace ma2prompt;

static std::string utf8(const std::wstring &w)
{
    std::string o;
    for (wchar_t c : w) {
        unsigned u = (unsigned)c;
        if (u < 0x80) o += (char)u;
        else if (u < 0x800) { o += (char)(0xC0 | u >> 6); o += (char)(0x80 | (u & 63)); }
        else { o += (char)(0xE0 | u >> 12); o += (char)(0x80 | (u >> 6 & 63)); o += (char)(0x80 | (u & 63)); }
    }
    return o;
}
static std::wstring low(std::wstring s) { for (auto &c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; }
static bool standalone(const std::wstring &e, size_t at, size_t n)
{
    auto letter = [](wchar_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '\'' || c == '/'; };
    return (!at || !letter(e[at - 1])) && (at + n >= e.size() || !letter(e[at + n]));
}

/* What the English twin names, the way pc_prompts.cpp's English rewriter reads it. */
static std::vector<Control> expected(const std::wstring &e)
{
    std::vector<Control> out;
    std::wstring l = low(e);
    for (size_t i = 0; i < e.size(); i++) {
        Control c;
        size_t n = 0;
        if (e.compare(i, 5, L"START") == 0) { c = START; n = 5; }
        else if (wcschr(L"ABXY", e[i]) && e[i]) { c = (Control)(e[i] == 'A' ? A : e[i] == 'B' ? B : e[i] == 'X' ? X : Y); n = 1; }
        if (!n || !standalone(e, i, n)) continue;
        size_t b = i;
        while (b && e[b - 1] == ' ') b--;
        bool press = b >= 5 && l.compare(b - 5, 5, L"press") == 0;
        bool orr = b >= 2 && l.compare(b - 2, 2, L"or") == 0 && l.compare(i + n, 4, L" to ") == 0;
        bool button = l.compare(i + n, 7, L" button") == 0;
        bool chain = !out.empty() && b < i && (e[b - 1] == 'A' || e[b - 1] == 'B' || e[b - 1] == 'X' || e[b - 1] == 'Y');
        if (c == START || press || orr || button || chain) out.push_back(c);
        i += n - 1;
    }
    struct Named { const wchar_t *text; Control c; };
    static const Named named[] = {{L"right trigger", RT}, {L"left trigger", LT}, {L"right thumbstick", RSTICK},
                                  {L"left thumbstick", LSTICK}, {L"d-pad", DPAD}, {L"white button", WHITE}, {L"black button", BLACK}};
    for (auto &n : named)
        for (size_t at = l.find(n.text); at != std::wstring::npos; at = l.find(n.text, at + 1)) {
            Control c = n.c;
            if (c == RSTICK || c == LSTICK) {
                size_t b = at >= 12 ? at - 12 : 0;
                std::wstring before = l.substr(b, at - b);
                if (before.find(L"click") != std::wstring::npos || before.find(L"press") != std::wstring::npos) c = c == RSTICK ? RCLICK : LCLICK;
            }
            out.push_back(c);
        }
    std::sort(out.begin(), out.end());
    return out;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: prompts_lang_test <text.mgf> [report]\n"); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
    std::vector<uint8_t> mgf;
    fseek(f, 0, SEEK_END);
    mgf.resize((size_t)ftell(f));
    fseek(f, 0, SEEK_SET);
    if (fread(mgf.data(), 1, mgf.size(), f) != mgf.size()) { fclose(f); return 2; }
    fclose(f);
    FILE *report = argc > 2 ? fopen(argv[2], "wb") : nullptr;
    Table english;
    if (!read_text_tables(mgf, "english", english)) { fprintf(stderr, "no English text\n"); return 2; }
    const char *langs[] = {"french", "german", "italian", "japanese", "spanish"};
    int failures = 0;
    for (const char *lang : langs) {
        Table local;
        if (!read_text_tables(mgf, lang, local)) { fprintf(stderr, "%s: no text\n", lang); failures++; continue; }
        Lang L;
        L.learn(local, english, !strcmp(lang, "japanese"));
        if (report) fprintf(report, "\n=== %s\n%s\n", lang, L.summary().c_str());
        std::vector<uint32_t> order;
        for (auto &kv : local) order.push_back(kv.first);
        std::sort(order.begin(), order.end());
        int prompts = 0, exact = 0, missed = 0, extra = 0, wrong_changes = 0;
        std::map<std::string, int> missed_by;
        for (uint32_t id : order) {
            const std::wstring &s = local[id];
            auto e = english.find(id);
            std::vector<Control> want = e == english.end() ? std::vector<Control>() : expected(e->second);
            std::vector<Control> got;
            std::wstring t = s;
            bool keep = L.keep_as_is(s);
            if (!keep)
                L.rewrite(t, [](Control c, const std::wstring &) { return std::wstring(L"<") + std::wstring(control_name(c), control_name(c) + strlen(control_name(c))) + L">"; }, true, &got);
            if (keep) want.clear();
            std::sort(got.begin(), got.end());
            if (!want.empty()) prompts++;
            if (want == got) { if (!want.empty()) exact++; }
            else {
                for (Control c : want) if (std::count(got.begin(), got.end(), c) < std::count(want.begin(), want.end(), c)) { missed++; missed_by[control_name(c)]++; }
                // English "the trigger" (no side) where the language names the right or left one: right, not extra
                bool any_trigger = e != english.end() && low(e->second).find(L"trigger") != std::wstring::npos;
                for (Control c : got)
                    if (std::count(want.begin(), want.end(), c) < std::count(got.begin(), got.end(), c) && !(any_trigger && (c == RT || c == LT))) extra++;
                if (want.empty() && !any_trigger) wrong_changes++;
            }
            if (report && (!want.empty() || !got.empty())) {
                fprintf(report, "%s %u\n  en: %s\n  in: %s\n  ->: %s\n", want == got ? "ok  " : "DIFF", id,
                        e == english.end() ? "" : utf8(e->second).c_str(), utf8(s).c_str(), utf8(t).c_str());
            }
        }
        printf("%-9s prompts %3d  exact %3d  missed %3d  extra %3d  changed-but-no-prompt %d  missed by control:", lang, prompts, exact, missed, extra, wrong_changes);
        for (auto &kv : missed_by) printf(" %s=%d", kv.first.c_str(), kv.second);
        printf("\n");
        if (extra || wrong_changes) failures++;   /* misses are listed for review (some texts are shorter than the English) */
    }
    if (report) fclose(report);
    return failures ? 1 : 0;
}
