/* 1.2.4: the run's log is written by its own thread.
 *
 * Up to 1.2.3 stderr was unbuffered and every fprintf(stderr, ...) from any thread was a synchronous WriteFile
 * on the log file, under the CRT's stream lock. On 2026-12-04 the PC's C: drive stopped completing writes for
 * about 40 s; the GPU thread was inside such a write, the game thread waited for its fence, and no frame came for
 * 43 s (work/stall-124/RESULT.md). Now:
 *
 *   any thread --fprintf/WriteFile--> pipe (64 KB) --reader thread--> ring (1 MB) --writer thread--> the log
 *
 * The reader only copies bytes from the pipe into the ring, so the pipe is emptied however slow the disk is and
 * no thread that logs waits for the disk. When the ring is full, whole lines are dropped and counted; once there
 * is room again the ring gets "[LOG] dropped N lines (...)" in their place, so the file shows where the gap is.
 * The writer writes the ring to the real log (the file configure_logging opened, or the file or pipe the launcher
 * gave as stderr): the same bytes as before, CRLF included, since the pipe end has the CRT's text mode.
 *
 * Flushes: ma2_log_flush(ms) waits (bounded) until everything written so far is in the file; the crash filter and
 * every report-helper start call it, so the helper reads the full tail. At process exit (ExitProcess: every
 * thread but the exiting one is already gone) a TLS callback writes what is left itself.
 *
 * Fails safe to 1.2.3: RECOMP_LOG_SYNC=1, a console (RECOMP_CONSOLE=1), no stderr, or any start-up step failing
 * leaves stderr exactly as configure_logging set it (direct writes). After start-up (review 124d): if the reader
 * thread ends, stops taking what is in the pipe for about 3 s (the writer checks it once a second), or a log thread
 * crashes (the crash filter calls ma2_log_crash_prepare), the game goes back to direct writes at once
 * (log_fallback, one "[LOG] direct writes from here" line), so a full pipe never holds a thread for good. abort()
 * flushes first (SIGABRT handler); a fast-fail that skips it (a stack cookie or heap-corruption stop) can lose the
 * last lines still in the pipe or ring. */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <io.h>
#include <fcntl.h>

#define MA2_LOG_RING (1u << 20)        /* bytes; a power of two */
#define MA2_LOG_LINE 8192u             /* longest line kept whole (longer ones are cut in pieces) */
#define MA2_LOG_CHUNK (256u * 1024u)   /* largest single WriteFile */

static HANDLE g_log_sink;              /* the real log (a duplicate of stderr's handle before the switch) */
static HANDLE g_log_server;            /* the pipe's read end (overlapped) */
static HANDLE g_log_data;              /* reader -> writer: bytes in the ring (auto-reset) */
static volatile LONG g_log_on;         /* 1 once stderr goes through the pipe */
static char g_log_ring[MA2_LOG_RING];
static volatile LONG64 g_log_head;     /* bytes put in the ring (reader) */
static volatile LONG64 g_log_tail;     /* bytes written to the log (writer) */
static volatile LONG64 g_log_inflight; /* writer: end of the chunk inside WriteFile, 0 when idle */
static volatile LONG g_log_write_since;    /* tick the current WriteFile started (|1), 0 when idle */
static volatile LONG g_log_pending_since;  /* tick the ring last went from empty to not empty (|1), 0 when empty */
static volatile LONG g_log_dropped_pending, g_log_dropped_total, g_log_marks;
static volatile LONG g_log_reader_idle;    /* the reader's read is pending on an empty pipe */
static OVERLAPPED g_log_ov;
static char g_log_rbuf[65536];
static volatile LONG g_log_rlen, g_log_rdone;   /* bytes in g_log_rbuf (-1: a read into it is under way) / taken */
static OVERLAPPED g_log_rov;           /* that read (its Internal/InternalHigh say how many bytes it got) */
static char g_log_line[MA2_LOG_LINE];
static DWORD g_log_line_len;
static HANDLE g_log_threads[2];        /* reader, writer */
static DWORD g_log_tid[2];             /* their thread ids */
static char g_log_note[160];           /* why the writer thread is off (printed by the caller) */
static volatile LONG g_log_falling;    /* 1 once log_fallback started (once per run) */
static volatile LONG g_log_reader_beat;     /* the reader's loop count (the watchdog's sign of life) */
static volatile LONG64 g_log_inflight_pos;  /* writer: the file position before the write under way; -1 unknown */
static int g_log_sink_disk;            /* the sink is a disk file, so its position says how far a write got */
static char g_log_pbuf[65536];         /* pipe -> file without the reader (fallback, exit) */
static void log_fallback(const char *why);
/* Tests (tests/game/log_async_test.c) only: hold the writer, make start-up step N fail, make the reader leave its
 * loop as on a read error or stop taking bytes, pause the writer between recording a write and making it, or run a
 * function once on the reader or the writer thread (a crash filter on a log thread). */
