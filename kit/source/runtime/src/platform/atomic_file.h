/* atomic_file.h - write a host file so that a crash, a power cut or a full disk never leaves it half written.
 *
 * The pattern: write a temporary file in the same folder, flush it, then rename it over the file with
 * MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH). A reader sees the old file or the whole new one.
 * The flush matters: without it, a power cut just after the rename can leave the new name pointing at data that never
 * reached the disk (a zero-filled file). When the data cannot be written or flushed, the temporary file is deleted and
 * the old file is kept.
 *
 * Nothing that worked in place before is lost to the new steps (release review S1, N4):
 *   - atomic_file_write flushes through its own handle; atomic_file_commit reopens the temporary file to flush it,
 *     retried while a scanner, backup or sync tool holds it, and renames it unflushed if it still cannot (one log line);
 *   - a rename that is still refused after its retries (another program holds the file without delete sharing) falls
 *     back to writing the file in place, as before atomic writes (one log line); only when that fails too is the file
 *     reported as not written;
 *   - a read-only file is not retried: it fails at once, as an in-place write did.
 * A crash can leave <path>.<pid>.tmp; the next write of the same file removes those of processes that have ended.
 *
 * Header-only (static functions), Win32, wide paths. The guest's saves go through the Xbox file layer instead
 * (kernel_file.c, "Atomic saves"). Tests: tests/game/atomic_file_test.c.
 *
 * A test may define ATOMIC_FILE_FAULT(stage) before including this file to fail a stage:
 *   1 = the write of the data, 2 = the flush, 3 = the rename (every try), 4 = the reopen in atomic_file_commit
 *   (every try), 5 = the in-place fallback. */
#ifndef ATOMIC_FILE_H
#define ATOMIC_FILE_H

#include <windows.h>
#include <wchar.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef ATOMIC_FILE_FAULT
#define ATOMIC_FILE_FAULT(stage) 0
#endif

/* The temporary name used for `path`: <path>.<pid>.tmp. 0 when it does not fit. */
static int atomic_file_temp_name(const wchar_t *path, wchar_t *temp, size_t capacity)
{
    return _snwprintf_s(temp, capacity, _TRUNCATE, L"%s.%lu.tmp", path, GetCurrentProcessId()) > 0;
}

static const wchar_t *atomic_file_leaf(const wchar_t *path)
{
    const wchar_t *a = wcsrchr(path, L'\\'), *b = wcsrchr(path, L'/');
    if (b && (!a || b > a)) a = b;
    return a ? a + 1 : path;
}

static int atomic_file_busy(DWORD error)
{
    return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION;
}

/* Removes <path>.<pid>.tmp files left by processes that are no longer running (a crash or power cut mid-write;
 * release review N3). Another running game's temporary file is left alone. */
static void atomic_file_sweep(const wchar_t *path)
{
    wchar_t pattern[MAX_PATH + 16], found[MAX_PATH + 48];
    const wchar_t *leaf = atomic_file_leaf(path);
    size_t folder = (size_t)(leaf - path), name = wcslen(leaf);
    WIN32_FIND_DATAW e;
    HANDLE h;
    if (_snwprintf_s(pattern, MAX_PATH + 16, _TRUNCATE, L"%s.*.tmp", path) <= 0) return;
    h = FindFirstFileW(pattern, &e);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t *p = e.cFileName + name + 1;
        wchar_t *end = NULL;
        unsigned long pid;
        HANDLE process;
        if (wcslen(e.cFileName) <= name + 5 || _wcsnicmp(e.cFileName, leaf, name) || e.cFileName[name] != L'.') continue;
        pid = wcstoul(p, &end, 10);
        if (!pid || !end || _wcsicmp(end, L".tmp") || pid == GetCurrentProcessId()) continue;
        process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (process) {
            DWORD alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
            CloseHandle(process);
            if (alive) continue;                         /* another running program's write */
        } else if (GetLastError() == ERROR_ACCESS_DENIED) continue;   /* exists, not ours to judge */
        if (folder + wcslen(e.cFileName) + 1 >= MAX_PATH + 48) continue;
        memcpy(found, path, folder * sizeof(wchar_t));
        wcscpy_s(found + folder, MAX_PATH + 48 - folder, e.cFileName);
        DeleteFileW(found);
    } while (FindNextFileW(h, &e));
    FindClose(h);
}

/* Copies `temp` over `path` in place and flushes it (the write before atomic writes). 1 = done. */
static int atomic_file_in_place(const wchar_t *temp, const wchar_t *path)
{
    unsigned char buffer[16384];
    HANDLE in, out;
    DWORD got = 0, put = 0, error = 0;
    int ok = 1;
    if (ATOMIC_FILE_FAULT(5)) { SetLastError(ERROR_SHARING_VIOLATION); return 0; }
    in = CreateFileW(temp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                     FILE_ATTRIBUTE_NORMAL, NULL);
    if (in == INVALID_HANDLE_VALUE) return 0;
    out = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) { error = GetLastError(); CloseHandle(in); SetLastError(error); return 0; }
    for (;;) {
        if (!ReadFile(in, buffer, sizeof buffer, &got, NULL)) { ok = 0; break; }
        if (!got) break;
        if (!WriteFile(out, buffer, got, &put, NULL) || put != got) { ok = 0; break; }
    }
    if (!ok) error = GetLastError();
    ok = ok && SetEndOfFile(out) && FlushFileBuffers(out);
    if (!ok && !error) error = GetLastError();
    CloseHandle(out);
    CloseHandle(in);
    if (!ok) SetLastError(error ? error : ERROR_WRITE_FAULT);
    return ok;
}

