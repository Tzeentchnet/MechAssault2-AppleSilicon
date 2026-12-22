/* Host primitives the 1.2.7 runtime added on POSIX: two-step INIT_ONCE, SRW try-locks, and
 * reads at an offset through one descriptor from two threads. */
#include "kernel/kernel.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static atomic_int initialised, initialisers, early;

static DWORD WINAPI once_thread(LPVOID unused)
{
    BOOL pending;
    (void)unused;
    if (!InitOnceBeginInitialize(&once, 0, &pending, NULL)) return 1;
    if (pending) {
        atomic_fetch_add(&initialisers, 1);
        Sleep(30);
        atomic_store(&initialised, 1);
        InitOnceComplete(&once, 0, NULL);
    } else if (!atomic_load(&initialised)) {
        atomic_fetch_add(&early, 1);
    }
    return 0;
}

static SRWLOCK srw = SRWLOCK_INIT;
static DWORD WINAPI try_thread(LPVOID out)
{
    int *got = out;
    got[0] = TryAcquireSRWLockShared(&srw);
    if (got[0]) ReleaseSRWLockShared(&srw);
    got[1] = TryAcquireSRWLockExclusive(&srw);
    if (got[1]) ReleaseSRWLockExclusive(&srw);
    return 0;
}
static int try_from_other_thread(int got[2])
{
    HANDLE t = CreateThread(NULL, 0, try_thread, got, 0, NULL);
    if (!t) return 0;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    return 1;
}

enum { BLOCK = 4096, BLOCKS = 64, ROUNDS = 20000 };
struct reader { HANDLE file; unsigned seed; int bad; };
static DWORD WINAPI read_thread(LPVOID param)
{
    struct reader *r = param;
    unsigned char buffer[BLOCK];
    for (int i = 0; i < ROUNDS; ++i) {
        XBOX_IO_STATUS_BLOCK ios;
        LARGE_INTEGER offset;
        unsigned block = (r->seed = r->seed * 1103515245u + 12345u) / 65536u % BLOCKS;
        offset.QuadPart = (LONGLONG)block * BLOCK;
        memset(&ios, 0, sizeof(ios));
        if (xbox_NtReadFile(r->file, NULL, NULL, NULL, &ios, buffer, BLOCK, &offset) != 0 ||
            ios.Information != BLOCK || buffer[0] != block || buffer[BLOCK - 1] != block)
            r->bad++;
    }
    return 0;
}

int main(void)
{
    HANDLE threads[8];
    for (int i = 0; i < 8; ++i) CHECK((threads[i] = CreateThread(NULL, 0, once_thread, NULL, 0, NULL)) != NULL);
    for (int i = 0; i < 8; ++i) {
        CHECK(WaitForSingleObject(threads[i], INFINITE) == WAIT_OBJECT_0);
        CloseHandle(threads[i]);
    }
    CHECK(atomic_load(&initialisers) == 1 && atomic_load(&early) == 0);

    INIT_ONCE retry = INIT_ONCE_STATIC_INIT;
    BOOL pending = FALSE;
    CHECK(InitOnceBeginInitialize(&retry, 0, &pending, NULL) && pending);
    CHECK(InitOnceComplete(&retry, INIT_ONCE_INIT_FAILED, NULL));
    CHECK(InitOnceBeginInitialize(&retry, 0, &pending, NULL) && pending);
    CHECK(InitOnceComplete(&retry, 0, NULL));
    CHECK(InitOnceBeginInitialize(&retry, 0, &pending, NULL) && !pending);
    CHECK(!InitOnceComplete(&retry, 0, NULL));

    int got[2];
    CHECK(try_from_other_thread(got) && got[0] && got[1]);
    AcquireSRWLockShared(&srw);
    CHECK(try_from_other_thread(got) && got[0] && !got[1]);
    ReleaseSRWLockShared(&srw);
    AcquireSRWLockExclusive(&srw);
    CHECK(try_from_other_thread(got) && !got[0] && !got[1]);
    ReleaseSRWLockExclusive(&srw);

    char path[] = "/tmp/ma2-host-primitives-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    unlink(path);
    for (int i = 0; i < BLOCKS; ++i) {
        unsigned char block[BLOCK];
        memset(block, i, sizeof(block));
        CHECK(write(fd, block, sizeof(block)) == (ssize_t)sizeof(block));
    }
    HANDLE file = w32_open_handle(fd, "test"), copy = NULL;
    CHECK(file && DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
    struct reader readers[2] = {{file, 1, 0}, {copy, 2, 0}};
    for (int i = 0; i < 2; ++i) CHECK((threads[i] = CreateThread(NULL, 0, read_thread, &readers[i], 0, NULL)) != NULL);
    for (int i = 0; i < 2; ++i) {
        CHECK(WaitForSingleObject(threads[i], INFINITE) == WAIT_OBJECT_0);
        CloseHandle(threads[i]);
    }
    CHECK(readers[0].bad == 0 && readers[1].bad == 0);

    /* A read at an offset leaves the position after it, as a synchronous file object does. */
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER offset;
    unsigned char buffer[BLOCK];
    offset.QuadPart = 5 * BLOCK;
    CHECK(xbox_NtReadFile(file, NULL, NULL, NULL, &ios, buffer, BLOCK, &offset) == 0 && buffer[0] == 5);
    CHECK(xbox_NtReadFile(file, NULL, NULL, NULL, &ios, buffer, BLOCK, NULL) == 0 && buffer[0] == 6);
    CloseHandle(copy);
    CHECK(xbox_file_close(file));
    puts("Two-step INIT_ONCE, SRW try-locks and concurrent offset reads passed");
    return 0;
}