volatile LONG g_ma2_log_test_hold;
int g_ma2_log_test_fail;
volatile LONG g_ma2_log_test_reader_stop, g_ma2_log_test_reader_stuck, g_ma2_log_test_write_pause;
void (*volatile g_ma2_log_test_on_reader)(void), (*volatile g_ma2_log_test_on_writer)(void);

static LONG log_tick(void) { return (LONG)(GetTickCount() | 1u); }

static void log_ring_put(const char *p, DWORD n)
{
    LONG64 head = g_log_head;
    DWORD off = (DWORD)(head & (MA2_LOG_RING - 1)), first = MA2_LOG_RING - off;
    if (first > n) first = n;
    memcpy(g_log_ring + off, p, first);
    if (n > first) memcpy(g_log_ring, p + first, n - first);
    if (head == g_log_tail) InterlockedExchange(&g_log_pending_since, log_tick());
    InterlockedExchange64(&g_log_head, head + n);
    SetEvent(g_log_data);
}

static int log_mark_text(char *out, size_t size, LONG lines)
{
    return snprintf(out, size, "[LOG] dropped %ld lines (the disk did not take the log fast enough)\r\n", (long)lines);
}

/* Each change the reader makes (bytes of g_log_rbuf into the open line g_log_line, a line into the ring or dropped)
 * is one step. Before it changes anything it records the state before and after the step and how to tell whether
 * the step's ring change happened; the exit drain uses the record when the reader ended inside a step, so no byte
 * is lost or written twice. (A line can arrive in pieces: a write into a full pipe goes in as room frees up.) */
typedef struct { int m, put; char mark[128]; } LogPlan;
static volatile LONG g_log_txn;   /* 1 while a step runs */
static struct {
    int kind;                 /* 0 open line only, 1 put in the ring, 2 dropped */
    LONG64 head, after;       /* ring head before / after the put */
    LONG mark, drops;         /* drop note bytes in the put; g_log_dropped_total before a drop */
    LONG done_before, done_after;
    DWORD line_before, line_after;
} g_log_step;

static void log_plan(LogPlan *pl, DWORD n)
{
    LONG64 room = (LONG64)MA2_LOG_RING - (g_log_head - g_log_tail);
    pl->m = g_log_dropped_pending ? log_mark_text(pl->mark, sizeof pl->mark, g_log_dropped_pending) : 0;
    pl->put = room >= (LONG64)pl->m + n;
}

static void log_step_begin(const LogPlan *pl, DWORD n, LONG done_after, DWORD line_after)
{
    g_log_step.kind = !pl ? 0 : pl->put ? 1 : 2;
    g_log_step.head = g_log_head;
    g_log_step.after = pl && pl->put ? g_log_head + pl->m + n : 0;
    g_log_step.mark = pl && pl->put ? pl->m : 0;
    g_log_step.drops = g_log_dropped_total;
    g_log_step.done_before = g_log_rdone; g_log_step.done_after = done_after;
    g_log_step.line_before = g_log_line_len; g_log_step.line_after = line_after;
    InterlockedExchange(&g_log_txn, 1);
}

static void log_step_end(LONG done_after, DWORD line_after)
{
    g_log_line_len = line_after;
    InterlockedExchange(&g_log_rdone, done_after);
    InterlockedExchange(&g_log_txn, 0);
}

/* One line (or a piece of an overlong one) into the ring, or dropped and counted when it does not fit. */
static void log_commit(const char *p, DWORD n, LONG done_after)
{
    LogPlan pl;
    if (!n) return;
    log_plan(&pl, n);
    log_step_begin(&pl, n, done_after, 0);
    if (pl.put) {
        if (pl.m) { log_ring_put(pl.mark, (DWORD)pl.m); InterlockedExchange(&g_log_dropped_pending, 0); InterlockedIncrement(&g_log_marks); }
        log_ring_put(p, n);
    } else {
        InterlockedIncrement(&g_log_dropped_total);
        InterlockedIncrement(&g_log_dropped_pending);
    }
    log_step_end(done_after, 0);
}

