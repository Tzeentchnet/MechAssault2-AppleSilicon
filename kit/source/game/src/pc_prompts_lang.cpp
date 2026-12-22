// 1.2.2: keyboard prompts in the other five languages, learnt from the game's own text (see pc_prompts_lang.h).
#include "pc_prompts_lang.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace ma2prompt {

const char *control_name(Control c)
{
    static const char *const names[CONTROL_COUNT] = {"A", "B", "X", "Y", "START", "White", "Black", "RT", "LT",
                                                     "LeftStick", "RightStick", "LeftClick", "RightClick", "DPad"};
    return c >= 0 && c < CONTROL_COUNT ? names[c] : "?";
}

namespace {

enum Cls { OTHER, LATIN, HIRA, KATA, KANJI };
int cls(wchar_t c)
{
    if (c >= 0x3040 && c <= 0x309F) return HIRA;
    if ((c >= 0x30A0 && c <= 0x30FF) || (c >= 0xFF66 && c <= 0xFF9F)) return KATA;
    if ((c >= 0x4E00 && c <= 0x9FFF) || c == 0x3005) return KANJI;
    if (c < 128) return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ? LATIN : OTHER;
    if (c >= 0xC0 && c <= 0x24F && c != 0xD7 && c != 0xF7) return LATIN;
    if (c >= 0x370 && c <= 0x52F) return LATIN;
    return OTHER;
}
bool word(wchar_t c) { return cls(c) != OTHER; }
wchar_t low(wchar_t c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 32;
    if (c >= 0x100 && c <= 0x17F && !(c & 1)) return c + 1;
    return c;
}
wchar_t upper(wchar_t c)
{
    if (c >= 'a' && c <= 'z') return c - 32;
    if (c >= 0xE0 && c <= 0xFE && c != 0xF7) return c - 32;
    return c;
}
std::wstring lower(std::wstring s)
{
    for (auto &c : s) c = low(c);
    return s;
}
bool clause_end(wchar_t c)
{
    return wcschr(L".!?;:\r\n\x3002\x3001\xFF01\xFF1F\xFF0C\xFF1A", c) != nullptr && c;
}
// The cls()==same run starting at 'at' (a word), or 0 when at is not a word character.
size_t run(const std::wstring &s, size_t at)
{
    if (at >= s.size() || !word(s[at])) return 0;
    int k = cls(s[at]);
    size_t e = at;
    while (e < s.size() && cls(s[e]) == k) e++;
    return e - at;
}

struct Tok { size_t at, len; };
// Words in s (runs of one script), each with where it starts.
std::vector<Tok> words(const std::wstring &s)
{
    std::vector<Tok> out;
    for (size_t i = 0; i < s.size();) {
        size_t n = run(s, i);
        if (n) { out.push_back({i, n}); i += n; } else i++;
    }
    return out;
}

// A capital A, B, X or Y, or START, standing on its own: no Latin letter or digit touches it, and it is not part
// of "E/A" or an apostrophe word. Returns its length, or 0.
size_t button_token(const std::wstring &s, size_t at, Control *control)
{
    if (at >= s.size()) return 0;
    if (at && (cls(s[at - 1]) == LATIN || wcschr(L"/'\x2019", s[at - 1]))) return 0;
    size_t n = 0;
    Control c = A;
    switch (s[at]) {
    case 'A': n = 1; c = A; break;
    case 'B': n = 1; c = B; break;
    case 'X': n = 1; c = X; break;
    case 'Y': n = 1; c = Y; break;
    case 'S': if (s.compare(at, 5, L"START") == 0) { n = 5; c = START; } break;
    default: break;
    }
    if (!n) return 0;
    if (at + n < s.size() && (cls(s[at + n]) == LATIN || wcschr(L"/'\x2019", s[at + n]))) return 0;
    if (control) *control = c;
    return n;
}

// The English twin's buttons, in order, each with its following text ("to continue"), lower case.
std::vector<std::pair<Control, std::wstring>> english_buttons(const std::wstring &e)
{
    std::vector<std::pair<Control, std::wstring>> out;
    std::wstring l = lower(e);
    for (size_t i = 0; i < e.size(); i++) {
        Control c;
        size_t n = button_token(e, i, &c);
        if (!n) continue;
        // "Press A", "or B to", "A button", "START": the same shapes the English rewriter takes.
        size_t b = i;
        while (b && e[b - 1] == ' ') b--;
        bool press = b >= 5 && l.compare(b - 5, 5, L"press") == 0;
        bool orr = b >= 2 && l.compare(b - 2, 2, L"or") == 0 && l.compare(i + n, 4, L" to ") == 0;
        bool button = l.compare(i + n, 7, L" button") == 0;
        if (c == START || press || orr || button) {
            size_t f = i + n;
            while (f < l.size() && l[f] == ' ') f++;
            if (l.compare(f, 6, L"button") == 0) { f += 6; while (f < l.size() && l[f] == ' ') f++; }
            out.push_back({c, l.substr(f)});
        }
        i += n - 1;
    }
    return out;
}

template <class K> void top(std::map<K, int> &counts, int at_least, std::vector<K> &out)
{
    std::vector<std::pair<int, K>> v;
    for (auto &kv : counts)
        if (kv.second >= at_least) v.push_back({kv.second, kv.first});
    std::sort(v.begin(), v.end(), [](const std::pair<int, K> &a, const std::pair<int, K> &b) { return a.first > b.first; });
    for (auto &x : v) out.push_back(x.second);
}

bool contains(const std::unordered_set<std::wstring> &s, const std::wstring &w) { return s.find(w) != s.end(); }

std::string utf8(const std::wstring &w)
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

uint32_t rd32(const std::vector<uint8_t> &b, size_t at)
{
    return at + 4 <= b.size() ? b[at] | b[at + 1] << 8 | b[at + 2] << 16 | (uint32_t)b[at + 3] << 24 : 0;
}

}  // namespace

