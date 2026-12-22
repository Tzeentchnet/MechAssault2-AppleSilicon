/* MA2 Report.exe (report-helper/report.c): everything it reads that it did not write itself. The first input byte picks
 * the reader, the rest is the data:
 *   0  the relay's answer to /v1/replies (run_replies: replies and inbox state lines, json_read_str, reply_line_text)
 *   1  the relay's answer to a report send (json_str id / message, json_true ok, clean_message, valid_id)
 *   2  report-conversations.txt, the reply store shared with the installer (store_load, store_save)
 *   3  recomp-install.json (ctx_init's public_version / kit_id, the summary's low_memory_build line)
 *   4  a .botrec the game wrote (botrec_scrub: block walk, unpack, scrub, repack, trim to the size limit)
 *   5  a game or installer log (redact: key lines, profile paths, user names, UNC hosts, URLs, credentials, e-mail)
 *   6  a crash or hang dump (scrub: the same values in 8- and 16-bit text)
 *   7  the game log's [CRASH] / [HANG] lines (line_of)
 * The network call is replaced by the input (status 200); the data folder is a scratch folder; the profile values
 * the privacy pass looks for are fixed made-up ones. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <limits.h>
#include <process.h>
#include "fuzz_common.h"

static const uint8_t *g_ans; static size_t g_ans_n;
static const char *fuzz_http_post(const wchar_t *endpoint, const wchar_t *headers, const void *body, size_t n, int *status, void *ans);
#define http_post fuzz_http_post
#include "slice0.inc"

static const char *fuzz_http_post(const wchar_t *endpoint, const wchar_t *headers, const void *body, size_t n, int *status, void *ans)
{
    (void)endpoint; (void)headers; (void)body; (void)n;
    Buf *a = (Buf *)ans;
    buf_add(a, g_ans, g_ans_n);          /* exactly what came in, NUL after it as the real reader leaves it */
    *status = 200;
    return "sent";
}

static void setup(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char *t = getenv("FUZZ_TEMP");
    swprintf(g.data, MAX_PATH, L"%hs\\report_%lu", t && *t ? t : ".", (unsigned long)_getpid());
    CreateDirectoryW(g.data, NULL);
    wcscpy(g.install, g.data);
    SetEnvironmentVariableW(L"MA2_REPORT_TODAY", L"2026-12-01");
#define FAKE_PROFILE L"C:\\" L"Users" L"\\Fuzzer Name"     /* a made-up profile folder */
    SetEnvironmentVariableW(L"LOCALAPPDATA", FAKE_PROFILE L"\\AppData\\Local");
    SetEnvironmentVariableW(L"APPDATA", FAKE_PROFILE L"\\AppData\\Roaming");
    SetEnvironmentVariableW(L"USERPROFILE", FAKE_PROFILE);
    SetEnvironmentVariableW(L"USERNAME", L"Fuzzer Name");
    SetEnvironmentVariableW(L"COMPUTERNAME", L"FUZZBOX");
    SetEnvironmentVariableW(L"USERDOMAIN", L"FUZZDOM");
    secrets_init();
    strcpy(g_relay, "https://relay.invalid");
}

static void write_store(const uint8_t *d, size_t n)
{
    wchar_t path[MAX_PATH]; store_file(path);
    if (!write_file(path, d, n)) abort();
}

static int fuzz_one(const uint8_t *data, size_t size)
{
    setup();
    if (!size) return 0;
    int mode = data[0] & 7;
    const uint8_t *d = data + 1; size_t n = size - 1;
    switch (mode) {
    case 0: {
        static const char store[] = "# store\nMA2-ABCDEF 2026-11-20 2026-11-25 " "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n"
                                    "MA2-BCDEFG 2026-11-21 2026-11-21 " "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210\n";
        write_store((const uint8_t *)store, sizeof store - 1);
        g_ans = d; g_ans_n = n;
        run_replies(L"");
        break;
    }
    case 1: {
        Buf ans = { 0 }; buf_add(&ans, d, n);
        char id[64] = "", msg[1024] = "", out[320];
        if (strchr(ans.p, '{')) { json_str(ans.p, "id", id, sizeof id); json_str(ans.p, "message", msg, sizeof msg); }
        clean_message(msg, out, sizeof out);
        if (strlen(out) >= sizeof out || strlen(id) >= sizeof id) abort();
        if (json_true(ans.p, "ok") && valid_id(id) && strlen(id) != 10) abort();
        buf_free(&ans);
        break;
    }
    case 2:
        write_store(d, n);
        store_load();
        for (int i = 0; i < g_nstore; i++) if (!valid_id(g_store[i].id) || !is_hex64(g_store[i].secret) || g_store[i].last < g_store[i].sent) abort();
        store_find("MA2-ABCDEF");
        store_save();
        store_load();
        break;
    case 3: {
        Buf j = { 0 }; buf_add(&j, d, n);
        char pv[32], kit[80];
        json_str(j.p, "public_version", pv, sizeof pv); json_str(j.p, "kit_id", kit, sizeof kit);
        const char *low = strstr(j.p, "\"low_memory_build\"");
        if (low) { const char *p = strstr(low, "\"one_codegen_thread\""); long cg = 0; if (p && (p = strchr(p, ':'))) cg = strtol(p + 1, NULL, 10); (void)cg; }
        buf_free(&j);
        break;
    }
    case 4: {
        size_t limit = n >= 2 ? (size_t)(d[0] | d[1] << 8) * 64 + 8 : 1u << 20;
        Buf in = { 0 }, out = { 0 }; buf_add(&in, n >= 2 ? d + 2 : d, n >= 2 ? n - 2 : n);
        char note[200];
        if (botrec_scrub(&in, &out, note, sizeof note, limit) && out.n > limit) abort();
        buf_free(&in); buf_free(&out);
        break;
    }
    case 5: {
        Buf b = { 0 }; buf_add(&b, d, n);
        redact(&b);
        buf_free(&b);
        break;
    }
    case 6: {
        unsigned char *c = (unsigned char *)malloc(n ? n : 1);
        memcpy(c, d, n);
        scrub(c, n);
        free(c);
        break;
    }
    case 7: {
        char out[256];
        line_of((const char *)d, n, "[CRASH]", out, sizeof out);
        line_of((const char *)d, n, "[HANG]", out, sizeof out);
        break;
    }
    }
    return 0;
}