/* Bytes from the pipe: split at '\n' so only whole lines are kept or dropped. */
static void log_take(const char *p, DWORD n)
{
    while (n) {
        const char *nl = (const char *)memchr(p, '\n', n);
        DWORD seg = nl ? (DWORD)(nl - p) + 1 : n;
        if (!g_log_line_len && nl) log_commit(p, seg, g_log_rdone + (LONG)seg);
        else {
            DWORD room = MA2_LOG_LINE - g_log_line_len, c = seg < room ? seg : room;
            memcpy(g_log_line + g_log_line_len, p, c);   /* past the open line's end: the step record ignores it */
            if (c < seg || nl) log_commit(g_log_line, g_log_line_len + c, g_log_rdone + (LONG)c);
            else { log_step_begin(NULL, 0, g_log_rdone + (LONG)c, g_log_line_len + c); log_step_end(g_log_rdone + (LONG)c, g_log_line_len + c); }
            seg = c;
        }
        p += seg; n -= seg;
    }
}

/* The reader waits for data with a zero-byte read and then reads only what PeekNamedPipe says is there, so a read
 * never waits with bytes in it: at ExitProcess (the reader is gone) every byte is still in the ring, in
 * g_log_rbuf past g_log_rdone, or in the pipe, and the exit drain finds it. */
static DWORD WINAPI log_reader(LPVOID unused)
{
    DWORD err = 0;
    (void)unused;
    for (;;) {
        DWORD avail = 0, n = 0;
        InterlockedIncrement(&g_log_reader_beat);
        if (g_log_falling) return 0;   /* log_fallback on another thread takes over from here */
        if (g_ma2_log_test_on_reader) { void (*f)(void) = g_ma2_log_test_on_reader; g_ma2_log_test_on_reader = NULL; f(); continue; }
        if (g_ma2_log_test_reader_stop) { err = ERROR_BROKEN_PIPE; break; }
        while (g_ma2_log_test_reader_stuck && !g_log_falling) Sleep(5);
        if (!PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL)) { err = GetLastError(); break; }
        if (!avail) {
            /* the pipe is empty: a line without its '\n' yet goes in as it is, then wait for data */
            if (g_log_line_len) log_commit(g_log_line, g_log_line_len, g_log_rdone);
            ResetEvent(g_log_ov.hEvent);
            InterlockedExchange(&g_log_reader_idle, 1);
            if (!ReadFile(g_log_server, g_log_rbuf, 0, &n, &g_log_ov)) {
                if ((err = GetLastError()) != ERROR_IO_PENDING) break;
                if (!GetOverlappedResult(g_log_server, &g_log_ov, &n, TRUE)) { err = GetLastError(); break; }
            }
            InterlockedExchange(&g_log_reader_idle, 0);
            /* A zero-byte read that returns with nothing to read (seen nowhere yet; Wine may) must not spin. */
            if (PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL) && !avail) Sleep(4);
            continue;
        }
        if (avail > sizeof g_log_rbuf) avail = sizeof g_log_rbuf;
        ResetEvent(g_log_rov.hEvent);
        g_log_rov.Internal = (ULONG_PTR)STATUS_PENDING; g_log_rov.InternalHigh = 0;   /* not the last read's result */
        InterlockedExchange(&g_log_rlen, -1);
        if (!ReadFile(g_log_server, g_log_rbuf, avail, &n, &g_log_rov)) {   /* the bytes are there: completes at once */
            if ((err = GetLastError()) != ERROR_IO_PENDING) break;
            if (!GetOverlappedResult(g_log_server, &g_log_rov, &n, TRUE)) { err = GetLastError(); break; }
        }
        InterlockedExchange(&g_log_rdone, 0);
        InterlockedExchange(&g_log_rlen, (LONG)n);
        log_take(g_log_rbuf, n);
        InterlockedExchange(&g_log_rlen, 0);
    }
    InterlockedExchange(&g_log_reader_idle, 0);
    if (!g_log_falling) {   /* review 124d AL-1: nobody empties the pipe now, so back to direct writes */
        char why[96];
        snprintf(why, sizeof why, "the log reader stopped, error %lu", err);
        log_fallback(why);
    }
    return 0;
}

/* Review 124d AL-1: the writer wakes at least once a second and checks the reader. A reader that is gone, or that
 * has left bytes in the pipe with no sign of life for three checks in a row (about 3 s), means the pipe will fill and
 * every fprintf would then wait for good: back to direct writes. A writer inside a stalled disk write makes no
 * check, but the reader does not depend on it. */