bool read_text_tables(const std::vector<uint8_t> &d, const char *language, Table &out)
{
    // text.mgf: 'mgf ' header (file records at +20, directory rows at +32, names at +40), each table an 'MGIc'
    // container whose 'data' block is u32 count, lowest id, highest id, header size, then count x (id, offset)
    // and zero-terminated UTF-16LE strings (the layout pc_lang.cpp reads Persistent.mgText with).
    if (d.size() < 44 || memcmp(d.data(), "mgf ", 4)) return false;
    const uint32_t nf = rd32(d, 12), of = rd32(d, 20), nd = rd32(d, 24), od = rd32(d, 32), ls = rd32(d, 36), os = rd32(d, 40);
    // A damaged archive costs no more than a real one (130 rows, names under 32 characters, texts under 400).
    if ((uint64_t)of + nf * 32ull > d.size() || (uint64_t)od + nd * 24ull > d.size() || (uint64_t)os + ls > d.size() || nd > 4096) return false;
    auto name = [&](uint32_t off) { std::string s; for (uint32_t i = off; i < ls && i - off < 256 && d[os + i]; i++) s += (char)d[os + i]; return s; };
    std::string folder = std::string("interface/text/") + language + "/";
    for (auto &c : folder) c = (char)tolower((unsigned char)c);
    bool any = false;
    for (uint32_t i = 0; i < nd; i++) {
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
        if (path != folder + "persistent.mgtext" && path != folder + "mission.mgtext") continue;
        const uint32_t at = rd32(d, of + file * 32 + 24), n = rd32(d, of + file * 32 + 12);
        if ((uint64_t)at + n > d.size()) continue;
        std::vector<uint8_t> t(d.begin() + at, d.begin() + at + n);
        size_t base = 0;
        for (size_t k = 0; k + 8 <= t.size() && k < 256; k++)
            if (!memcmp(t.data() + k, "data", 4)) { base = k + 8; break; }
        if (!base) continue;
        const uint32_t count = rd32(t, base), head = rd32(t, base + 12);
        if (head < 16 || count > 65536 || base + head + (uint64_t)count * 8 > t.size()) continue;
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t id = rd32(t, base + head + k * 8), off = rd32(t, base + head + k * 8 + 4);
            std::wstring w;
            for (size_t p = base + off; p + 1 < t.size() && w.size() < 1024; p += 2) {
                wchar_t c = (wchar_t)(t[p] | t[p + 1] << 8);
                if (!c) break;
                w.push_back(c);
            }
            out.emplace(id, std::move(w));
        }
        any = true;
    }
    return any;
}

