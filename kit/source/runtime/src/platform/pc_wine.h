/* Wine / Proton: the facts the runtime needs about running there, and a short wait that behaves better there.
 * Windows never takes a Wine path: pc_wine() is 0 there (Windows' ntdll has no wine_get_version).
 *
 * pc_wine_nap(t): a sleep of t (100 ns units) for the places that wait on a high-resolution waitable timer
 * (frame pacer, GPU executor idle nap, kernel timer tick, OHCI tick, cinematic cap; the APU frame clock is left
 * alone, sound code is not changed here). Under Wine a waitable timer is a wineserver object: SetWaitableTimer
 * and the wait are two server round trips, and the server's main loop waits with epoll_wait, which takes whole
 * milliseconds and rounds every timeout up (server/fd.c get_next_timeout; Wine 11 uses epoll_pwait2 only when it
 * was built with it). So a 250 us nap becomes at least 1 ms. NtDelayExecution with a relative, non-alertable
 * timeout never goes to the server: it sleeps in this process with select() at microsecond granularity
 * (dlls/ntdll/unix/sync.c). That is what pc_wine_nap calls. It returns 1 when it slept (Wine only), else 0 and
 * the caller keeps its Windows path.
 * OFF by default: RECOMP_WINE_NAP=1 turns it on under Wine. It has no A/B on a real Steam Deck yet; when one
 * shows a gain, the default can flip.
 *
 * pc_wine_nice_hard(): the Linux RLIMIT_NICE hard limit of this process (read from Z:\proc\self\limits), or -1.
 * wineserver applies Windows thread priorities to Linux threads only when that limit is above 20 (or it runs as
 * root): server/thread.c apply_thread_priority. Otherwise SetThreadPriority succeeds and changes nothing. */
#ifndef PC_WINE_H
#define PC_WINE_H
#ifdef _WIN32
#include <windows.h>
#include <stdlib.h>
#include <string.h>

static __inline int pc_wine(void)
{
    static volatile LONG state = -1;
    LONG s = state;
    if (s < 0) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        s = nt && GetProcAddress(nt, "wine_get_version") ? 1 : 0;
        InterlockedExchange(&state, s);
    }
    return (int)s;
}

typedef LONG (NTAPI *pc_wine_delay_fn)(BOOLEAN, PLARGE_INTEGER);
static __inline pc_wine_delay_fn pc_wine_delay(void)
{
    static volatile LONG state = -1;
    static pc_wine_delay_fn delay;
    if (state < 0) {
        const char *e = getenv("RECOMP_WINE_NAP");
        pc_wine_delay_fn f = NULL;
        if (e && *e == '1' && pc_wine())   /* opt-in; Windows never gets here past pc_wine() */
            f = (pc_wine_delay_fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtDelayExecution");
        delay = f;
        InterlockedExchange(&state, f ? 1 : 0);
    }
    return state > 0 ? delay : NULL;
}

static __inline int pc_wine_nap(LONGLONG hundred_ns)
{
    pc_wine_delay_fn delay = pc_wine_delay();
    LARGE_INTEGER due;
    if (!delay) return 0;
    if (hundred_ns <= 0) return 1;
    due.QuadPart = -hundred_ns;
    delay(FALSE, &due);
    return 1;
}

static __inline int pc_wine_nice_hard(void)
{
    char text[4096], *line;
    DWORD got = 0;
    HANDLE f;
    if (!pc_wine()) return -1;
    f = CreateFileA("Z:\\proc\\self\\limits", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    if (!ReadFile(f, text, sizeof(text) - 1, &got, NULL)) got = 0;
    CloseHandle(f);
    text[got] = 0;
    line = strstr(text, "Max nice priority");
    if (!line) return -1;
    line += strlen("Max nice priority");
    {   /* "Max nice priority   <soft>   <hard>": the second number (or "unlimited") */
        char *end;
        long soft, hard;
        while (*line == ' ') line++;
        if (!strncmp(line, "unlimited", 9)) return 40;
        soft = strtol(line, &end, 10);
        if (end == line) return -1;
        (void)soft;
        line = end;
        while (*line == ' ') line++;
        if (!strncmp(line, "unlimited", 9)) return 40;
        hard = strtol(line, &end, 10);
        return end == line ? -1 : (int)hard;
    }
}
#else
static __inline int pc_wine(void) { return 0; }
static __inline int pc_wine_nap(long long hundred_ns) { (void)hundred_ns; return 0; }
static __inline int pc_wine_nice_hard(void) { return -1; }
#endif
#endif