static void log_watchdog(void)
{
    static DWORD last_check;
    static LONG last_beat;
    static int quiet;
    DWORD now = GetTickCount(), avail = 0, code = 0;
    if (!g_log_on || g_log_falling || now - last_check < 1000) return;
    last_check = now;
    if (g_log_threads[0] && GetExitCodeThread(g_log_threads[0], &code) && code != STILL_ACTIVE) {
        log_fallback("the log reader thread is gone");
        return;
    }
    if (!PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL) || !avail || g_log_reader_beat != last_beat) {
        last_beat = g_log_reader_beat; quiet = 0;
        return;
    }
    if (++quiet >= 3) log_fallback("the log reader stopped taking lines");
}

static DWORD WINAPI log_writer(LPVOID unused)
{
    (void)unused;
    for (;;) {
        LONG64 head, tail;
        DWORD off, n, wrote = 0;
        if (g_ma2_log_test_on_writer) { void (*f)(void) = g_ma2_log_test_on_writer; g_ma2_log_test_on_writer = NULL; f(); }
        log_watchdog();
        head = g_log_head; tail = g_log_tail;
        if (head == tail || g_ma2_log_test_hold) { WaitForSingleObject(g_log_data, g_ma2_log_test_hold ? 5 : 1000); continue; }
        off = (DWORD)(tail & (MA2_LOG_RING - 1));
        n = MA2_LOG_RING - off;
        if ((LONG64)n > head - tail) n = (DWORD)(head - tail);
        if (n > MA2_LOG_CHUNK) n = MA2_LOG_CHUNK;
        {   /* review 124d AL-4: where the file was before this write, so a drain can tell how far it got */
            LARGE_INTEGER zero, pos;
            zero.QuadPart = 0;
            InterlockedExchange64(&g_log_inflight_pos, g_log_sink_disk && SetFilePointerEx(g_log_sink, zero, &pos, FILE_CURRENT) ? pos.QuadPart : -1);
        }
        InterlockedExchange64(&g_log_inflight, tail + n);
        InterlockedExchange(&g_log_write_since, log_tick());
        while (g_ma2_log_test_write_pause) Sleep(1);
        if (!WriteFile(g_log_sink, g_log_ring + off, n, &wrote, NULL) || !wrote) wrote = n;   /* a failed write loses its bytes, as before */
        if (tail + wrote == g_log_head) InterlockedExchange(&g_log_pending_since, 0);
        InterlockedExchange64(&g_log_tail, tail + wrote);
        if (g_log_tail != g_log_head && !g_log_pending_since) InterlockedExchange(&g_log_pending_since, log_tick());
        InterlockedExchange(&g_log_write_since, 0);
        InterlockedExchange64(&g_log_inflight, 0);
    }
}

/* 1 = everything written to stderr before the call is in the log. */
static int log_drained(void)
{
    /* the reader is waiting on an empty pipe (its zero-byte read has not completed) and has put every byte in the ring */
    DWORD avail = 1;
    if (!g_log_reader_idle || HasOverlappedIoCompleted(&g_log_ov)) return 0;
    if (!PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL) || avail) return 0;
    return g_log_head == g_log_tail && !g_log_inflight;
}

int ma2_log_flush(DWORD max_ms)
{
    DWORD t0 = GetTickCount();
    for (;;) {
        if (!g_log_on || log_drained()) return 1;   /* off (or back to direct writes meanwhile): nothing waits */
        if (GetTickCount() - t0 >= max_ms) return 0;
        Sleep(2);
    }
}

/* The handle that reaches this run's log file: the writer's when the thread is on, else stderr's own. */
HANDLE ma2_log_file_handle(void)
{
    return g_log_on ? g_log_sink : (HANDLE)_get_osfhandle(_fileno(stderr));
}

int ma2_log_async_on(void) { return g_log_on != 0; }

/* Lines for the [HANG] report: what the log writer is doing, so a disk stall names itself. */
int ma2_log_hang_lines(char *out, int cap)
{
    DWORD now = GetTickCount();
    LONG since = g_log_write_since, pending = g_log_pending_since;
    LONG64 waiting = g_log_head - g_log_tail;
    int n;
    if (!g_log_on) return snprintf(out, cap, "[HANG] log writer: off, direct writes (%s)\n", g_log_note[0] ? g_log_note : "not started");
    if (since) n = snprintf(out, cap, "[HANG] log writer: inside one write for %lu ms; %lld bytes waiting, the oldest for %lu ms; %ld lines dropped so far\n",
                            (unsigned long)(now - (DWORD)since), (long long)waiting, pending ? (unsigned long)(now - (DWORD)pending) : 0ul, (long)g_log_dropped_total);
    else n = snprintf(out, cap, "[HANG] log writer: idle; %lld bytes waiting; %ld lines dropped so far\n", (long long)waiting, (long)g_log_dropped_total);
    if (since && now - (DWORD)since >= 5000 && n > 0 && n < cap)
        n += snprintf(out + n, cap - n, "[HANG] the log disk has not completed a write for %lu s: the PC's storage is stalled, not the game\n",
                      (unsigned long)((now - (DWORD)since) / 1000));
    return n;
}