void Lang::learn(const Table &local, const Table &english, bool japanese)
{
    *this = Lang();
    japanese_ = japanese;
    english_ = &english;
    for (auto &kv : local)
        if (!kv.second.empty()) ids.emplace(kv.second, kv.first);

    // 1. "Press A to ...": the words before the button (in its clause) and the word after it.
    std::map<std::vector<std::wstring>, int> press_count;
    std::map<std::vector<std::wstring>, std::wstring> press_seen;
    std::map<std::wstring, int> after_count, ja_press_count;
    for (auto &kv : english) {
        const std::wstring &e = kv.second;
        if (e.compare(0, 6, L"Press ") != 0) continue;
        Control want;
        size_t n = button_token(e, 6, &want);
        if (!n || (e.size() > 6 + n && e.compare(6 + n, 4, L" to ") != 0)) continue;
        auto it = local.find(kv.first);
        if (it == local.end()) continue;
        const std::wstring &s = it->second;
        size_t at = std::wstring::npos;
        int hits = 0;
        for (size_t i = 0; i < s.size(); i++) {
            Control c;
            size_t k = button_token(s, i, &c);
            if (k && c == want) { at = i; hits++; i += k - 1; }
        }
        if (hits != 1) continue;
        std::wstring l = lower(s);
        size_t len = want == START ? 5 : 1;
        if (!japanese) {
            std::vector<std::wstring> before;
            size_t b = at;
            while (before.size() < 2) {
                while (b && l[b - 1] == ' ') b--;
                if (!b || cls(l[b - 1]) != LATIN) break;
                size_t e2 = b;
                while (b && cls(l[b - 1]) == LATIN) b--;
                before.insert(before.begin(), l.substr(b, e2 - b));
            }
            if (!before.empty()) {
                press_count[before]++;
                std::wstring &t = press_seen[before];
                if (t.empty() || (cls(t[0]) == LATIN && t[0] == low(t[0]) && s[b] != l[b])) t = s.substr(b, at - b);
            }
        }
        size_t f = at + len;
        while (f < l.size() && (l[f] == ' ' || l[f] == ',' || l[f] == '-')) f++;
        if (size_t r = run(l, f)) {
            after_count[l.substr(f, r)]++;
            // Japanese: the verb after "botan" ("o o(su) (press)" in "botan o oshite")
            size_t g = f + r, h = run(l, g);
            if (japanese && h && cls(l[g]) == HIRA) {
                size_t k = run(l, g + h);
                if (k && cls(l[g + h]) == KANJI) ja_press_count[l.substr(g, h + k)]++;
            }
        }
    }
    {
        int best = 1;
        for (auto &kv : press_count) if (kv.second > best) { best = kv.second; press_main = kv.first; press_text = press_seen[kv.first]; }
        while (!press_text.empty() && press_text.back() == ' ') press_text.pop_back();
        best = 1;
        for (auto &kv : ja_press_count) if (kv.second > best) { best = kv.second; ja_press = kv.first; }
    }
    for (auto &kv : press_count)
        if (kv.second >= 2) press.push_back(kv.first);
    std::sort(press.begin(), press.end(), [](const std::vector<std::wstring> &a, const std::vector<std::wstring> &b) { return a.size() > b.size(); });
    for (auto &kv : after_count)
        if (kv.second >= 2) after.insert(kv.first);

    // A press phrase of two words also counts with its first word alone ("Premi" / "e premi" both end in "premi").
    std::unordered_set<std::wstring> stop;
    for (auto &p : press) for (auto &w : p) stop.insert(w);
    for (auto &w : after) stop.insert(w);

    // 2. The word for a button: shared by the prompts that say "button" in English without naming a letter.
    {
        std::map<std::wstring, int> count;
        for (auto &kv : english) {
            std::wstring e = lower(kv.second);
            if (e.find(L"button") == std::wstring::npos || !english_buttons(kv.second).empty()) continue;
            auto it = local.find(kv.first);
            if (it == local.end()) continue;
            std::wstring l = lower(it->second);
            std::set<std::wstring> seen;
            for (auto &t : words(l)) {
                std::wstring w = l.substr(t.at, t.len);
                if ((cls(w[0]) == LATIN && w.size() >= 4) || cls(w[0]) == KATA) seen.insert(w);
            }
            for (auto &w : seen) count[w]++;
        }
        int best = 0;
        for (auto &kv : count)
            if (!contains(stop, kv.first) || japanese) best = std::max(best, kv.second);
        for (auto &kv : count)
            if (best >= 2 && kv.second == best && (!contains(stop, kv.first) || japanese)) button_word.insert(kv.first);
    }

    // 3. The controls with names: the words their prompts share, checked against the opposite control.
    struct Want { Control c; const wchar_t *english; Control sibling; };
    static const Want wants[] = {
        {RT, L"right trigger", LT}, {LT, L"left trigger", RT}, {RSTICK, L"right thumbstick", LSTICK},
        {LSTICK, L"left thumbstick", RSTICK}, {DPAD, L"d-pad", CONTROL_COUNT}, {WHITE, L"white button", BLACK},
        {BLACK, L"black button", WHITE}};
    std::map<Control, std::vector<std::wstring>> sources;
    std::map<Control, std::vector<bool>> clicks, pulls;
    for (auto &w : wants)
        for (auto &kv : english) {
            std::wstring e = lower(kv.second);
            if (e.find(w.english) == std::wstring::npos) continue;
            auto it = local.find(kv.first);
            if (it == local.end() || it->second.empty()) continue;
            sources[w.c].push_back(lower(it->second));
            pulls[w.c].push_back(e.find(L"pull") != std::wstring::npos);
            clicks[w.c].push_back(e.find(L"click") != std::wstring::npos || e.find(std::wstring(L"press the ") + w.english) != std::wstring::npos ||
                                  e.find(std::wstring(L"press ") + w.english) != std::wstring::npos);
        }
    auto covers = [&](const std::wstring &l, const std::wstring &term) {
        for (size_t at = l.find(term); at != std::wstring::npos; at = l.find(term, at + 1)) {
            if (japanese || ((!at || !word(l[at - 1])) && (at + term.size() >= l.size() || !word(l[at + term.size()]))))
                return true;
        }
        return false;
    };
    std::vector<std::wstring> all_lower;
    for (auto &kv : local) all_lower.push_back(lower(kv.second));
    for (auto &w : wants) {
        const auto &src = sources[w.c];
        if (src.empty()) continue;
        std::map<std::wstring, int> count;
        for (auto &l : src) {
            std::set<std::wstring> grams;
            if (japanese) {
                // Runs without kana particles ("migi toriga" in "migi toriga o hiite"), every part of 2 to 8 characters.
                for (size_t i = 0; i < l.size();) {
                    if (cls(l[i]) != KATA && cls(l[i]) != KANJI && cls(l[i]) != LATIN) { i++; continue; }
                    size_t e = i;
                    while (e < l.size() && (cls(l[e]) == KATA || cls(l[e]) == KANJI || cls(l[e]) == LATIN)) e++;
                    for (size_t a = i; a < e; a++)
                        for (size_t n = 2; n <= 8 && a + n <= e; n++) grams.insert(l.substr(a, n));
                    i = e;
                }
            } else {
                auto ws = words(l);
                // A name comes before the "to" word of its clause ("sur la gachette droite pour ..."): words after
                // it ("pour selectionner un element") are not candidates.
                std::vector<bool> late(ws.size(), false);
                for (size_t k = 0, on = 0; k < ws.size(); k++) {
                    if (k) {
                        for (size_t g = ws[k - 1].at + ws[k - 1].len; g < ws[k].at; g++)
                            if (clause_end(l[g]) || l[g] == ',') on = 0;
                    }
                    late[k] = on != 0;
                    if (after.count(l.substr(ws[k].at, ws[k].len))) on = 1;
                }
                for (size_t a = 0; a < ws.size(); a++) {
                    if (cls(l[ws[a].at]) != LATIN || late[a]) continue;
                    for (size_t n = 1; n <= 4 && a + n <= ws.size(); n++) {
                        size_t last = a + n - 1;
                        bool spaced = true;   // the words are next to each other, one space apart
                        for (size_t k = a + 1; k <= last; k++)
                            if (ws[k].at != ws[k - 1].at + ws[k - 1].len + 1 || l[ws[k].at - 1] != ' ') spaced = false;
                        if (!spaced) break;
                        std::wstring first = l.substr(ws[a].at, ws[a].len), end = l.substr(ws[last].at, ws[last].len);
                        if (first.size() <= 3 || end.size() <= 3 || contains(stop, first) || contains(stop, end)) continue;
                        grams.insert(l.substr(ws[a].at, ws[last].at + ws[last].len - ws[a].at));
                    }
                }
            }
            for (auto &g : grams) count[g]++;
        }
        // Most prompts must share it; prefer the longest; it must not name the opposite control too.
        std::wstring best;
        int best_count = 0;
        for (auto &kv : count) {
            int need = src.size() == 1 ? 1 : std::max(2, (int)(src.size() + 1) / 2);
            if (kv.second < need) continue;
            if (japanese && !std::any_of(kv.first.begin(), kv.first.end(), [](wchar_t c) { return cls(c) == KATA || cls(c) == KANJI; })) continue;
            bool sibling = false;
            if (w.sibling != CONTROL_COUNT)
                for (auto &l : sources[w.sibling]) if (covers(l, kv.first)) sibling = true;
            if (sibling) continue;
            // Most texts holding it must be this control's prompts (the French D-pad prompts disagree, and the
            // only word they share, "element", is in many other texts).
            int elsewhere = 0;
            for (auto &l2 : all_lower)
                if (covers(l2, kv.first) && ++elsewhere > 2 * kv.second) break;
            if (elsewhere > 2 * kv.second) continue;
            if (kv.second > best_count || (kv.second == best_count && kv.first.size() > best.size())) { best = kv.first; best_count = kv.second; }
        }
        // A single prompt ("Press White button ..."): the word for a button with the word next to it
        // ("touche blanche", "weisse Taste"), or in Japanese the shortest run holding it ("shiro botan").
        if (src.size() == 1) {
            best.clear();
            for (auto &kv : count) {
                bool has = false;
                for (auto &b : button_word) if (kv.first != b && kv.first.find(b) != std::wstring::npos) has = true;
                if (!has) continue;
                if (!japanese && std::count(kv.first.begin(), kv.first.end(), L' ') != 1) continue;
                if (best.empty() || kv.first.size() < best.size()) best = kv.first;
            }
        }
        if (best.empty()) continue;
        terms.push_back({best, w.c});
        // The short words right before it ("la", "den", "dem").
        if (!japanese)
            for (auto &l : src)
                for (size_t at = l.find(best); at != std::wstring::npos; at = l.find(best, at + 1)) {
                    if (at < 2 || l[at - 1] != ' ') continue;
                    size_t b = at - 1;
                    while (b && cls(l[b - 1]) == LATIN) b--;
                    std::wstring a = l.substr(b, at - 1 - b);
                    if (!a.empty() && a.size() <= 3 && !contains(stop, a)) articles.insert(a);
                }
    }
    std::sort(terms.begin(), terms.end(), [](const Term &a, const Term &b) { return a.words.size() > b.words.size(); });

    // 4. Thumbstick clicks: words near the name in every "Click the ... thumbstick" prompt and in no "Move/Use" one.
    {
        std::map<std::wstring, int> in_click, in_move;
        int n_click = 0;
        for (Control c : {LSTICK, RSTICK}) {
            std::wstring term;
            for (auto &t : terms) if (t.control == c) term = t.words;
            if (term.empty()) continue;
            for (size_t i = 0; i < sources[c].size(); i++) {
                const std::wstring &l = sources[c][i];
                size_t at = l.find(term);
                if (at == std::wstring::npos) continue;
                std::set<std::wstring> near;
                if (japanese) {
                    size_t f = at + term.size();
                    for (int k = 0; k < 3 && f < l.size(); k++) { size_t r = run(l, f); if (!r) break; near.insert(l.substr(f, r)); f += r; }
                } else {
                    size_t b = at;
                    for (int k = 0; k < 4; k++) {
                        while (b && l[b - 1] == ' ') b--;
                        if (!b || cls(l[b - 1]) != LATIN) break;
                        size_t e = b;
                        while (b && cls(l[b - 1]) == LATIN) b--;
                        near.insert(l.substr(b, e - b));
                    }
                }
                for (auto &w : near) (clicks[c][i] ? in_click : in_move)[w]++;
                if (clicks[c][i]) n_click++;
            }
        }
        for (auto &kv : in_click)
            if (kv.first.size() >= 4 && kv.second * 2 >= n_click && n_click >= 2 && !in_move.count(kv.first)) click_words.insert(kv.first);
    }

    // 5. The verbs "pull" (a trigger) and "click" (a thumbstick): the words right before the name in those prompts
    // ("ziehen Sie den rechten Schalter", "haz clic con el stick"), or in Japanese right after it ("migi toriga o hiite").
    {
        std::map<std::vector<std::wstring>, int> count;
        std::map<std::wstring, int> ja_count;
        for (Control c : {RT, LT, LSTICK, RSTICK}) {
            std::wstring term;
            for (auto &t : terms) if (t.control == c) term = t.words;
            if (term.empty()) continue;
            for (size_t i = 0; i < sources[c].size(); i++) {
                if ((c == LSTICK || c == RSTICK) ? !clicks[c][i] : !pulls[c][i]) continue;
                const std::wstring &l = sources[c][i];
                size_t at = l.find(term);
                if (at == std::wstring::npos) continue;
                if (japanese) {
                    size_t f = at + term.size(), h = run(l, f);
                    if (h && cls(l[f]) == HIRA) { size_t k = run(l, f + h); if (k && cls(l[f + h]) != HIRA) ja_count[l.substr(f, h + k)]++; }
                    continue;
                }
                std::vector<std::wstring> before;
                size_t b = at;
                while (before.size() < 4) {
                    while (b && l[b - 1] == ' ') b--;
                    if (!b || cls(l[b - 1]) != LATIN) break;
                    size_t e = b;
                    while (b && cls(l[b - 1]) == LATIN) b--;
                    before.insert(before.begin(), l.substr(b, e - b));
                }
                if (!before.empty() && articles.count(before.back())) before.pop_back();
                std::set<std::vector<std::wstring>> seen;
                for (size_t n = 1; n <= 3 && n <= before.size(); n++) seen.insert(std::vector<std::wstring>(before.end() - n, before.end()));
                for (auto &v : seen) count[v]++;
            }
        }
        for (auto &kv : count) {
            if (kv.second < 2) continue;
            if (!std::any_of(kv.first.begin(), kv.first.end(), [](const std::wstring &w) { return w.size() >= 4; })) continue;
            // not the press phrase itself ("et appuyez sur", "e premi" end in it)
            bool pressing = false;
            for (auto &p : press)
                if (p.size() <= kv.first.size() && std::equal(p.begin(), p.end(), kv.first.end() - p.size())) pressing = true;
            if (pressing) continue;
            // nor a word before a commoner group ("und" + "ziehen sie"); "haz" + "clic con" is as common, so it stays
            if (kv.first.size() > 1) {
                auto shorter = count.find(std::vector<std::wstring>(kv.first.begin() + 1, kv.first.end()));
                if (shorter != count.end() && shorter->second > kv.second &&
                    std::any_of(shorter->first.begin(), shorter->first.end(), [](const std::wstring &w) { return w.size() >= 4; })) continue;
            }
            verbs.push_back(kv.first);
        }
        std::sort(verbs.begin(), verbs.end(), [](const std::vector<std::wstring> &a, const std::vector<std::wstring> &b) { return a.size() > b.size(); });
        for (auto &kv : ja_count)
            if (kv.second >= 2 && kv.first != ja_press) ja_verbs.push_back(kv.first);
        if (press_main.empty()) verbs.clear();
        if (ja_press.empty()) ja_verbs.clear();
    }

    for (auto &kv : english)
        if (kv.second.find(L"new player's controller") != std::wstring::npos) keep_ids.insert(kv.first);
}