/* Renames `temp` (already flushed when `flushed`) over `path`; falls back to an in-place write. Deletes `temp` either
 * way. 1 = `path` holds the new data; 0 = it was not written (GetLastError says why). */
static int atomic_file_put(const wchar_t *temp, const wchar_t *path, int flushed)
{
    DWORD error = 0, attributes;
    (void)flushed;
    for (int attempt = 0; attempt < 10; attempt++) {
        if (!ATOMIC_FILE_FAULT(3) && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return 1;
        error = ATOMIC_FILE_FAULT(3) ? ERROR_SHARING_VIOLATION : GetLastError();
        if (!atomic_file_busy(error)) break;
        attributes = GetFileAttributesW(path);
        if (error == ERROR_ACCESS_DENIED && attributes != INVALID_FILE_ATTRIBUTES &&
            (attributes & FILE_ATTRIBUTE_READONLY)) {
            DeleteFileW(temp);                           /* a read-only file: refused at once, as in place */
            SetLastError(error);
            return 0;
        }
        if (!ATOMIC_FILE_FAULT(3)) Sleep(20);            /* a scanner (AV, indexer, sync) holding it briefly */
    }
    if (atomic_file_busy(error) && atomic_file_in_place(temp, path)) {
        fprintf(stderr, "[FILE] %ls: could not be replaced (Windows error %lu); written in place\n",
                atomic_file_leaf(path), (unsigned long)error);
        DeleteFileW(temp);
        return 1;
    }
    if (atomic_file_busy(error) && GetLastError()) error = GetLastError();
    DeleteFileW(temp);
    SetLastError(error);
    return 0;
}

/* Flushes `temp` to the disk and puts it in place of `path`. Deletes `temp`. 1 = `path` is now the new file; 0 = `path`
 * is unchanged, or (only when the in-place fallback itself failed) not fully written (GetLastError says why). */
static int atomic_file_commit(const wchar_t *temp, const wchar_t *path)
{
    DWORD error = 0;
    int flushed = 0;
    HANDLE f = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 10 && f == INVALID_HANDLE_VALUE; attempt++) {
        f = ATOMIC_FILE_FAULT(4) ? INVALID_HANDLE_VALUE
                                 : CreateFileW(temp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f == INVALID_HANDLE_VALUE) {
            error = ATOMIC_FILE_FAULT(4) ? ERROR_SHARING_VIOLATION : GetLastError();
            if (!atomic_file_busy(error)) break;
            if (!ATOMIC_FILE_FAULT(4)) Sleep(20);
        }
    }
    if (f != INVALID_HANDLE_VALUE) {
        flushed = !ATOMIC_FILE_FAULT(2) && FlushFileBuffers(f);
        if (!flushed) error = ATOMIC_FILE_FAULT(2) ? ERROR_DISK_FULL : GetLastError();
        CloseHandle(f);
        if (!flushed) { DeleteFileW(temp); SetLastError(error); return 0; }   /* a disk error under the new data */
    } else if (GetFileAttributesW(temp) == INVALID_FILE_ATTRIBUTES) {
        SetLastError(error);                              /* nothing to put in place */
        return 0;
    } else {
        fprintf(stderr, "[FILE] %ls: could not be reopened to flush it (Windows error %lu); replaced without the flush\n",
                atomic_file_leaf(path), (unsigned long)error);
    }
    return atomic_file_put(temp, path, flushed);
}

/* Replaces `path` with `size` bytes of `data`. 1 = written; 0 = `path` is unchanged (GetLastError says why). */
static int atomic_file_write(const wchar_t *path, const void *data, size_t size)
{
    wchar_t temp[MAX_PATH + 32];
    const unsigned char *p = (const unsigned char *)data;
    DWORD error = 0;
    int ok = 1;
    HANDLE f;
    if (!atomic_file_temp_name(path, temp, sizeof temp / sizeof temp[0])) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return 0; }
    atomic_file_sweep(path);
    f = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    while (ok && size) {
        DWORD piece = size > (1u << 24) ? (1u << 24) : (DWORD)size, put = 0;
        if (ATOMIC_FILE_FAULT(1)) { ok = 0; error = ERROR_DISK_FULL; break; }
        ok = WriteFile(f, p, piece, &put, NULL) && put == piece;
        if (!ok) error = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
        p += piece; size -= piece;
    }
    if (ok) {                                             /* flush through this handle: no reopen needed */
        ok = !ATOMIC_FILE_FAULT(2) && FlushFileBuffers(f);
        if (!ok) error = ATOMIC_FILE_FAULT(2) ? ERROR_DISK_FULL : GetLastError();
    }
    CloseHandle(f);
    if (!ok) { DeleteFileW(temp); SetLastError(error); return 0; }
    return atomic_file_put(temp, path, 1);
}

/* Narrow paths in the A calls' code page (the code page the game's other narrow file calls use on this branch;
 * a UTF-8 build of host_path.h would use host_wide_of instead). 0 when it does not convert or fit. */
static int atomic_file_widen(const char *path, wchar_t *out, int capacity)
{
    return path && MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path, -1, out, capacity) > 0;
}

#endif