/* Where the ring's written part ends. A write that was under way (the writer is gone or is this thread) counts as far
 * as it reached the file (review 124d AL-4: it may have ended before its WriteFile began). For a pipe sink there is no
 * position to ask, so its chunk is written again: a repeat is better than a gap. */
static LONG64 log_ring_written(void)
{
    LONG64 tail = g_log_tail, end = g_log_inflight, pos = g_log_inflight_pos;
    LARGE_INTEGER zero, cur;
    if (!end || end <= tail) return tail;
    zero.QuadPart = 0;
    if (!g_log_sink_disk || pos < 0 || !SetFilePointerEx(g_log_sink, zero, &cur, FILE_CURRENT) || cur.QuadPart <= pos) return tail;
    return cur.QuadPart - pos >= end - tail ? end : tail + (cur.QuadPart - pos);
}

/* The ring from where the writer got to, straight to the file (the writer is gone or is this thread). */
static void log_ring_rest(void)
{
    LONG64 tail = log_ring_written(), head = g_log_head;
    DWORD wrote;
    while (head > tail) {
        DWORD off = (DWORD)(tail & (MA2_LOG_RING - 1)), n = MA2_LOG_RING - off;
        if ((LONG64)n > head - tail) n = (DWORD)(head - tail);
        if (!WriteFile(g_log_sink, g_log_ring + off, n, &wrote, NULL) || !wrote) break;
        tail += wrote;
    }
    InterlockedExchange64(&g_log_tail, tail);
    InterlockedExchange64(&g_log_inflight, 0);
}

/* What the reader held when it stopped (it is gone or is this thread), straight to the file: the drop note, the open
 * line, the rest of its last read. */
static void log_reader_rest(void)
{
    LONG64 head = g_log_head;
    LONG rdone = g_log_rdone, dropped = g_log_dropped_pending;
    DWORD line_len = g_log_line_len, wrote;
    if (g_log_txn) {   /* the reader ended inside a step (see log_step_begin): before or after it, by what changed */
        int landed = g_log_step.kind == 1 ? head == g_log_step.after :
                     g_log_step.kind == 2 ? g_log_dropped_total != g_log_step.drops : g_log_rdone == g_log_step.done_after;
        rdone = landed ? g_log_step.done_after : g_log_step.done_before;
        line_len = landed ? g_log_step.line_after : g_log_step.line_before;
        if (g_log_step.mark && head >= g_log_step.head + g_log_step.mark) dropped = 0;   /* its drop note is in the ring */
        InterlockedExchange(&g_log_txn, 0);
    }
    if (dropped) {
        char mark[128];
        int m = log_mark_text(mark, sizeof mark, dropped);
        WriteFile(g_log_sink, mark, (DWORD)m, &wrote, NULL);
        g_log_dropped_pending = 0;
    }
    if (line_len) WriteFile(g_log_sink, g_log_line, line_len, &wrote, NULL);
    g_log_line_len = 0;
    if (g_log_rlen < 0) {   /* the reader stopped right after a read: its bytes are in g_log_rbuf */
        if (g_log_rov.Internal == 0 && g_log_rov.InternalHigh && g_log_rov.InternalHigh <= sizeof g_log_rbuf)
            WriteFile(g_log_sink, g_log_rbuf, (DWORD)g_log_rov.InternalHigh, &wrote, NULL);
    } else if (g_log_rlen > rdone)   /* the reader stopped part-way through a read */
        WriteFile(g_log_sink, g_log_rbuf + rdone, (DWORD)(g_log_rlen - rdone), &wrote, NULL);
    g_log_rlen = 0;
}