bool Lang::keep_as_is(const std::wstring &text) const
{
    auto it = ids.find(text);
    return it != ids.end() && keep_ids.count(it->second);
}

bool Lang::rewrite(std::wstring &text, const Labeler &label, std::vector<Control> *found) const
{
    return rewrite(text, label, false, found);
}

bool Lang::rewrite(std::wstring &text, const Labeler &label, bool press_verbs, std::vector<Control> *found) const
{
    if (text.empty()) return false;
    std::wstring l = lower(text);
    std::vector<std::pair<Control, std::wstring>> twin;
    bool twin_known = false;
    auto id = ids.find(text);
    if (id != ids.end() && english_) {
        auto e = english_->find(id->second);
        if (e != english_->end()) { twin = english_buttons(e->second); twin_known = true; }
        if (keep_ids.count(id->second)) return false;
    }
    struct Rep { size_t at, len; Control c; std::wstring following, pre, post; };
    std::vector<Rep> reps;
    auto taken = [&](size_t at, size_t len) {
        for (auto &r : reps) if (at < r.at + r.len && r.at < at + len) return true;
        return false;
    };
    // The named controls.
    for (auto &t : terms) {
        for (size_t at = l.find(t.words); at != std::wstring::npos; at = l.find(t.words, at + 1)) {
            size_t end = at + t.words.size();
            if (!japanese_ && ((at && word(l[at - 1])) || (end < l.size() && word(l[end])))) continue;
            if (taken(at, t.words.size())) continue;
            Control c = t.control;
            if (c == LSTICK || c == RSTICK) {
                bool click = false;
                if (japanese_) {
                    size_t f = end;
                    for (int k = 0; k < 3 && f < l.size(); k++) { size_t r = run(l, f); if (!r) break; if (click_words.count(l.substr(f, r))) click = true; f += r; }
                } else {
                    size_t b = at;
                    for (int k = 0; k < 4; k++) {
                        while (b && l[b - 1] == ' ') b--;
                        if (!b || cls(l[b - 1]) != LATIN) break;
                        size_t e = b;
                        while (b && cls(l[b - 1]) == LATIN) b--;
                        if (click_words.count(l.substr(b, e - b))) click = true;
                    }
                }
                if (click) c = c == LSTICK ? LCLICK : RCLICK;
            }
            size_t start = at;
            if (!japanese_ && at >= 2 && l[at - 1] == ' ') {   // "la gachette droite": the article goes too
                size_t b = at - 1;
                while (b && cls(l[b - 1]) == LATIN) b--;
                if ((!b || !word(l[b - 1])) && articles.count(l.substr(b, at - 1 - b))) start = b;
            }
            std::wstring pre, post;
            if (press_verbs && c != LSTICK && c != RSTICK && c != DPAD && c != WHITE && c != BLACK) {
                if (japanese_) {
                    // "migi toriga o hiite" -> "<key> o oshite": the press verb is osu, so the endings of hiku (-ku) and
                    // kurikku suru change with it; an ending not in this list keeps the game's verb.
                    static const struct { const wchar_t *from, *to; } endings[] = {
                        {L"\x3044\x3066", L"\x3057\x3066"}, {L"\x3044\x305F", L"\x3057\x305F"}, {L"\x304D", L"\x3057"}, {L"\x304F\x3068", L"\x3059\x3068"}, {L"\x304F", L"\x3059"},
                        {L"\x3057\x3066", L"\x3057\x3066"}, {L"\x3057\x307E\x3059", L"\x3057\x307E\x3059"}, {L"\x3059\x308B\x3068", L"\x3059\x3068"}, {L"\x3059\x308B", L"\x3059"}, {L"\x3057", L"\x3057"}};
                    if (ja_press == L"\x3092\x62BC")   /* o o(su) (press) */
                        for (auto &v : ja_verbs) {
                            if (l.compare(end, v.size(), v) != 0) continue;
                            for (auto &e : endings)
                                if (l.compare(end + v.size(), wcslen(e.from), e.from) == 0) {
                                    end += v.size() + wcslen(e.from);
                                    post = ja_press + e.to;
                                    break;
                                }
                            break;
                        }
                } else {
                    // the words right before ("ziehen sie", "haz clic con") become the press phrase
                    std::vector<std::pair<size_t, std::wstring>> before;
                    size_t b = start;
                    while (before.size() < 3) {
                        size_t s2 = b;
                        while (s2 && l[s2 - 1] == ' ') s2--;
                        if (s2 == b) break;
                        if (!s2 || cls(l[s2 - 1]) != LATIN) break;
                        size_t e2 = s2;
                        while (s2 && cls(l[s2 - 1]) == LATIN) s2--;
                        before.insert(before.begin(), {s2, l.substr(s2, e2 - s2)});
                        b = s2;
                    }
                    for (auto &v : verbs) {
                        if (v.size() > before.size()) continue;
                        bool same = true;
                        for (size_t k = 0; k < v.size(); k++) if (before[before.size() - v.size() + k].second != v[k]) same = false;
                        if (!same) continue;
                        start = before[before.size() - v.size()].first;
                        pre = press_text + L" ";   // "Ziehen Sie" -> "Drucken Sie", "ziehen Sie" -> "drucken Sie"
                        pre[0] = text[start] != l[start] ? upper(pre[0]) : low(pre[0]);
                        break;
                    }
                }
            }
            reps.push_back({start, end - start, c, std::wstring(), pre, post});
        }
    }
    // The lettered buttons and START.
    if (!(twin_known && twin.empty())) {
        size_t last_end = std::wstring::npos;
        std::vector<bool> used(twin.size(), false);
        for (size_t i = 0; i < text.size(); i++) {
            Control c;
            size_t n = button_token(text, i, &c);
            if (!n) continue;
            size_t end = i + n;
            bool yes = false;
            // the press phrase before it, in its clause ("Appuyez sur A", "e premi A", "drucken Sie A")
            {
                std::vector<std::wstring> before;
                size_t b = i;
                while (before.size() < 3) {
                    while (b && l[b - 1] == ' ') b--;
                    if (!b || cls(l[b - 1]) != LATIN) break;
                    size_t e = b;
                    while (b && cls(l[b - 1]) == LATIN) b--;
                    before.insert(before.begin(), l.substr(b, e - b));
                }
                for (auto &p : press) {
                    if (p.size() <= before.size() && std::equal(p.begin(), p.end(), before.end() - p.size())) yes = true;
                    // the verb of a two-word phrase a word or two earlier ("drucken dann A", "appuyez ensuite sur B")
                    if (p.size() == 2)
                        for (size_t k = before.size() >= 2 ? before.size() - 2 : 0; k < before.size(); k++)
                            if (before[k] == p[0]) yes = true;
                }
                // the word for a button right before it ("la touche B", "il pulsante B")
                if (!before.empty() && button_word.count(before.back())) yes = true;
            }
            // the word after it ("A pour", "A, um", "A botan", "A-Taste", "A drucken")
            size_t f = end;
            bool hyphen = false;
            while (f < l.size() && (l[f] == ' ' || l[f] == ',' || l[f] == '-')) { if (l[f] == '-') hyphen = true; f++; }
            size_t r = run(l, f);
            std::wstring next = r ? l.substr(f, r) : std::wstring();
            if (hyphen && !button_word.count(next)) continue;   // "X-Achse", "Y-ACHSE"
            if (!next.empty() && (after.count(next) || button_word.count(next))) yes = true;
            // the verb of the press phrase after it ("A drucken, um", "START drucken")
            for (auto &p : press) if (p.size() == 2 && next == p[0]) yes = true;
            // START in capitals is the button ("Weiter mit START."), unless the English twin has none
            if (c == START) yes = true;
            // three or more letters in a row are a button sequence ("X  X  B  Y  Y  X  A no jun ni")
            {
                int in_row = 0;
                size_t k = i;
                for (;;) {
                    Control c2;
                    size_t n2 = button_token(text, k, &c2);
                    if (!n2 || c2 == START) break;
                    in_row++;
                    k += n2;
                    size_t g = k;
                    while (g < text.size() && (text[g] == ' ' || text[g] == ',')) g++;
                    if (g == k) break;
                    k = g;
                }
                if (in_row >= 3) yes = true;
            }
            // one of a run of buttons ("X X B Y Y X A")
            if (last_end != std::wstring::npos) {
                bool gap = true;
                for (size_t k = last_end; k < i; k++) if (text[k] != ' ' && text[k] != ',') gap = false;
                if (gap) yes = true;
            }
            if (!yes) { i += n - 1; continue; }
            if (taken(i, n)) { i += n - 1; continue; }
            size_t len = n;
            // Japanese "A botan": the key name replaces "button" too ("Enter o oshite", not "Enter botan o oshite").
            if (japanese_ && !next.empty() && button_word.count(next) && f + r <= text.size()) len = f + r - i;
            std::wstring following;
            for (size_t k = 0; k < twin.size(); k++)
                if (!used[k] && twin[k].first == c) { used[k] = true; following = twin[k].second; break; }
            reps.push_back({i, len, c, following, std::wstring(), std::wstring()});
            last_end = i + n;
            i += n - 1;
        }
    }
    if (reps.empty()) return false;
    std::sort(reps.begin(), reps.end(), [](const Rep &a, const Rep &b) { return a.at < b.at; });
    std::wstring out;
    size_t from = 0;
    bool changed = false;
    for (auto &r : reps) {
        if (found) found->push_back(r.c);
        std::wstring v = label(r.c, r.following);
        out.append(text, from, r.at - from);
        if (v.empty()) out.append(text, r.at, r.len);
        else { out += r.pre + v + r.post; changed = true; }
        from = r.at + r.len;
    }
    out.append(text, from, std::wstring::npos);
    if (changed) text = out;
    return changed;
}

std::string Lang::summary() const
{
    std::string s = "press=";
    for (size_t i = 0; i < press.size(); i++) {
        if (i) s += "|";
        for (size_t k = 0; k < press[i].size(); k++) s += (k ? " " : "") + utf8(press[i][k]);
    }
    std::vector<std::wstring> v(after.begin(), after.end());
    std::sort(v.begin(), v.end());
    s += " after=";
    for (size_t i = 0; i < v.size(); i++) s += (i ? "|" : "") + utf8(v[i]);
    s += " button=";
    for (auto &w : button_word) s += utf8(w) + "|";
    s += " terms=";
    for (auto &t : terms) s += std::string(control_name(t.control)) + ":" + utf8(t.words) + "|";
    s += " articles=";
    for (auto &w : articles) s += utf8(w) + "|";
    s += " click=";
    for (auto &w : click_words) s += utf8(w) + "|";
    s += " verbs=";
    for (auto &v : verbs) { for (size_t k = 0; k < v.size(); k++) s += (k ? " " : "") + utf8(v[k]); s += "|"; }
    s += " ja=" + utf8(ja_press) + "<-";
    for (auto &v : ja_verbs) s += utf8(v) + "|";
    return s;
}

}  // namespace ma2prompt
