/* The relay replies and the Messages inbox (kit/source/game/src/pc_native_settings.cpp, pc_report_replies.h,
 * pc_messages.h): the report helper's reply lines (written from the relay's JSON) as reply_check_thread takes them in,
 * messages.txt as msg_load_locked reads it, each message's title/body/date as the inbox shows them in the running
 * language, the save, and the Changelog section reader. One input is both files: each reader skips the other's lines. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define MA2_UPDATE_NO_NETWORK
#include <windows.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cwchar>
#include "fuzz_common.h"
#include "pc_lang.h"
#include "pc_update_check.h"
#include "pc_report_replies.h"
#include "pc_messages.h"
#include "platform/atomic_file.h"   /* msg_save_locked writes messages.txt whole (atomic_file_write) */

extern "C" void xbox_set_language(unsigned long) {}
extern "C" BOOL xbox_translate_path(const char *, WCHAR *, DWORD) { return FALSE; }
/* pc_lang.cpp saves the language through pc_storage.c's batch writer; here a plain write to the same ini does */
extern "C" int ma2_pc_ini_put(const char *ini, const char *section, const char *key, const char *value)
{ return WritePrivateProfileStringA(section, key, value, ini) ? 1 : 0; }

static std::string g_input;
static std::wstring wtemp(const char *name)
{
    const char *d = getenv("FUZZ_TEMP");
    std::string p = std::string(d && *d ? d : ".") + "\\" + std::to_string(_getpid()) + name;
    return std::wstring(p.begin(), p.end());
}
static std::wstring msg_file() { return wtemp("_messages.txt"); }
static std::string msg_today() { return "2026-12-03"; }
/* MA2 Report.exe --replies --result "<file>": the helper writes its reply lines there; here they are the input */
static DWORD report_run(const std::wstring &args, DWORD, DWORD *exit_code)
{
    size_t a = args.find(L"--result \"");
    if (a == std::wstring::npos) return 0;
    a += 10;
    std::wstring path = args.substr(a, args.find(L'"', a) - a);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD w = 0; WriteFile(h, g_input.data(), (DWORD)g_input.size(), &w, nullptr); CloseHandle(h);
    *exit_code = 0;
    return 1;
}

#include "slice0.inc"

static void write_all(const std::wstring &path, const std::string &text)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) abort();
    DWORD w = 0; WriteFile(h, text.data(), (DWORD)text.size(), &w, nullptr); CloseHandle(h);
}

static int fuzz_one(const uint8_t *data, size_t size)
{
    static bool once;
    if (!once) {
        once = true;
        const char *d = getenv("FUZZ_TEMP");
        if (d && *d) SetEnvironmentVariableA("TEMP", d), SetEnvironmentVariableA("TMP", d);
    }
    static const char *const langs[] = {"en", "fr", "de", "it", "ja", "es"};
    _putenv_s("RECOMP_LANGUAGE", langs[size % 6]);
    ma2_lang_initialize(nullptr);
    g_input.assign((const char *)data, size);
    write_all(msg_file(), g_input);
    {
        ReplyLock l;
        msg_load_locked();
        for (auto &m : inbox) {
            std::string t = msg_title_shown(m), b = msg_body_shown(m), d = msg_date_shown(m.date);
            (void)t; (void)b; (void)d;
        }
    }
    reply_check_thread(nullptr);
    {
        ReplyLock l;
        msg_save_locked();
        msg_load_locked();
        for (auto &m : inbox) { std::string t = msg_title_shown(m); (void)t; }
    }
    /* the helper's lines on their own, with a short array */
    std::string z = g_input;
    Ma2Reply r[3]; int complete = 0;
    int n = ma2_reply_parse_result(z.c_str(), r, 3, &complete);
    for (int i = 0; i < n; i++) { char head[96]; ma2_reply_head(&r[i], head, sizeof head); }
    /* Changelog.txt sections and dates */
    std::vector<char> sec(8192), tiny(3);
    for (const char *v : {"1.2.3", "1.2.0", "1", ""}) {
        ma2_changelog_section(z.c_str(), v, sec.data(), sec.size());
        ma2_changelog_section(z.c_str(), v, tiny.data(), tiny.size());
    }
    char sd[16]; ma2_msg_short_date(z.c_str(), sd, sizeof sd); ma2_msg_parse_date(z.c_str());
    return 0;
}