/* What is in the pipe now, straight to the file (no reader). A read never waits past 500 ms. */
static void log_pipe_rest(HANDLE ev)
{
    OVERLAPPED ov;
    DWORD avail = 0, n = 0, wrote;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = ev;
    while (ev && PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL) && avail) {
        ResetEvent(ev);
        if (!ReadFile(g_log_server, g_log_pbuf, avail < sizeof g_log_pbuf ? avail : sizeof g_log_pbuf, &n, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            if (WaitForSingleObject(ev, 500) != WAIT_OBJECT_0) {
                CancelIoEx(g_log_server, &ov); GetOverlappedResult(g_log_server, &ov, &n, TRUE); break;
            }
            if (!GetOverlappedResult(g_log_server, &ov, &n, FALSE)) break;
        }
        if (!n || !WriteFile(g_log_sink, g_log_pbuf, n, &wrote, NULL)) break;
    }
}

/* Holds stderr's stream lock for log_fallback while it switches (an fprintf in progress finishes first; later ones
 * wait and then go straight to the file). On its own thread so the switch can give up waiting for it. */
static HANDLE g_log_lock_held, g_log_lock_free;
static DWORD WINAPI log_lock_thread(LPVOID unused)
{
    (void)unused;
    _lock_file(stderr);
    SetEvent(g_log_lock_held);
    WaitForSingleObject(g_log_lock_free, INFINITE);
    _unlock_file(stderr);
    return 0;
}

/* Review 124d AL-1/AL-2: back to direct writes (1.2.3) while the game runs, once per run. Called when the reader ends
 * or stops taking lines, or from the crash filter on a log thread. In order: the reader is stopped (its read is
 * cancelled; it returns when it sees g_log_falling); the writer gets 3 s to finish the ring, or the ring is written
 * here when the writer is gone or is this thread; the reader's leftovers follow when it is stopped; then the pipe is
 * kept emptied into the file until stderr's stream lock is held (bounded), so a line written meanwhile is neither lost
 * nor waits; the pipe is disconnected (a write blocked on it fails instead of waiting for good), stderr is pointed at
 * the log file again, and one [LOG] line says why. Raw WriteFile lines that race the switch can be lost. */
static void log_fallback(const char *why)
{
    DWORD self = GetCurrentThreadId(), t0, code = 0;
    int on_reader, on_writer, reader_stopped, writer_gone, fd = -1, locked = 0, moved = 0;
    HANDLE ev, lock_thread = NULL, dup = NULL, old;
    if (!g_log_on || InterlockedCompareExchange(&g_log_falling, 1, 0)) return;
    on_reader = self == g_log_tid[0];
    on_writer = self == g_log_tid[1];
    reader_stopped = on_reader;
    for (t0 = GetTickCount(); !reader_stopped && GetTickCount() - t0 < 1000; ) {   /* its read ends; it sees g_log_falling */
        CancelIoEx(g_log_server, NULL);
        reader_stopped = WaitForSingleObject(g_log_threads[0], 20) == WAIT_OBJECT_0;
    }
    writer_gone = on_writer || (GetExitCodeThread(g_log_threads[1], &code) && code != STILL_ACTIVE);
    if (!writer_gone)
        for (t0 = GetTickCount(); (g_log_head != g_log_tail || g_log_inflight) && GetTickCount() - t0 < 3000; ) Sleep(2);
    if (writer_gone) log_ring_rest();
    if (reader_stopped) log_reader_rest();
    ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_log_lock_held = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_log_lock_free = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_log_lock_held && g_log_lock_free) lock_thread = CreateThread(NULL, 64 * 1024, log_lock_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    for (t0 = GetTickCount(); ; ) {
        log_pipe_rest(ev);
        if (!lock_thread) break;
        if (WaitForSingleObject(g_log_lock_held, 1) == WAIT_OBJECT_0) { locked = 1; break; }
        if (GetTickCount() - t0 >= 3000) break;
    }
    log_pipe_rest(ev);
    DisconnectNamedPipe(g_log_server);
    old = (HANDLE)_get_osfhandle(_fileno(stderr));
    if (DuplicateHandle(GetCurrentProcess(), g_log_sink, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
        fd = _open_osfhandle((intptr_t)dup, _O_WRONLY | _O_TEXT);
    else dup = NULL;
    if (fd >= 0 && _dup2(fd, _fileno(stderr)) == 0) {
        moved = 1;
        if (GetStdHandle(STD_ERROR_HANDLE) == old) SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
    }
    if (fd >= 0) _close(fd); else if (dup) CloseHandle(dup);
    snprintf(g_log_note, sizeof g_log_note, "%s", why);
    InterlockedExchange(&g_log_on, 0);
    {   /* while stderr is still held: no line of another thread is split by it */
        char line[256];
        DWORD wrote;
        int n = snprintf(line, sizeof line, "[LOG] direct writes from here (%s)%s\r\n", why, moved ? "" : "; stderr could not be moved back, its lines are lost");
        if (n > 0) WriteFile(g_log_sink, line, (DWORD)(n < (int)sizeof line ? n : (int)sizeof line - 1), &wrote, NULL);
    }
    if (lock_thread) {
        SetEvent(g_log_lock_free);
        if (locked) WaitForSingleObject(lock_thread, 2000);
        CloseHandle(lock_thread);   /* when it never got the lock it takes and drops it later; its events stay open */
    }
    if (ev) CloseHandle(ev);
}

/* Review 124d AL-2: the crash filter calls this before its first line. On a log thread, the thread that would carry
 * the [CRASH] line to the file is the one that crashed: go back to direct writes first. */
void ma2_log_crash_prepare(void)
{
    DWORD self = GetCurrentThreadId();
    if (g_log_on && (self == g_log_tid[0] || self == g_log_tid[1])) log_fallback("a log thread crashed");
}

/* After a flush that gave up: the writer has written all the reader took, yet the pipe still holds bytes, so the
 * reader is what stopped (not the disk): back to direct writes, so the lines that follow reach the file. */
void ma2_log_rescue(void)
{
    DWORD avail = 0;
    LONG beat = g_log_reader_beat;
    if (!g_log_on || g_log_head != g_log_tail || g_log_inflight) return;
    Sleep(100);
    if (g_log_reader_beat == beat && g_log_head == g_log_tail && PeekNamedPipe(g_log_server, NULL, 0, NULL, &avail, NULL) && avail)
        log_fallback("the log reader stopped taking lines");
}

/* Process exit: ExitProcess has ended every other thread, so write what is left here, in order: the ring
 * (from where the write in progress got to), the drop note, the open line, the rest of the reader's last read,
 * then the pipe. */
static void log_exit_drain(void)
{
    HANDLE ev;
    if (!g_log_on || g_log_falling) return;
    g_log_on = 0;
    /* ExitProcess has told the other threads to end, but one may still be running for a moment: wait until both log
     * threads are gone (bounded: a writer inside a stalled disk write cannot end before the write does). */
    WaitForMultipleObjects(2, g_log_threads, TRUE, 2000);
    log_ring_rest();
    log_reader_rest();
    ev = CreateEventW(NULL, TRUE, FALSE, NULL);   /* what the reader never got to: a line written just before ExitProcess */
    log_pipe_rest(ev);
    if (ev) CloseHandle(ev);
}

/* Review 124d AL-3: abort() (the scenario code's out-of-memory stops) raises SIGABRT before it ends the process with
 * no atexit and no TLS callback: the lines before it reach the file first, as they did with direct writes. */
static void (__cdecl *g_log_prev_abrt)(int);
static void __cdecl log_sigabrt(int sig)
{
    ma2_log_flush(2000);
    if (g_log_prev_abrt && g_log_prev_abrt != SIG_DFL && g_log_prev_abrt != SIG_IGN && g_log_prev_abrt != SIG_ERR) g_log_prev_abrt(sig);
}

static void NTAPI log_tls_callback(PVOID module, DWORD reason, PVOID reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_DETACH) log_exit_drain();
}
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:ma2_log_tls_entry")
#pragma const_seg(".CRT$XLM")
#ifdef __cplusplus
extern "C"
#endif
const PIMAGE_TLS_CALLBACK ma2_log_tls_entry = log_tls_callback;
#pragma const_seg()

static void log_atexit(void) { ma2_log_flush(5000); }

static int log_fail(int step) { return g_ma2_log_test_fail == step; }

/* Call once, at the end of configure_logging (stderr already points where it should). Returns 1 when the thread
 * writes the log; 0 = direct writes, as up to 1.2.3 (ma2_log_start_note() says why when it is not the default). */
int ma2_log_async_start(void)
{
    HANDLE cur = (HANDLE)_get_osfhandle(_fileno(stderr)), client = INVALID_HANDLE_VALUE, th[2] = {0};
    const char *sync = getenv("RECOMP_LOG_SYNC");
    wchar_t name[96];
    DWORD type;
    int fd = -1, i;
    g_log_note[0] = 0;
    if (sync && *sync && *sync != '0') { snprintf(g_log_note, sizeof g_log_note, "RECOMP_LOG_SYNC is set"); return 0; }
    if (cur == INVALID_HANDLE_VALUE || !cur) { snprintf(g_log_note, sizeof g_log_note, "no stderr"); return 0; }
    type = GetFileType(cur);
    if (type != FILE_TYPE_DISK && type != FILE_TYPE_PIPE) { snprintf(g_log_note, sizeof g_log_note, "stderr is a console or device"); return 0; }
    if (log_fail(1) || !DuplicateHandle(GetCurrentProcess(), cur, GetCurrentProcess(), &g_log_sink, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        g_log_sink = NULL; snprintf(g_log_note, sizeof g_log_note, "could not copy the stderr handle (error %lu)", GetLastError()); return 0;
    }
    _snwprintf(name, sizeof name / sizeof *name - 1, L"\\\\.\\pipe\\ma2-log-%lu-%lu-%p", GetCurrentProcessId(), GetTickCount(), (void *)&name);
    name[sizeof name / sizeof *name - 1] = 0;
    g_log_server = log_fail(2) ? INVALID_HANDLE_VALUE :
        CreateNamedPipeW(name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 0, 65536, 0, NULL);
    if (g_log_server != INVALID_HANDLE_VALUE)
        client = CreateFileW(name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    g_log_data = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_log_ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_log_rov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (g_log_server == INVALID_HANDLE_VALUE || client == INVALID_HANDLE_VALUE || !g_log_data || !g_log_ov.hEvent || !g_log_rov.hEvent) {
        snprintf(g_log_note, sizeof g_log_note, "could not make the log pipe (error %lu)", GetLastError());
        goto undo;
    }
    g_log_sink_disk = GetFileType(g_log_sink) == FILE_TYPE_DISK;
    th[0] = log_fail(3) ? NULL : CreateThread(NULL, 64 * 1024, log_reader, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_log_tid[0]);
    th[1] = th[0] && !log_fail(4) ? CreateThread(NULL, 64 * 1024, log_writer, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_log_tid[1]) : NULL;
    if (!th[0] || !th[1]) {
        snprintf(g_log_note, sizeof g_log_note, "the log threads could not start (error %lu)", GetLastError());
        /* a reader without its writer stays blocked on the pipe and touches nothing: harmless */
        goto undo;
    }
    SetThreadPriority(th[0], THREAD_PRIORITY_ABOVE_NORMAL);
    fd = log_fail(5) ? -1 : _open_osfhandle((intptr_t)client, _O_WRONLY | _O_TEXT);
    if (fd < 0) { snprintf(g_log_note, sizeof g_log_note, "could not open the log pipe as stderr"); goto undo; }
    client = INVALID_HANDLE_VALUE;   /* fd owns it now */
    fflush(stderr);
    g_log_threads[0] = th[0]; g_log_threads[1] = th[1];   /* kept open: the exit drain and the fallback wait for them */
    g_log_on = 1;                    /* before the switch: a line written right after it is drained at exit */
    if (_dup2(fd, _fileno(stderr)) != 0) {
        g_log_on = 0;
        g_log_threads[0] = g_log_threads[1] = NULL;
        _close(fd);
        snprintf(g_log_note, sizeof g_log_note, "could not point stderr at the log pipe");
        goto undo_threads;
    }
    _close(fd);
    /* Code that writes to GetStdHandle(STD_ERROR_HANDLE) (bot debug lines) reached the log only when the launcher
     * gave stderr; that handle was just closed by _dup2, so point it at the pipe. Otherwise leave it alone. */
    if (GetStdHandle(STD_ERROR_HANDLE) == cur) SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
    atexit(log_atexit);
    g_log_prev_abrt = signal(SIGABRT, log_sigabrt);
    return 1;
undo:
    if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
undo_threads:
    /* threads that started stay blocked on events nobody sets; the handles they wait on stay open */
    for (i = 0; i < 2; i++) if (th[i]) CloseHandle(th[i]);
    if (!th[0]) {
        if (g_log_server != INVALID_HANDLE_VALUE && g_log_server) CloseHandle(g_log_server);
        if (g_log_data) CloseHandle(g_log_data);
        if (g_log_ov.hEvent) CloseHandle(g_log_ov.hEvent);
        if (g_log_rov.hEvent) CloseHandle(g_log_rov.hEvent);
        g_log_server = NULL; g_log_data = NULL; g_log_ov.hEvent = NULL; g_log_rov.hEvent = NULL;
    }
    if (g_log_sink) CloseHandle(g_log_sink);
    g_log_sink = NULL;
    return 0;
}

/* Why the writer thread is off, or "" when it is on or off by default (a console). */
const char *ma2_log_start_note(void) { return g_log_note; }
