/*
 * kernel_file.c - Xbox File I/O
 *
 * Implements the Nt*File kernel functions. All Xbox device paths are
 * translated through kernel_path.c before use.
 *
 * The Xbox kernel uses NT-style file I/O with ANSI strings in
 * OBJECT_ATTRIBUTES (unlike Windows NT, which uses Unicode).
 *
 * Two backends:
 *   _WIN32  -> Win32 CreateFileW / ReadFile / FindFirstFileW ...
 *   POSIX   -> open / read / write / stat / opendir ...
 * The Xbox semantics (disposition mapping, IO_STATUS_BLOCK, info classes)
 * are identical on both; only the host syscalls differ.
 */

#define _GNU_SOURCE   /* FNM_CASEFOLD */
#include "kernel.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
/* Log privacy (kernel_thunks.c): a path for a log line, with the player's profile folders written as
 * %LOCALAPPDATA% / %APPDATA% / %USERPROFILE% (players post logs publicly). */
const char *xbox_log_path(const char *path, char *out, size_t size);
const char *xbox_log_pathw(const wchar_t *path, char *out, size_t size);
void xbox_log_redact(char *text, size_t size);

#if !defined(_WIN32)
#include "../platform/guest_stop.h"
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <fnmatch.h>
#endif

/* Get the ANSI path from OBJECT_ATTRIBUTES (platform-independent). */
static const char* get_xbox_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    if (!ObjectAttributes || !ObjectAttributes->ObjectName ||
        !ObjectAttributes->ObjectName->Buffer)
        return NULL;
    return ObjectAttributes->ObjectName->Buffer;
}

#if defined(_WIN32)
/* B4.2 (T1-1): a translated host path inside the save tree. kernel_path.c maps U:/T: (and
 * their Partition1 UDATA/TDATA device forms) to <save_dir>\UserData and <save_dir>\TitleData. */
static int file_is_save_path(const WCHAR* p)
{
    for (; p && *p; p++)
        if (*p == L'\\' && (_wcsnicmp(p, L"\\UserData\\", 10) == 0 ||
                            _wcsnicmp(p, L"\\TitleData\\", 11) == 0))
            return 1;
    return 0;
}
#endif

/* Xbox volume geometry.
 *
 * FATX uses 16 KB clusters: 512-byte sectors, 32 sectors per cluster. That is
 * not cosmetic. A title's CRT startup asks for FileFsSizeInformation and
 * multiplies SectorsPerAllocationUnit by BytesPerSector, then *requires* the
 * product to equal the cluster size it was built for. Half-Life 2 checks for
 * 0x4000 and returns STATUS_DEVICE_NOT_READY (0xC000014F) otherwise, which
 * aborts CRT init before main ever runs -- the process then exits cleanly,
 * which reads as a title that did nothing rather than one that failed.
 *
 * Reporting the host's PC-typical 4 KB cluster (512 x 8) fails that check. */
#define XBOX_BYTES_PER_SECTOR       512u
#define XBOX_SECTORS_PER_CLUSTER    32u      /* 512 * 32 = 16384 */

/* ======================================================================== */
/* Shared by both backends. kernel_bridge.c calls xbox_LastFileError()
 * unconditionally, so defining it only under _WIN32 leaves every POSIX link
 * with an undefined symbol -- invisible until something links an executable,
 * because a static archive never resolves its own references.
 *
 * The POSIX backend does not populate this yet, so it reads 0 there; that is a
 * missing detail rather than a missing symbol, and it is visible here. */
uint32_t g_xbox_last_file_error;

uint32_t xbox_LastFileError(void)
{
    return g_xbox_last_file_error;
}

#ifndef STATUS_INFO_LENGTH_MISMATCH
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)
#endif

/* Bytes NtQueryInformationFile / NtQueryVolumeInformationFile write for a
 * class, 0 for one they do not fill. The output is the guest's buffer of
 * Length bytes: a shorter one fails the call, as on the console, instead of
 * being written past. */
static ULONG xbox_query_file_info_size(XBOX_FILE_INFORMATION_CLASS c)
{
    switch (c) {
        case XboxFileBasicInformation:       return sizeof(XBOX_FILE_BASIC_INFORMATION);
        case XboxFileStandardInformation:    return sizeof(XBOX_FILE_STANDARD_INFORMATION);
        case XboxFilePositionInformation:    return sizeof(XBOX_FILE_POSITION_INFORMATION);
        case XboxFileNetworkOpenInformation: return sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
        default:                             return 0;
    }
}

static ULONG xbox_query_fs_info_size(XBOX_FS_INFORMATION_CLASS c)
{
    return c == XboxFileFsSizeInformation ? sizeof(XBOX_FILE_FS_SIZE_INFORMATION) : 0;
}

#if defined(_WIN32)
/* ====================  Win32 backend  =================================== */
/* ======================================================================== */
extern void xbox_overlay_read_path(WCHAR *,DWORD);

static NTSTATUS file_complete(PXBOX_IO_STATUS_BLOCK io, NTSTATUS status)
{
    if (io) { io->Status=status; io->Information=0; }
    return status;
}

static NTSTATUS file_error(PXBOX_IO_STATUS_BLOCK io, DWORD error)
{
    NTSTATUS status;
    g_xbox_last_file_error=error;
    switch (error) {
        case ERROR_ACCESS_DENIED: status=STATUS_ACCESS_DENIED; break;
        case ERROR_INVALID_HANDLE: status=STATUS_INVALID_HANDLE; break;
        case ERROR_INVALID_PARAMETER: status=STATUS_INVALID_PARAMETER; break;
        case ERROR_FILE_NOT_FOUND: status=STATUS_OBJECT_NAME_NOT_FOUND; break;
        case ERROR_PATH_NOT_FOUND: status=STATUS_OBJECT_PATH_NOT_FOUND; break;
        case ERROR_DIRECTORY: status=STATUS_NOT_A_DIRECTORY; break;
        case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: status=STATUS_OBJECT_NAME_COLLISION; break;
        case ERROR_SHARING_VIOLATION: status=STATUS_SHARING_VIOLATION; break;
        case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: status=STATUS_DISK_FULL; break;
        case ERROR_NOT_SUPPORTED: case ERROR_INVALID_FUNCTION: status=STATUS_NOT_SUPPORTED; break;
        default: status=STATUS_UNSUCCESSFUL; break;
    }
    return file_complete(io,status);
}

/* Unbuffered host I/O on volumes with large sectors (1.2.2).
 *
 * The title opens its streaming wave banks and its cache copies with
 * FILE_NO_INTERMEDIATE_BUFFERING and reads them in Xbox-sized pieces: a
 * 2048-byte bank header, 18432-byte packets. Passed straight to the host, the
 * flag makes Windows require every offset and length to be a multiple of the
 * HOST volume's logical sector size. With 512-byte sectors that always holds.
 * On a volume with larger sectors (4 KB native drives, some RAID or virtual
 * disks) the 2048-byte header read fails with ERROR_INVALID_PARAMETER, XACT's
 * completion check (sub_000BE690 -> GetOverlappedResult) sees the error and
 * the title shows the dirty-disc screen after the intro, on every launch.
 *
 * For the host the flag is only a caching hint; the bytes are the same. So:
 *   1. an unbuffered open on a volume whose logical sector is larger than the
 *      Xbox's 512 bytes is opened cached instead;
 *   2. a read or write that still fails with ERROR_INVALID_PARAMETER is
 *      retried once through a cached reopen of the same file (a write only
 *      when the title's share mode lets a second handle write).
 * Volumes with 512-byte sectors open and read exactly as before.
 *
 * RECOMP_HOST_SECTOR_FIX=0 turns both off, =2 keeps only step 2 (tests).
 * RECOMP_TEST_HOST_SECTOR=N (tests): act as if the volume had N-byte sectors:
 * an unbuffered read or write whose offset or length is not a multiple of N
 * fails with ERROR_INVALID_PARAMETER, as Windows does on such a volume. */
static int host_sector_fix_mode(void)
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("RECOMP_HOST_SECTOR_FIX"); mode = e && *e ? atoi(e) : 1; }
    return mode;
}

static DWORD test_host_sector(void)
{
    static LONG sector = -1;
    if (sector < 0) { const char *e = getenv("RECOMP_TEST_HOST_SECTOR"); sector = e && *e ? atol(e) : 0; if (sector < 0) sector = 0; }
    return (DWORD)sector;
}

/* The volume's logical sector size, 0 when unknown (treated as before). */
static DWORD host_volume_sector(HANDLE h)
{
    FILE_STORAGE_INFO si;
    if (test_host_sector()) return test_host_sector();
    if (GetFileInformationByHandleEx(h, FileStorageInfo, &si, sizeof(si)))
        return si.LogicalBytesPerSector;
    return 0;
}

/* Handles still open unbuffered, kept only for RECOMP_TEST_HOST_SECTOR. */
#define UNBUF_TEST_MAX 64
static PVOID volatile g_unbuf_test[UNBUF_TEST_MAX];
static void unbuf_test_note(HANDLE h)
{
    for (int i = 0; i < UNBUF_TEST_MAX; i++)
        if (!InterlockedCompareExchangePointer(&g_unbuf_test[i], h, NULL)) return;
}
static void unbuf_test_forget(HANDLE h)
{
    for (int i = 0; i < UNBUF_TEST_MAX; i++)
        InterlockedCompareExchangePointer(&g_unbuf_test[i], NULL, h);
}
/* 1 = this read/write would fail on a volume with test_host_sector() sectors. */
static int unbuf_test_misaligned(HANDLE h, ULONG length, PLARGE_INTEGER offset)
{
    DWORD n = test_host_sector();
    LARGE_INTEGER pos;
    int found = 0;
    if (!n) return 0;
    for (int i = 0; i < UNBUF_TEST_MAX && !found; i++) found = g_unbuf_test[i] == h;
    if (!found) return 0;
    if (offset && offset->QuadPart >= 0) pos = *offset;
    else { LARGE_INTEGER zero = {0}; if (!SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) return 0; }
    return (pos.QuadPart % n) != 0 || (length % n) != 0;
}

/* Step 2: one read or write through a cached reopen of the same file, at the
 * same offset (or the handle's own file position, which is then advanced). */
static BOOL file_cached_io(HANDLE h, int write, PVOID buffer, ULONG length,
                           PLARGE_INTEGER offset, DWORD *done)
{
    LARGE_INTEGER pos;
    OVERLAPPED ov;
    BOOL ok;
    DWORD error;
    int sequential = !(offset && offset->QuadPart >= 0);
    HANDLE cached = ReOpenFile(h, write ? GENERIC_WRITE : GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    *done = 0;
    if (cached == INVALID_HANDLE_VALUE) return FALSE;
    if (sequential) {
        LARGE_INTEGER zero = {0};
        if (!SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) { error = GetLastError(); CloseHandle(cached); SetLastError(error); return FALSE; }
    } else pos = *offset;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = pos.LowPart;
    ov.OffsetHigh = (DWORD)pos.HighPart;
    ok = write ? WriteFile(cached, buffer, length, done, &ov)
               : ReadFile(cached, buffer, length, done, &ov);
    error = GetLastError();
    if (sequential && (ok || error == ERROR_HANDLE_EOF)) {
        LARGE_INTEGER next;
        next.QuadPart = pos.QuadPart + *done;
        SetFilePointerEx(h, next, NULL, FILE_BEGIN);
    }
    CloseHandle(cached);
    SetLastError(error);
    return ok;
}

static void file_cached_io_log(int write, DWORD error, ULONG length, PLARGE_INTEGER offset, BOOL ok)
{
    static LONG logged;
    if (InterlockedIncrement(&logged) > 8) return;
    fprintf(stderr, "[FILE] unbuffered %s failed (err=%lu len=%u at %lld): cached retry %s\n",
            write ? "write" : "read", (unsigned long)error, (unsigned)length,
            offset && offset->QuadPart >= 0 ? (long long)offset->QuadPart : -1LL,
            ok ? "ok" : "failed too");
}

/* Step 1, after an unbuffered open succeeded: on a volume whose logical sector
 * is larger than 512 bytes, swap the handle for a cached one on the same file.
 * Tries ReOpenFile first (no window where the file is closed), then a plain
 * open of the now existing file; if neither works the unbuffered handle is
 * kept, as before. Returns the handle to use (INVALID_HANDLE_VALUE only when
 * the file could not be opened again at all; *open_error then says why). */
static HANDLE file_unbuffered_open_check(HANDLE h, const WCHAR *path, DWORD access, DWORD share,
                                         DWORD flags_and_attrs, DWORD *open_error)
{
    static LONG first_logged;
    static volatile LONG large_logged;
    DWORD sector = host_volume_sector(h);
    HANDLE cached;
    if (!InterlockedExchange(&first_logged, 1))
        fprintf(stderr, "[FILE] unbuffered open: host volume sector %lu bytes%s\n", (unsigned long)sector,
                sector > XBOX_BYTES_PER_SECTOR && host_sector_fix_mode() == 1 ? " (opened cached)" : "");
    if (sector <= XBOX_BYTES_PER_SECTOR || host_sector_fix_mode() != 1) {
        if (test_host_sector()) unbuf_test_note(h);
        return h;
    }
    if (InterlockedCompareExchange(&large_logged, (LONG)sector, 0) == 0)
        fprintf(stderr, "[FILE] host volume has %lu-byte sectors: files the title opens unbuffered are opened cached\n",
                (unsigned long)sector);
    cached = ReOpenFile(h, access, share, 0);
    if (cached != INVALID_HANDLE_VALUE) { CloseHandle(h); return cached; }
    CloseHandle(h);
    cached = CreateFileW(path, access, share, NULL, OPEN_EXISTING, flags_and_attrs & ~FILE_FLAG_NO_BUFFERING, NULL);
    if (cached != INVALID_HANDLE_VALUE) return cached;
    cached = CreateFileW(path, access, share, NULL, OPEN_EXISTING, flags_and_attrs, NULL);   /* as before */
    if (cached == INVALID_HANDLE_VALUE) *open_error = GetLastError();
    else if (test_host_sector()) unbuf_test_note(cached);
    return cached;
}

/* Convert Xbox create disposition to Win32 */
static DWORD xbox_disposition_to_win32(ULONG Disposition)
{
    switch (Disposition) {
        case XBOX_FILE_SUPERSEDE:    return CREATE_ALWAYS;
        case XBOX_FILE_OPEN:         return OPEN_EXISTING;
        case XBOX_FILE_CREATE:       return CREATE_NEW;
        case XBOX_FILE_OPEN_IF:      return OPEN_ALWAYS;
        case XBOX_FILE_OVERWRITE:    return TRUNCATE_EXISTING;
        case XBOX_FILE_OVERWRITE_IF: return CREATE_ALWAYS;
        default:                     return OPEN_EXISTING;
    }
}

/* Convert Xbox access mask to Win32 */
static DWORD xbox_access_to_win32(ACCESS_MASK Access)
{
    DWORD result = 0;
    if (Access & XBOX_GENERIC_READ)           result |= GENERIC_READ;
    if (Access & XBOX_GENERIC_WRITE)          result |= GENERIC_WRITE;
    if (Access & XBOX_GENERIC_ALL)            result |= GENERIC_ALL;
    if (Access & XBOX_FILE_READ_DATA)         result |= FILE_READ_DATA;
    if (Access & XBOX_FILE_WRITE_DATA)        result |= FILE_WRITE_DATA;
    if (Access & XBOX_FILE_APPEND_DATA)       result |= FILE_APPEND_DATA;
    if (Access & XBOX_FILE_READ_ATTRIBUTES)   result |= FILE_READ_ATTRIBUTES;
    if (Access & XBOX_FILE_WRITE_ATTRIBUTES)  result |= FILE_WRITE_ATTRIBUTES;
    if (Access & XBOX_SYNCHRONIZE)            result |= SYNCHRONIZE;
    if (Access & XBOX_DELETE)                  result |= DELETE;
    if (result == 0 || result == SYNCHRONIZE)
        result |= GENERIC_READ;
    return result;
}

/* Convert Xbox share access to Win32 */
static DWORD xbox_share_to_win32(ULONG Share)
{
    DWORD result = 0;
    if (Share & 0x01) result |= FILE_SHARE_READ;
    if (Share & 0x02) result |= FILE_SHARE_WRITE;
    if (Share & 0x04) result |= FILE_SHARE_DELETE;
    return result;
}

/* Translate an Xbox OBJECT_ATTRIBUTES path to a Win32 wide path */
static BOOL translate_obj_path(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
                               WCHAR* win_path, DWORD buf_size)
{
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path)
        return FALSE;
    if (ObjectAttributes->RootDirectory && xbox_path[0] != '\\' &&
        !(xbox_path[0] && xbox_path[1] == ':')) {
        /* XDeleteSaveGame opens each child relative to its save directory. */
        DWORD used = GetFinalPathNameByHandleW(ObjectAttributes->RootDirectory,
            win_path, buf_size, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (!used || used >= buf_size || used + 1 >= buf_size) return FALSE;
        if (win_path[used - 1] != L'\\') win_path[used++] = L'\\';
        int count = MultiByteToWideChar(CP_ACP, 0, xbox_path, -1,
            win_path + used, (int)(buf_size - used));
        return count != 0;
    }
    return xbox_translate_path(xbox_path, win_path, buf_size);
}

/* ---- Atomic saves (task/atomic-writes) -----------------------------------------------------
 *
 * The title writes its saves in place: MAProfileManager_SaveProfile (0x00167B25) opens
 * U:\<profile>\MASave.sav with OPEN_ALWAYS and writes the 308 bytes over the old ones;
 * CopyFileExA (0x002BD76E) truncates U:\<profile>\MASaveGame.wdf and copies the 3 MB checkpoint
 * into it in 64 KB pieces; GlobalSettings.dat is rewritten the same way. A crash, a power cut or a
 * full disk part-way through left a short or mixed file, and the title then treats the profile or
 * the checkpoint as damaged (it deletes a checkpoint that fails its signature).
 *
 * So every open WITH WRITE ACCESS of a file under <save>\UserData\ or <save>\TitleData\ is given a
 * shadow: a temporary file in the same folder (<name>.<pid>-<n>.ma2tmp). The title's handle is a handle
 * to the shadow. An OPEN or OPEN_IF of an existing file copies it first, so reads and partial
 * writes through the handle see exactly what they would have seen in place. When the last handle
 * of the shadow closes, the shadow is flushed and renamed over the save with
 * MoveFileEx(REPLACE_EXISTING | WRITE_THROUGH): the save on disk is the old one or the whole new
 * one, never a mix.
 *
 *   - Another open of the same save while the shadow is open (a read-back, a second writer) opens
 *     the shadow, so the title sees its own writes as on the console.
 *   - A write, end-of-file or allocation that fails (a full disk) marks the shadow failed: at close
 *     it is dropped and the previous save stays. The title still gets the error, as before. One failed
 *     write marks it for good, even if the title retried the write and the retry worked (MA2 does not
 *     retry; a title that did would keep its previous save instead of the new one).
 *   - The flush goes through the title's own last handle before it closes, so no reopen is needed (a
 *     scanner holding the closed shadow cannot block it). When that handle cannot flush (no write
 *     access), the shadow is reopened, retried while something holds it; if it still cannot be
 *     reopened, the replace goes ahead unflushed (better than losing the save), with one log line.
 *     A save that cannot be put in place at all is reported as NOT saved.
 *   - A handle opened with write access that never changed anything leaves the save untouched.
 *   - Whenever a shadow cannot be made (no slot, the copy fails, a path too long), the file is
 *     opened in place exactly as before. Nothing here can make an open fail that worked before.
 *   - A crash leaves only a *.ma2tmp, which xbox_file_shadow_sweep removes at the next start.
 *
 * Profiles (MASave.sav, MAScns.sav) and GlobalSettings.dat also keep a good copy (<name>.ma2bak,
 * the last whole save). Their size is fixed and stored in the file, so a short or zeroed file is
 * detectable here (the signature is the title's job): when the title opens one for reading and it is
 * damaged (a disk error, or a file torn by a build without this), the good copy is put back, with one
 * log line.
 *
 * RECOMP_SAVE_ATOMIC=0 turns all of this off (saves written in place, as before). */
#define SHADOW_MAX      16
#define SHADOW_HANDLES  16
#define SHADOW_SUFFIX   L".ma2tmp"
#define SAVE_BAK_SUFFIX L".ma2bak"
#define SHADOW_REOPEN_TRIES 10
/* Test hooks (tests/game/save_atomic_test.c): the flush through the title's handle, the reopen, the save check's read. */
#ifndef SAVE_READ
#define SAVE_READ(h, buffer, size, got) ReadFile((h), (buffer), (size), (got), NULL)
#endif
#ifndef SHADOW_HANDLE_FLUSH
#define SHADOW_HANDLE_FLUSH(h) FlushFileBuffers(h)
#endif
#ifndef SHADOW_BEFORE_FINISH
#define SHADOW_BEFORE_FINISH(temp) ((void)0)
#endif
#ifndef SHADOW_REOPEN
#define SHADOW_REOPEN(path) CreateFileW((path), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, \
                                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL)
#endif
#define SHADOW_WRITE_ACCESS (XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA | XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL)

typedef struct {
    int      used;            /* slot taken */
    int      open;            /* 1 while handles are open; 0 while it is being committed */
    WCHAR    target[MAX_PATH];
    WCHAR    temp[MAX_PATH];
    HANDLE   handles[SHADOW_HANDLES];
    int      handle_count;
    int      modified;        /* something changed: commit at close */
    int      failed;          /* a write failed: drop at close, keep the old save */
    int      delete_on_close; /* the title deleted the file through a handle */
    int      detached;        /* renamed by the title: nothing left to commit */
    DWORD    error;
    DWORD    share;           /* Win32 share mode of the first open */
    FILETIME creation;        /* the old save's creation time, kept across the replace */
    int      have_creation;
    int      flushed;         /* flushed through the title's last handle before it closed */
    LARGE_INTEGER size;       /* the shadow's size, read through that handle */
} SaveShadow;

static SaveShadow s_shadow[SHADOW_MAX];
static SRWLOCK s_shadow_lock = SRWLOCK_INIT;
static volatile LONG s_shadow_count;      /* slots in use: no lookups on the I/O paths while 0 */
static volatile LONG s_shadow_sequence;

static int save_atomic_enabled(void)
{
    static int mode = -1;
    if (mode < 0) { const char *e = getenv("RECOMP_SAVE_ATOMIC"); mode = e && *e ? atoi(e) != 0 : 1; }
    return mode;
}

static const WCHAR *path_body(const WCHAR *p)          /* without a \\?\ prefix */
{
    return p && !wcsncmp(p, L"\\\\?\\", 4) ? p + 4 : p;
}

static const WCHAR *path_leaf(const WCHAR *p)
{
    const WCHAR *slash = p ? wcsrchr(p, L'\\') : NULL;
    return slash ? slash + 1 : p;
}

/* 1 = a file under <save>\UserData\ or <save>\TitleData\ (not Cache\: the title's disc caches and its
 * session checkpoint there are rebuilt, and are written while other handles stream them). */
static int shadow_in_scope(const WCHAR *path)
{
    const WCHAR *root = xbox_save_root(), *p = path_body(path);
    size_t n;
    if (!root || !*root || !p) return 0;
    root = path_body(root);
    n = wcslen(root);
    if (_wcsnicmp(p, root, n) || p[n] != L'\\') return 0;
    p += n + 1;
    return !_wcsnicmp(p, L"UserData\\", 9) || !_wcsnicmp(p, L"TitleData\\", 10);
}

static int same_path(const WCHAR *a, const WCHAR *b)
{
    return !_wcsicmp(path_body(a), path_body(b));
}

/* Saves whose damage is detectable without the title's keys: 1 = a profile (MASave.sav, or
 * MAScns.sav in custom scenarios), 2 = GlobalSettings.dat. */
static int save_kind(const WCHAR *path)
{
    const WCHAR *name = path_leaf(path);
    if (!name) return 0;
    if (!_wcsicmp(name, L"MASave.sav") || !_wcsicmp(name, L"MAScns.sav")) return 1;
    if (!_wcsicmp(name, L"GlobalSettings.dat")) return 2;
    return 0;
}

/* 1 = whole (the size and the size and version fields the title checks), 0 = damaged,
 * -1 = absent or unreadable. MASave.sav: 0x134 bytes, size at +0, profile version 6 at +0x18.
 * GlobalSettings.dat: 0x48 bytes, size at +0x14, version 0x108 at +0x18. */
static int save_file_whole(const WCHAR *path, int kind, DWORD *size_out)
{
    unsigned char b[0x134];
    DWORD want = kind == 1 ? 0x134u : 0x48u, got = 0, size_field, version;
    LARGE_INTEGER size;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (size_out) *size_out = 0;
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!GetFileSizeEx(h, &size)) { CloseHandle(h); return -1; }
    if (size_out) *size_out = size.QuadPart > 0xFFFFFFFFll ? 0xFFFFFFFFu : (DWORD)size.QuadPart;
    if (size.QuadPart != (LONGLONG)want) { CloseHandle(h); return 0; }
    /* Only a read that worked can say "damaged" (release review S2): a read refused right now (another program's
     * byte-range lock, a disk hiccup) is retried briefly, then counts as unreadable and nothing is restored. */
    for (int attempt = 0; attempt < 10; attempt++) {
        LARGE_INTEGER zero = {0};
        if (attempt) Sleep(20);
        SetFilePointerEx(h, zero, NULL, FILE_BEGIN);
        got = 0;
        if (SAVE_READ(h, b, want, &got)) break;
        got = 0xFFFFFFFFu;
    }
    CloseHandle(h);
    if (got == 0xFFFFFFFFu) return -1;
    if (got != want) return 0;
    memcpy(&size_field, b + (kind == 1 ? 0x00 : 0x14), 4);
    memcpy(&version, b + 0x18, 4);
    return size_field == want && version == (kind == 1 ? 6u : 0x108u);
}

/* Copies `from` over `to` in place (the fallback when the rename cannot replace the save, e.g.
 * another handle holds it without delete sharing). 1 = done and flushed. */
static int copy_in_place(const WCHAR *from, const WCHAR *to)
{
    static unsigned char buffer[65536];
    static SRWLOCK buffer_lock = SRWLOCK_INIT;
    HANDLE in, out;
    DWORD got, put;
    int ok = 1;
    in = CreateFileW(from, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (in == INVALID_HANDLE_VALUE) return 0;
    out = CreateFileW(to, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                      OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); return 0; }
    AcquireSRWLockExclusive(&buffer_lock);
    for (;;) {
        if (!ReadFile(in, buffer, sizeof buffer, &got, NULL)) { ok = 0; break; }
        if (!got) break;
        if (!WriteFile(out, buffer, got, &put, NULL) || put != got) { ok = 0; break; }
    }
    ReleaseSRWLockExclusive(&buffer_lock);
    ok = ok && SetEndOfFile(out) && FlushFileBuffers(out);
    CloseHandle(out);
    CloseHandle(in);
    return ok;
}

/* Puts `from` in place of `to`: rename (atomic, durable), else copy in place. 1 = done. */
static int replace_file(const WCHAR *from, const WCHAR *to, DWORD *error)
{
    for (int attempt = 0; attempt < 10; attempt++) {
        if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
        *error = GetLastError();
        if (*error != ERROR_ACCESS_DENIED && *error != ERROR_SHARING_VIOLATION && *error != ERROR_LOCK_VIOLATION) break;
        Sleep(20);                                   /* a scanner (AV, indexer, sync) holding it briefly */
    }
    if (copy_in_place(from, to)) {
        fprintf(stderr, "[SAVE] %ls: could not be replaced (Windows error %lu); written in place\n",
                path_leaf(to), (unsigned long)*error);
        DeleteFileW(from);
        return 1;
    }
    return 0;
}

/* Restores a damaged profile or GlobalSettings.dat from its previous copy before the title reads
 * it. A file that is absent stays absent (the title deleted it, or there never was one). */
static void save_check_on_read(const WCHAR *path)
{
    static volatile LONG logged;
    WCHAR bak[MAX_PATH], temp[MAX_PATH];
    DWORD size = 0, bak_size = 0, error = 0;
    int kind = save_kind(path);
    if (!kind || save_file_whole(path, kind, &size) != 0) return;
    Sleep(100);                                  /* damaged twice: not another program's write caught midway */
    if (save_file_whole(path, kind, &size) != 0) return;
    if (_snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", path, SAVE_BAK_SUFFIX) < 0 ||
        _snwprintf_s(temp, MAX_PATH, _TRUNCATE, L"%s.r%s", path, SHADOW_SUFFIX) < 0) return;
    if (save_file_whole(bak, kind, &bak_size) == 1 && CopyFileW(bak, temp, FALSE)) {
        if (replace_file(temp, path, &error)) {
            fprintf(stderr, "[SAVE] %ls was damaged (%lu bytes): restored the last good copy\n",
                    path_leaf(path), (unsigned long)size);
            return;
        }
        DeleteFileW(temp);
    }
    if (InterlockedIncrement(&logged) <= 8)
        fprintf(stderr, "[SAVE] %ls is damaged (%lu bytes) and there is no good previous copy: the game "
                "treats it as unreadable\n", path_leaf(path), (unsigned long)size);
}

/* Lock held. */
static SaveShadow *shadow_by_handle(HANDLE h)
{
    for (int i = 0; i < SHADOW_MAX; i++)
        if (s_shadow[i].used && s_shadow[i].open)
            for (int k = 0; k < s_shadow[i].handle_count; k++)
                if (s_shadow[i].handles[k] == h) return &s_shadow[i];
    return NULL;
}

/* Lock held. Any state: a shadow being committed is returned too (*committing = 1). */
static SaveShadow *shadow_by_target(const WCHAR *path, int *committing)
{
    for (int i = 0; i < SHADOW_MAX; i++)
        if (s_shadow[i].used && !s_shadow[i].detached && same_path(s_shadow[i].target, path)) {
            if (committing) *committing = !s_shadow[i].open;
            return &s_shadow[i];
        }
    return NULL;
}

static int shadow_add_handle(SaveShadow *s, HANDLE h)
{
    if (s->handle_count >= SHADOW_HANDLES) return 0;
    s->handles[s->handle_count++] = h;
    return 1;
}

/* Waits (bounded) while a shadow of `path` is being committed, so an open that follows a close
 * sees the committed save. Returns with the lock held. */
static SaveShadow *shadow_lock_target(const WCHAR *path)
{
    for (int spin = 0; ; spin++) {
        int committing = 0;
        SaveShadow *s;
        AcquireSRWLockExclusive(&s_shadow_lock);
        s = shadow_by_target(path, &committing);
        if (!s || !committing || spin >= 2000) return s && !committing ? s : NULL;
        ReleaseSRWLockExclusive(&s_shadow_lock);
        Sleep(1);
    }
}

static int truncating(ULONG disposition)
{
    return disposition == XBOX_FILE_SUPERSEDE || disposition == XBOX_FILE_OVERWRITE ||
           disposition == XBOX_FILE_OVERWRITE_IF;
}

/* An open of a save that has a shadow open goes to the shadow. Lock held by the caller
 * (shadow_lock_target). Returns the handle, or INVALID_HANDLE_VALUE with *open_error set. */
static HANDLE shadow_open_existing(SaveShadow *s, DWORD access, DWORD share, ULONG disposition,
                                   DWORD flags_and_attrs, ULONG *completion, DWORD *open_error)
{
    HANDLE h = CreateFileW(s->temp, access, share, NULL, xbox_disposition_to_win32(disposition),
                           flags_and_attrs, NULL);
    *open_error = GetLastError();
    if (h == INVALID_HANDLE_VALUE) return h;
    if (flags_and_attrs & FILE_FLAG_NO_BUFFERING)
        h = file_unbuffered_open_check(h, s->temp, access, share, flags_and_attrs, open_error);
    if (h == INVALID_HANDLE_VALUE) return h;
    if (!shadow_add_handle(s, h)) {
        CloseHandle(h);
        *open_error = ERROR_TOO_MANY_OPEN_FILES;
        return INVALID_HANDLE_VALUE;
    }
    if (truncating(disposition)) s->modified = 1;
    switch (disposition) {
        case XBOX_FILE_SUPERSEDE: *completion = 0; break;
        case XBOX_FILE_OVERWRITE: case XBOX_FILE_OVERWRITE_IF: *completion = 3; break;
        default: *completion = 1; break;
    }
    return h;
}

/* A new shadow for a write open of `path`. 1 = *out is the title's handle; 0 = no shadow (the caller
 * opens the file in place, as before). Lock not held. */
static int shadow_create(const WCHAR *path, DWORD access, DWORD share, ULONG disposition,
                         DWORD flags_and_attrs, HANDLE *out, ULONG *completion)
{
    WIN32_FILE_ATTRIBUTE_DATA info;
    WCHAR temp[MAX_PATH];
    HANDLE h;
    DWORD error = 0;
    int exists, keep, slot = -1;
    exists = GetFileAttributesExW(path, GetFileExInfoStandard, &info) != 0;
    if (exists && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    if (!exists && GetLastError() != ERROR_FILE_NOT_FOUND) return 0;       /* no folder, no access: as before */
    if (!exists && (disposition == XBOX_FILE_OPEN || disposition == XBOX_FILE_OVERWRITE)) return 0;
    if (exists && disposition == XBOX_FILE_CREATE) return 0;                /* the collision, as before */
    if (exists) {
        /* The open the title asked for must be allowed on the save itself (read-only file, the share
         * mode of a handle open on it); if not, the in-place open reports it exactly as before. */
        HANDLE probe = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < 6 && probe == INVALID_HANDLE_VALUE; attempt++) {
            probe = CreateFileW(path, access, share, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (probe == INVALID_HANDLE_VALUE) {
                error = GetLastError();
                if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION) break;
                Sleep(20);                       /* a scanner holding it a moment (B4.2) */
            }
        }
        if (probe == INVALID_HANDLE_VALUE) return 0;
        CloseHandle(probe);
    }
    if (_snwprintf_s(temp, MAX_PATH, _TRUNCATE, L"%s.%lu-%ld%s", path, GetCurrentProcessId(),
                     InterlockedIncrement(&s_shadow_sequence), SHADOW_SUFFIX) < 0)
        return 0;
    keep = exists && !truncating(disposition);
    if (keep) {
        if (!CopyFileW(path, temp, FALSE)) { DeleteFileW(temp); return 0; }
        h = CreateFileW(temp, access, share, NULL, OPEN_EXISTING, flags_and_attrs, NULL);
    } else {
        h = CreateFileW(temp, access, share, NULL, CREATE_ALWAYS, flags_and_attrs, NULL);
    }
    if (h != INVALID_HANDLE_VALUE && (flags_and_attrs & FILE_FLAG_NO_BUFFERING))
        h = file_unbuffered_open_check(h, temp, access, share, flags_and_attrs, &error);
    if (h == INVALID_HANDLE_VALUE) { DeleteFileW(temp); return 0; }
    AcquireSRWLockExclusive(&s_shadow_lock);
    for (int i = 0; i < SHADOW_MAX && slot < 0; i++) if (!s_shadow[i].used) slot = i;
    if (slot < 0) {
        ReleaseSRWLockExclusive(&s_shadow_lock);
        CloseHandle(h);
        DeleteFileW(temp);
        return 0;
    }
    {
        SaveShadow *s = &s_shadow[slot];
        memset(s, 0, sizeof(*s));
        s->used = s->open = 1;
        wcscpy_s(s->target, MAX_PATH, path);
        wcscpy_s(s->temp, MAX_PATH, temp);
        s->handles[0] = h;
        s->handle_count = 1;
        s->modified = !keep;                     /* a created or truncated file is a change */
        s->share = share;
        if (exists) { s->creation = info.ftCreationTime; s->have_creation = 1; }
        InterlockedIncrement(&s_shadow_count);
    }
    ReleaseSRWLockExclusive(&s_shadow_lock);
    switch (disposition) {
        case XBOX_FILE_SUPERSEDE: *completion = exists ? 0 : 2; break;
        case XBOX_FILE_OPEN: *completion = 1; break;
        case XBOX_FILE_CREATE: *completion = 2; break;
        case XBOX_FILE_OPEN_IF: *completion = exists ? 1 : 2; break;
        case XBOX_FILE_OVERWRITE: *completion = 3; break;
        case XBOX_FILE_OVERWRITE_IF: *completion = exists ? 3 : 2; break;
    }
    *out = h;
    return 1;
}

/* The last handle closed: commit, drop or delete. Lock not held; the slot is in its committing state. */
static void shadow_finish(SaveShadow *s)
{
    const WCHAR *name = path_leaf(s->target);
    WCHAR bak[MAX_PATH];
    LARGE_INTEGER size = {0};
    DWORD error = 0;
    int kind, flushed = 0;
    HANDLE f;
    LARGE_INTEGER t0, t1, frequency;
    QueryPerformanceCounter(&t0);
    if (s->detached) return;
    SHADOW_BEFORE_FINISH(s->temp);
    if (s->delete_on_close) {
        DeleteFileW(s->temp);
        DeleteFileW(s->target);
        return;
    }
    if (s->failed) {
        DeleteFileW(s->temp);
        fprintf(stderr, "[SAVE] %ls: a write failed (Windows error %lu); the previous copy is kept\n",
                name, (unsigned long)s->error);
        return;
    }
    if (!s->modified) { DeleteFileW(s->temp); return; }
    /* The data reaches the disk before the rename does (the rename itself is write-through). Normally
     * xbox_file_close flushed it through the title's last handle. The creation time needs only
     * FILE_WRITE_ATTRIBUTES, which no other process's share mode can refuse. */
    size = s->size;
    flushed = s->flushed;
    if (s->have_creation) {
        f = CreateFileW(s->temp, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) { SetFileTime(f, &s->creation, NULL, NULL); CloseHandle(f); }
    }
    if (!flushed) {
        /* The title's handle could not flush (no write access): reopen, retried while a scanner, backup
         * or sync tool holds the shadow (B4.2). */
        f = INVALID_HANDLE_VALUE;
        for (int attempt = 0; attempt < SHADOW_REOPEN_TRIES && f == INVALID_HANDLE_VALUE; attempt++) {
            f = SHADOW_REOPEN(s->temp);
            if (f == INVALID_HANDLE_VALUE) {
                error = GetLastError();
                if (error != ERROR_SHARING_VIOLATION && error != ERROR_LOCK_VIOLATION && error != ERROR_ACCESS_DENIED) break;
                Sleep(20);
            }
        }
        if (f != INVALID_HANDLE_VALUE) {
            GetFileSizeEx(f, &size);
            flushed = FlushFileBuffers(f);
            if (!flushed) error = GetLastError();
            CloseHandle(f);
            if (!flushed) {
                /* The flush itself failed: a disk error under the new data. The previous save is safer. */
                DeleteFileW(s->temp);
                fprintf(stderr, "[SAVE] %ls: NOT saved: the new save could not be flushed to the disk (Windows error %lu); "
                        "the previous copy is kept\n", name, (unsigned long)error);
                return;
            }
        } else {
            /* Cannot reopen it: replace unflushed. The rename is write-through, and the save is not lost. */
            fprintf(stderr, "[SAVE] %ls: could not be reopened to flush it (Windows error %lu); replaced without the "
                    "flush\n", name, (unsigned long)error);
        }
    }
    if (!replace_file(s->temp, s->target, &error)) {
        DeleteFileW(s->temp);
        fprintf(stderr, "[SAVE] %ls: NOT saved: it could not be put in place (Windows error %lu); the previous copy "
                "is kept\n", name, (unsigned long)error);
        return;
    }
    /* The good copy save_check_on_read falls back to: the save just written, when it is whole. A copy
     * cut short by a crash is not whole and is never used. */
    kind = save_kind(s->target);
    if (kind && _snwprintf_s(bak, MAX_PATH, _TRUNCATE, L"%s%s", s->target, SAVE_BAK_SUFFIX) >= 0 &&
        save_file_whole(s->target, kind, NULL) == 1)
        CopyFileW(s->target, bak, FALSE);
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&frequency);
    fprintf(stderr, "[SAVE] %ls written (%lld bytes; flush and replace %.1f ms)\n", name, (long long)size.QuadPart,
            (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)frequency.QuadPart);
}

/* After a write, end-of-file, allocation or attribute change through `h`. */
static void shadow_note(HANDLE h, int ok, DWORD error)
{
    SaveShadow *s;
    if (!InterlockedCompareExchange(&s_shadow_count, 0, 0)) return;
    AcquireSRWLockExclusive(&s_shadow_lock);
    s = shadow_by_handle(h);
    if (s) {
        if (ok) s->modified = 1;
        else if (!s->failed) { s->failed = 1; s->error = error; }
    }
    ReleaseSRWLockExclusive(&s_shadow_lock);
}

BOOL xbox_file_close(HANDLE h)
{
    SaveShadow *s;
    BOOL ok;
    xbox_dir_context_drop(h);
    if (!InterlockedCompareExchange(&s_shadow_count, 0, 0)) return CloseHandle(h);
    AcquireSRWLockExclusive(&s_shadow_lock);
    s = shadow_by_handle(h);
    if (s) {
        for (int k = 0; k < s->handle_count; k++)
            if (s->handles[k] == h) { s->handles[k] = s->handles[--s->handle_count]; break; }
        if (!s->handle_count) s->open = 0;   /* committing: opens of this save wait */
        else s = NULL;
    }
    if (!s) {
        ok = CloseHandle(h);
        ReleaseSRWLockExclusive(&s_shadow_lock);
    } else {
        /* The last handle: flush the shadow through it (outside the lock; no one else can reach the slot
         * while it is committing), so shadow_finish need not reopen it. */
        int flush = s->modified && !s->failed && !s->delete_on_close && !s->detached;
        ReleaseSRWLockExclusive(&s_shadow_lock);
        if (flush) {
            s->flushed = SHADOW_HANDLE_FLUSH(h) != 0;
            if (!GetFileSizeEx(h, &s->size)) s->size.QuadPart = 0;
        }
        ok = CloseHandle(h);
    }
    if (s) {
        shadow_finish(s);
        AcquireSRWLockExclusive(&s_shadow_lock);
        memset(s, 0, sizeof(*s));
        InterlockedDecrement(&s_shadow_count);
        ReleaseSRWLockExclusive(&s_shadow_lock);
    }
    return ok;
}

void xbox_file_handle_duplicated(HANDLE source, HANDLE dup, int closed_source)
{
    SaveShadow *s;
    if (!InterlockedCompareExchange(&s_shadow_count, 0, 0)) return;
    AcquireSRWLockExclusive(&s_shadow_lock);
    s = shadow_by_handle(source);
    if (s) {
        if (closed_source) {
            for (int k = 0; k < s->handle_count; k++)
                if (s->handles[k] == source) { s->handles[k] = dup; dup = NULL; break; }
        }
        if (dup && !shadow_add_handle(s, dup))
            fprintf(stderr, "[SAVE] %ls: too many handles; a duplicate is not tracked\n", path_leaf(s->target));
    }
    ReleaseSRWLockExclusive(&s_shadow_lock);
}

/* 1 = `name` (its first `stem` characters before .ma2tmp) is <save>.<pid>-<n> of another game still running on the
 * same save folder (release review N5): its shadow may be between the last close and the rename. A process with that
 * pid that started after the shadow was made is a later one reusing the pid: its writer is gone (1.2.4: a killed
 * writer's shadow was kept while its pid was reused). `made` = the later of the shadow's creation and last-write
 * times (a shadow copied from the save keeps the save's last-write time; its creation time is the copy's). */
static int shadow_of_live_process(const WCHAR *name, size_t stem, const FILETIME *made)
{
    FILETIME created, exited, kernel, user;
    WCHAR part[32];
    const WCHAR *dot = NULL;
    WCHAR *end = NULL;
    unsigned long pid;
    HANDLE process;
    int alive = 0;
    for (size_t i = 0; i < stem; i++) if (name[i] == L'.') dot = name + i;
    if (!dot || (size_t)(name + stem - dot) >= 32) return 0;
    memcpy(part, dot + 1, (size_t)(name + stem - dot - 1) * sizeof(WCHAR));   /* memcpy: the runtime tests do not link wmemcpy */
    part[name + stem - dot - 1] = 0;
    pid = wcstoul(part, &end, 10);
    if (!pid || !end || *end != L'-' || pid == GetCurrentProcessId()) return 0;
    process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    if (alive && made && GetProcessTimes(process, &created, &exited, &kernel, &user) && CompareFileTime(&created, made) > 0)
        alive = 0;
    CloseHandle(process);
    return alive;
}

static void shadow_sweep_folder(const WCHAR *folder, int depth, int *removed)
{
    WIN32_FIND_DATAW entry;
    WCHAR pattern[MAX_PATH], child[MAX_PATH];
    HANDLE find;
    size_t suffix = wcslen(SHADOW_SUFFIX);
    if (depth > 4 || _snwprintf_s(pattern, MAX_PATH, _TRUNCATE, L"%s\\*", folder) < 0) return;
    find = FindFirstFileW(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        size_t n = wcslen(entry.cFileName);
        if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..") ||
            (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            _snwprintf_s(child, MAX_PATH, _TRUNCATE, L"%s\\%s", folder, entry.cFileName) < 0) continue;
        if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) shadow_sweep_folder(child, depth + 1, removed);
        else if (n > suffix && !_wcsicmp(entry.cFileName + n - suffix, SHADOW_SUFFIX) &&
                 !shadow_of_live_process(entry.cFileName, n - suffix,
                                         CompareFileTime(&entry.ftCreationTime, &entry.ftLastWriteTime) > 0 ?
                                         &entry.ftCreationTime : &entry.ftLastWriteTime)) {
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
            if (DeleteFileW(child)) (*removed)++;
        }
    } while (FindNextFileW(find, &entry));
    FindClose(find);
}

void xbox_file_shadow_sweep(void)
{
    static const WCHAR *subs[] = { L"UserData", L"TitleData" };
    const WCHAR *root = xbox_save_root();
    WCHAR folder[MAX_PATH];
    int removed = 0;
    if (!root) return;
    for (int i = 0; i < 2; i++)
        if (_snwprintf_s(folder, MAX_PATH, _TRUNCATE, L"%s\\%s", root, subs[i]) >= 0) shadow_sweep_folder(folder, 0, &removed);
    if (removed)
        fprintf(stderr, "[SAVE] removed %d unfinished save write(s) left by an earlier run (the saves themselves are whole)\n",
                removed);
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    WCHAR win_path[MAX_PATH];
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD flags_and_attrs = FILE_ATTRIBUTE_NORMAL;
    ULONG completion=1; /* FILE_OPENED */
    DWORD open_error = 0;
    (void)AllocationSize;

    if (!FileHandle || !ObjectAttributes || CreateDisposition>XBOX_FILE_OVERWRITE_IF)
        return file_complete(IoStatusBlock,STATUS_INVALID_PARAMETER);
    *FileHandle=NULL;

    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return file_complete(IoStatusBlock,STATUS_OBJECT_PATH_NOT_FOUND);
    }

    if(CreateDisposition==XBOX_FILE_OPEN && !(CreateOptions&XBOX_FILE_DIRECTORY_FILE) &&
       !(DesiredAccess&(FILE_WRITE_DATA|FILE_APPEND_DATA|GENERIC_WRITE|DELETE))) {
        xbox_overlay_read_path(win_path,MAX_PATH);
    }

    /* A partition device opened as a directory.
     *
     * The path layer maps \Device\Harddisk0\PartitionN to a PartitionN.img
     * backing file, but a title asking for free space opens the partition with
     * FILE_DIRECTORY_FILE | FILE_OPEN_FOR_FREE_SPACE_QUERY -- it wants the
     * volume, not the bytes. Opening a regular file as a directory fails, and
     * the title reads STATUS_OBJECT_PATH_NOT_FOUND as "no such volume".
     *
     * Half-Life 2's CRT probes partition0 this way during startup and treats
     * the failure as fatal. Redirecting to the directory that holds the image
     * gives a handle that is valid for exactly what the caller is going to do
     * with it, which is NtQueryVolumeInformationFile. */
    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        xbox_path_is_partition_device(get_xbox_path(ObjectAttributes)) &&
        GetFileAttributesW(win_path) != INVALID_FILE_ATTRIBUTES &&
        !(GetFileAttributesW(win_path) & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR *slash = wcsrchr(win_path, L'\\');
        if (slash && slash != win_path) {
            *slash = 0;
            xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                     "NtCreateFile: directory open of a device image, "
                     "using its containing directory instead");
        }
    }

    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition!=XBOX_FILE_CREATE && CreateDisposition!=XBOX_FILE_OPEN &&
            CreateDisposition!=XBOX_FILE_OPEN_IF)
            return file_complete(IoStatusBlock,STATUS_INVALID_PARAMETER);
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF) {
            if (CreateDirectoryW(win_path, NULL)) completion=2; /* FILE_CREATED */
            else {
                DWORD error=GetLastError();
                if (CreateDisposition==XBOX_FILE_CREATE || error!=ERROR_ALREADY_EXISTS)
                    return file_error(IoStatusBlock,error);
            }
        }
        h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
            xbox_share_to_win32(ShareAccess), NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, NULL);
        open_error=GetLastError();
        if (h!=INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION info;
            if (!GetFileInformationByHandle(h,&info)) {
                DWORD error=GetLastError();CloseHandle(h);
                return file_error(IoStatusBlock,error);
            }
            if (!(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)) {
                CloseHandle(h);
                return file_error(IoStatusBlock,ERROR_DIRECTORY);
            }
        }
    } else {
        if (CreateOptions & XBOX_FILE_NO_INTERMEDIATE_BUFFERING)
            flags_and_attrs |= FILE_FLAG_NO_BUFFERING;
        if (FileAttributes & XBOX_FILE_ATTRIBUTE_READONLY)
            flags_and_attrs |= FILE_ATTRIBUTE_READONLY;
        /* B4.2 (T1-1): a save write that collides with a host scanner (AV, indexer, cloud
         * sync) holding the file for a moment fails with a sharing or lock violation. Retry
         * that, up to 5 x 20 ms, but ONLY for a write open inside the save tree: a read-only
         * probe must keep failing at once (see the comment at the failure path below). */
        int shadowed = 0;
        if (save_atomic_enabled() && shadow_in_scope(win_path)) {
            /* Atomic saves (above): an open of a save with a shadow open goes to the shadow; a new
             * write open gets a shadow; a read checks a profile or GlobalSettings.dat first. */
            if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
                SaveShadow *s = shadow_lock_target(win_path);          /* returns with the lock held */
                if (s) {
                    h = shadow_open_existing(s, xbox_access_to_win32(DesiredAccess), xbox_share_to_win32(ShareAccess),
                                             CreateDisposition, flags_and_attrs, &completion, &open_error);
                    shadowed = 1;
                }
                ReleaseSRWLockExclusive(&s_shadow_lock);
            }
            if (!shadowed && (DesiredAccess & SHADOW_WRITE_ACCESS))
                shadowed = shadow_create(win_path, xbox_access_to_win32(DesiredAccess), xbox_share_to_win32(ShareAccess),
                                         CreateDisposition, flags_and_attrs, &h, &completion);
            else if (!shadowed && (CreateDisposition == XBOX_FILE_OPEN || CreateDisposition == XBOX_FILE_OPEN_IF))
                save_check_on_read(win_path);
        }
        for (int attempt = 0; !shadowed; attempt++) {
            h = CreateFileW(win_path, xbox_access_to_win32(DesiredAccess),
                xbox_share_to_win32(ShareAccess), NULL,
                xbox_disposition_to_win32(CreateDisposition), flags_and_attrs, NULL);
            /* OPEN_ALWAYS and CREATE_ALWAYS report whether a file existed in
             * GetLastError. Capture it before any logging or metadata query. */
            open_error=GetLastError();
            if (h != INVALID_HANDLE_VALUE || attempt >= 5 ||
                (open_error != ERROR_SHARING_VIOLATION && open_error != ERROR_LOCK_VIOLATION) ||
                !(DesiredAccess & (FILE_WRITE_DATA|FILE_APPEND_DATA|GENERIC_WRITE|DELETE)) ||
                !file_is_save_path(win_path))
                break;
            fprintf(stderr, "[FILE] save open busy (err=%lu), retry %d\n",
                    (unsigned long)open_error, attempt + 1);
            Sleep(20);
        }
        if (!shadowed && h!=INVALID_HANDLE_VALUE) {
            switch (CreateDisposition) {
                case XBOX_FILE_CREATE: completion=2; break;
                case XBOX_FILE_OPEN_IF: completion=open_error==ERROR_ALREADY_EXISTS?1:2; break;
                case XBOX_FILE_OVERWRITE: completion=3; break;
                case XBOX_FILE_OVERWRITE_IF: completion=open_error==ERROR_ALREADY_EXISTS?3:2; break;
                case XBOX_FILE_SUPERSEDE: completion=open_error==ERROR_ALREADY_EXISTS?0:2; break;
            }
            if (flags_and_attrs & FILE_FLAG_NO_BUFFERING)
                h = file_unbuffered_open_check(h, win_path, xbox_access_to_win32(DesiredAccess),
                                               xbox_share_to_win32(ShareAccess), flags_and_attrs,
                                               &open_error);
        }
    }

    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = open_error;
        /* Kept for the caller's trace. An NTSTATUS says "it did not open";
         * only the Win32 error distinguishes a title probing for a file that
         * is genuinely absent from one it cannot open because this runtime
         * already holds it open with a share mode the second open forbids --
         * and those need opposite responses. */
        g_xbox_last_file_error = (uint32_t)err;
        /* A warning, not a compiled-out trace: a failed open is how a title
         * silently decides a volume or asset is missing, and in a Release
         * build that decision was invisible. */
        xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                 "NtCreateFile FAILED: %S (err=%u)", win_path, err);
        return file_error(IoStatusBlock,err);
    }

    *FileHandle = h;
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = completion;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %S -> handle=%p", win_path, h);
    return STATUS_SUCCESS;
}

static NTSTATUS xbox_read_file_body(HANDLE FileHandle, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer,
                                     ULONG Length, PLARGE_INTEGER ByteOffset);
/* 1.2.5 (issue #5): every guest read runs on the thread that asked for it, the game thread included, so a slow host read
 * is a frame that long (Mission_01b on our PC: the game thread waited >100 ms inside NtReadFile, [HITCH-S] 12-07).
 * A read that takes RECOMP_SLOW_IO ms or more (default 50, 0 = off) is logged with its file, size and offset, the first
 * 20 of a run, so a player's log names the file and the drive. */
/* Test only (off unless set), for XwbRead's gate: RECOMP_TEST_SLOW_READ=<name part>:<ms>:<every N> sleeps <ms> before every
 * Nth read of a file whose path contains <name part> (case-insensitive); RECOMP_TEST_READ_FAIL=<name part>:<every N> fails
 * every Nth read of such a file (STATUS_UNSUCCESSFUL, nothing read). Each fault logs [TEST-READ]. */
static int read_fault(HANDLE file, PXBOX_IO_STATUS_BLOCK ios)
{
    static int init; static char slow_name[64], fail_name[64]; static int slow_ms, slow_every, fail_every;
    static volatile LONG slow_n, fail_n;
    if (!init) {
        const char *e = getenv("RECOMP_TEST_SLOW_READ"), *f = getenv("RECOMP_TEST_READ_FAIL");
        if (e && *e && sscanf(e, "%63[^:]:%d:%d", slow_name, &slow_ms, &slow_every) != 3) slow_name[0] = 0;
        if (f && *f && sscanf(f, "%63[^:]:%d", fail_name, &fail_every) != 2) fail_name[0] = 0;
        _strlwr(slow_name); _strlwr(fail_name);
        init = 1;
    }
    if (!slow_name[0] && !fail_name[0]) return 0;
    WCHAR wpath[MAX_PATH]; char path[MAX_PATH * 2];
    if (!GetFinalPathNameByHandleW(file, wpath, MAX_PATH, 0)) return 0;
    WideCharToMultiByte(CP_UTF8, 0, wpath, -1, path, sizeof path, NULL, NULL); _strlwr(path);
    if (slow_name[0] && slow_every > 0 && strstr(path, slow_name) && InterlockedIncrement(&slow_n) % slow_every == 0) {
        fprintf(stderr, "[TEST-READ] slow read %d ms (%s, thread %lu)\n", slow_ms, slow_name, (unsigned long)GetCurrentThreadId());
        Sleep((DWORD)slow_ms);
    }
    if (fail_name[0] && fail_every > 0 && strstr(path, fail_name) && InterlockedIncrement(&fail_n) % fail_every == 0) {
        fprintf(stderr, "[TEST-READ] failed read (%s, thread %lu)\n", fail_name, (unsigned long)GetCurrentThreadId());
        ios->Status = STATUS_UNSUCCESSFUL; ios->Information = 0;
        return 1;
    }
    return 0;
}
static LARGE_INTEGER slow_read_begin(void)
{
    LARGE_INTEGER t = {0};
    static int ms = -1;
    if (ms < 0) { const char *e = getenv("RECOMP_SLOW_IO"); ms = e && *e ? atoi(e) : 50; if (ms < 0) ms = 0; }
    if (ms) QueryPerformanceCounter(&t);
    return t;
}
static void slow_read_end(LARGE_INTEGER t0, HANDLE file, ULONG length, PLARGE_INTEGER offset)
{
    static LONG logged; static LARGE_INTEGER freq;
    static int ms = -1;
    LARGE_INTEGER t1;
    double took;
    if (!t0.QuadPart) return;
    if (ms < 0) { const char *e = getenv("RECOMP_SLOW_IO"); ms = e && *e ? atoi(e) : 50; }
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t1);
    took = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
    if (ms <= 0 || took < ms || InterlockedIncrement(&logged) > 20) return;
    {
        WCHAR path[MAX_PATH] = L"?";
        char shown[MAX_PATH * 2];
        if (!GetFinalPathNameByHandleW(file, path, MAX_PATH, 0)) wcscpy(path, L"?");
        fprintf(stderr, "[FILE] slow read: %.0f ms for %lu bytes at %lld in %s (thread %lu)\n", took, (unsigned long)length,
                offset && offset->QuadPart >= 0 ? (long long)offset->QuadPart : -1LL,
                xbox_log_pathw(path, shown, sizeof shown), (unsigned long)GetCurrentThreadId());
    }
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    LARGE_INTEGER slow_t0 = slow_read_begin();
    if (IoStatusBlock && read_fault(FileHandle, IoStatusBlock)) { slow_read_end(slow_t0, FileHandle, Length, ByteOffset); return STATUS_UNSUCCESSFUL; }
    NTSTATUS status = xbox_read_file_body(FileHandle, Event, IoStatusBlock, Buffer, Length, ByteOffset);
    slow_read_end(slow_t0, FileHandle, Length, ByteOffset);
    return status;
}

static NTSTATUS xbox_read_file_body(
    HANDLE FileHandle, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_read = 0;
    BOOL result;
    OVERLAPPED ov;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    /* B4.2 (T1-1): retry a read that failed for a transient host reason (a byte-range lock
     * held for a moment, a drive spinning up, an aborted I/O), up to 5 x 20 ms. Every other
     * error, EOF included, falls through at once as before. */
    for (int attempt = 0; ; attempt++) {
        DWORD read_error;
        bytes_read = 0;
        if (unbuf_test_misaligned(FileHandle, Length, ByteOffset)) {
            result = FALSE;
            SetLastError(ERROR_INVALID_PARAMETER);
        } else if (ByteOffset && ByteOffset->QuadPart >= 0) {
            memset(&ov, 0, sizeof(ov));
            ov.Offset = ByteOffset->LowPart;
            ov.OffsetHigh = ByteOffset->HighPart;
            result = ReadFile(FileHandle, Buffer, Length, &bytes_read, &ov);
        } else {
            result = ReadFile(FileHandle, Buffer, Length, &bytes_read, NULL);
        }
        if (result) break;
        read_error = GetLastError();
        if (attempt >= 5 || (read_error != ERROR_LOCK_VIOLATION &&
                             read_error != ERROR_NOT_READY &&
                             read_error != ERROR_OPERATION_ABORTED)) {
            SetLastError(read_error);
            break;
        }
        fprintf(stderr, "[FILE] read busy (err=%lu), retry %d\n", (unsigned long)read_error, attempt + 1);
        Sleep(20);
    }

    if (!result && GetLastError() == ERROR_INVALID_PARAMETER && Length && host_sector_fix_mode()) {
        DWORD retry_error;
        result = file_cached_io(FileHandle, 0, Buffer, Length, ByteOffset, &bytes_read);
        retry_error = result ? 0 : GetLastError();
        file_cached_io_log(0, ERROR_INVALID_PARAMETER, Length, ByteOffset,
                           result || retry_error == ERROR_HANDLE_EOF);
        if (!result) SetLastError(retry_error == ERROR_HANDLE_EOF ? ERROR_HANDLE_EOF : ERROR_INVALID_PARAMETER);
    }

    if (result || GetLastError() == ERROR_HANDLE_EOF) {
        IoStatusBlock->Information = bytes_read;
        if (bytes_read == 0 && Length > 0) {
            IoStatusBlock->Status = STATUS_END_OF_FILE;
            return STATUS_END_OF_FILE;
        }
        IoStatusBlock->Status = STATUS_SUCCESS;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    DWORD error=GetLastError();
    XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p, len=%u) failed err=%u",
               FileHandle, Length, error);
    {   /* 1.2.2: a failed read becomes the dirty-disc screen, so it shows in a normal log */
        static LONG logged;
        if (InterlockedIncrement(&logged) <= 8)
            fprintf(stderr, "[FILE] read failed: err=%lu len=%u at %lld (host sector %lu)\n", (unsigned long)error,
                    (unsigned)Length, ByteOffset && ByteOffset->QuadPart >= 0 ? (long long)ByteOffset->QuadPart : -1LL,
                    (unsigned long)host_volume_sector(FileHandle));
    }
    return file_error(IoStatusBlock,error);
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    DWORD bytes_written = 0;
    BOOL result;
    OVERLAPPED ov;
    (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    if (unbuf_test_misaligned(FileHandle, Length, ByteOffset)) {
        result = FALSE;
        SetLastError(ERROR_INVALID_PARAMETER);
    } else if (ByteOffset && ByteOffset->QuadPart >= 0) {
        memset(&ov, 0, sizeof(ov));
        ov.Offset = ByteOffset->LowPart;
        ov.OffsetHigh = ByteOffset->HighPart;
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, &ov);
    } else {
        result = WriteFile(FileHandle, Buffer, Length, &bytes_written, NULL);
    }

    if (!result && GetLastError() == ERROR_INVALID_PARAMETER && Length && host_sector_fix_mode()) {
        result = file_cached_io(FileHandle, 1, Buffer, Length, ByteOffset, &bytes_written);
        file_cached_io_log(1, ERROR_INVALID_PARAMETER, Length, ByteOffset, result);
        if (!result) SetLastError(ERROR_INVALID_PARAMETER);
    }

    if (result) {
        shadow_note(FileHandle, 1, 0);                      /* atomic saves: a change to commit */
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = bytes_written;
        if (Event) SetEvent(Event);
        return STATUS_SUCCESS;
    }

    DWORD error=GetLastError();
    shadow_note(FileHandle, 0, error);                      /* atomic saves: keep the previous copy */
    /* B4.4 (T1-1): a failed save write must show in a normal log, not only under trace. */
    fprintf(stderr, "[FILE] write failed: err=%lu len=%u\n", (unsigned long)error, (unsigned)Length);
    return file_error(IoStatusBlock,error);
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        xbox_file_close(Handle);                            /* also commits an atomic save */
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    WCHAR win_path[MAX_PATH];
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;

    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %S", win_path);
    if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
        /* A save with a shadow open: deleted when its last handle closes, if its handles allow it
         * (as an open file on the console). */
        SaveShadow *s = shadow_lock_target(win_path);
        NTSTATUS status = STATUS_SUCCESS;
        if (s) {
            if (!(s->share & FILE_SHARE_DELETE)) status = STATUS_SHARING_VIOLATION;
            else { s->delete_on_close = 1; DeleteFileW(win_path); }
        }
        ReleaseSRWLockExclusive(&s_shadow_lock);
        if (s) return status;
    }
    if (DeleteFileW(win_path))    return STATUS_SUCCESS;
    if (RemoveDirectoryW(win_path)) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (Length < xbox_query_file_info_size(FileInformationClass))
        return STATUS_INFO_LENGTH_MISMATCH;

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->AllocationSize.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->AllocationSize.QuadPart + 4095) & ~4095LL;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->NumberOfLinks = fi.nNumberOfLinks;
            info->DeletePending = FALSE;
            info->Directory = (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            LARGE_INTEGER pos, zero;
            zero.QuadPart = 0;
            if (!SetFilePointerEx(FileHandle, zero, &pos, FILE_CURRENT))
                return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            BY_HANDLE_FILE_INFORMATION fi;
            if (!GetFileInformationByHandle(FileHandle, &fi))
                return STATUS_UNSUCCESSFUL;
            info->CreationTime.LowPart    = fi.ftCreationTime.dwLowDateTime;
            info->CreationTime.HighPart   = fi.ftCreationTime.dwHighDateTime;
            info->LastAccessTime.LowPart  = fi.ftLastAccessTime.dwLowDateTime;
            info->LastAccessTime.HighPart = fi.ftLastAccessTime.dwHighDateTime;
            info->LastWriteTime.LowPart   = fi.ftLastWriteTime.dwLowDateTime;
            info->LastWriteTime.HighPart  = fi.ftLastWriteTime.dwHighDateTime;
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = ((LONGLONG)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
            info->AllocationSize.QuadPart = (info->EndOfFile.QuadPart + 4095) & ~4095LL;
            info->FileAttributes = fi.dwFileAttributes;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation)
        return file_complete(IoStatusBlock,STATUS_INVALID_PARAMETER);
    file_complete(IoStatusBlock,STATUS_INVALID_PARAMETER);

    switch (FileInformationClass) {
        case XboxFileRenameInformation: {
            PXBOX_FILE_RENAME_INFORMATION info = FileInformation;
            XBOX_OBJECT_ATTRIBUTES oa;
            WCHAR destination[MAX_PATH];
            FILE_RENAME_INFO *native;
            size_t chars, bytes;
            NTSTATUS status;
            if (Length < sizeof(*info) || !info->FileName.Buffer || !info->FileName.Length)
                return STATUS_INVALID_PARAMETER;
            oa.RootDirectory = info->RootDirectory;
            oa.ObjectName = &info->FileName;
            oa.Attributes = 0;
            if (!translate_obj_path(&oa, destination, MAX_PATH))
                return file_complete(IoStatusBlock,STATUS_OBJECT_PATH_NOT_FOUND);
            chars = wcslen(destination);
            bytes = offsetof(FILE_RENAME_INFO, FileName) + (chars + 1) * sizeof(WCHAR);
            native = calloc(1, bytes);
            if (!native) return file_complete(IoStatusBlock,STATUS_INSUFFICIENT_RESOURCES);
            native->ReplaceIfExists = info->ReplaceIfExists;
            native->FileNameLength = (DWORD)(chars * sizeof(WCHAR));
            memcpy(native->FileName, destination, (chars + 1) * sizeof(WCHAR));
            if (SetFileInformationByHandle(FileHandle, FileRenameInfo, native, (DWORD)bytes)) {
                status = STATUS_SUCCESS;
                if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
                    /* Atomic saves: the shadow (the file's current content) now has the new name, so the
                     * old save goes, as it would have moved; nothing is left to commit at close. */
                    SaveShadow *s;
                    AcquireSRWLockExclusive(&s_shadow_lock);
                    s = shadow_by_handle(FileHandle);
                    if (s && !s->detached) { s->detached = 1; DeleteFileW(s->target); }
                    ReleaseSRWLockExclusive(&s_shadow_lock);
                }
            } else {
                DWORD error = GetLastError();
                status = file_error(IoStatusBlock,error);
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "File rename to %S failed: err=%u", destination, error);
            }
            free(native);
            return file_complete(IoStatusBlock,status);
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (Length < sizeof(*info)) return STATUS_INVALID_PARAMETER;
            if (!SetFilePointerEx(FileHandle, info->CurrentByteOffset, NULL, FILE_BEGIN)) {
                DWORD error=GetLastError();
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetFilePosition failed: offset=%lld err=%u",
                    (long long)info->CurrentByteOffset.QuadPart, error);
                return file_error(IoStatusBlock,error);
            }
            return file_complete(IoStatusBlock,STATUS_SUCCESS);
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            if (Length < sizeof(*info) || info->EndOfFile.QuadPart < 0) return STATUS_INVALID_PARAMETER;
            /* FileEndOfFileInfo changes length without borrowing the handle's
             * independent cursor. A rejected seek must never truncate at the
             * old cursor and then report success. */
            FILE_END_OF_FILE_INFO native;
            native.EndOfFile=info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle,FileEndOfFileInfo,&native,sizeof(native))) {
                DWORD error=GetLastError();
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                    "SetEndOfFile failed: size=%lld err=%u",
                    (long long)info->EndOfFile.QuadPart, error);
                shadow_note(FileHandle, 0, error);
                return file_error(IoStatusBlock,error);
            }
            shadow_note(FileHandle, 1, 0);
            return file_complete(IoStatusBlock,STATUS_SUCCESS);
        }
        case XboxFileAllocationInformation: {
            /* Reserve space for a file. Halo's save path calls this before
             * writing, and an unimplemented class here returned
             * STATUS_NOT_IMPLEMENTED, which the title turned into DOS error
             * 317 and reported as "couldn't open or create saved game file".
             *
             * Same payload shape as EndOfFile: one LARGE_INTEGER. Windows
             * FileAllocationInfo is the direct equivalent; if the filesystem
             * declines it, fall back to setting the size, since the caller
             * only needs the space to exist. */
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            if (Length < sizeof(*info) || info->EndOfFile.QuadPart < 0) return STATUS_INVALID_PARAMETER;
            FILE_ALLOCATION_INFO fai;
            fai.AllocationSize = info->EndOfFile;
            if (!SetFileInformationByHandle(FileHandle, FileAllocationInfo,
                                            &fai, sizeof(fai))) {
                DWORD error=GetLastError();
                /* Retain the compatibility fallback for filesystems without
                 * allocation support. Permission/handle/disk failures must
                 * reach the caller rather than becoming false save success. */
                /* Wine/Proton (9.0 at least): kernelbase does not implement
                 * FileAllocationInfo and fails it with ERROR_CALL_NOT_IMPLEMENTED.
                 * MechAssault 2 preallocates its hard-disk cache copy
                 * (Partition5\filecopy.tmp) this way, and the failure became the
                 * Xbox "problem with the disc" screen. Windows never returns 120
                 * here, so this changes nothing there. */
                if (error!=ERROR_NOT_SUPPORTED && error!=ERROR_INVALID_FUNCTION &&
                    error!=ERROR_CALL_NOT_IMPLEMENTED) {
                    shadow_note(FileHandle, 0, error);
                    return file_error(IoStatusBlock,error);
                }
                FILE_END_OF_FILE_INFO native;
                native.EndOfFile=info->EndOfFile;
                if (!SetFileInformationByHandle(FileHandle,FileEndOfFileInfo,&native,sizeof(native))) {
                    error = GetLastError();
                    shadow_note(FileHandle, 0, error);
                    return file_error(IoStatusBlock,error);
                }
            }
            shadow_note(FileHandle, 1, 0);
            return file_complete(IoStatusBlock,STATUS_SUCCESS);
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            if (Length < sizeof(*info)) return STATUS_INVALID_PARAMETER;
            FILE_DISPOSITION_INFO fdi;
            fdi.DeleteFile = info->DeleteFile;
            if (!SetFileInformationByHandle(FileHandle, FileDispositionInfo, &fdi, sizeof(fdi))) {
                DWORD error=GetLastError();
                xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                         "SetFileDispositionInfo failed: err=%u", error);
                return file_error(IoStatusBlock,error);
            }
            if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
                /* Atomic saves: the shadow goes with the handle; the save itself is deleted at close. */
                SaveShadow *s;
                AcquireSRWLockExclusive(&s_shadow_lock);
                s = shadow_by_handle(FileHandle);
                if (s) s->delete_on_close = info->DeleteFile != 0;
                ReleaseSRWLockExclusive(&s_shadow_lock);
            }
            return file_complete(IoStatusBlock,STATUS_SUCCESS);
        }
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            if (Length < offsetof(XBOX_FILE_BASIC_INFORMATION,FileAttributes)+sizeof(info->FileAttributes))
                return STATUS_INVALID_PARAMETER;
            FILE_BASIC_INFO native={0};
            native.CreationTime=info->CreationTime;
            native.LastAccessTime=info->LastAccessTime;
            native.LastWriteTime=info->LastWriteTime;
            native.ChangeTime=info->ChangeTime;
            native.FileAttributes=info->FileAttributes;
            if (!SetFileInformationByHandle(FileHandle,FileBasicInfo,&native,sizeof(native)))
                return file_error(IoStatusBlock,GetLastError());
            if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
                /* Atomic saves: attributes or times set through the handle are a change; a creation
                 * time the title set itself is not replaced by the old save's at commit. */
                SaveShadow *s;
                AcquireSRWLockExclusive(&s_shadow_lock);
                s = shadow_by_handle(FileHandle);
                if (s) { s->modified = 1; if (info->CreationTime.QuadPart) s->have_creation = 0; }
                ReleaseSRWLockExclusive(&s_shadow_lock);
            }
            return file_complete(IoStatusBlock,STATUS_SUCCESS);
        }
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return file_complete(IoStatusBlock,STATUS_NOT_IMPLEMENTED);
    }
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;
    if (Length < xbox_query_fs_info_size(FsInformationClass))
        return STATUS_INFO_LENGTH_MISMATCH;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            ULARGE_INTEGER free_bytes, total_bytes, total_free;
            /* B4.3 (T1-1): ask about the volume the handle is on (saves can live on C: while
             * the game runs from D:), not the process's current drive. Falls back to NULL. */
            WCHAR final_path[MAX_PATH], root[MAX_PATH];
            const WCHAR* query_root = NULL;
            BOOL got;
            if (FileHandle && FileHandle != INVALID_HANDLE_VALUE) {
                DWORD n = GetFinalPathNameByHandleW(FileHandle, final_path, MAX_PATH, VOLUME_NAME_DOS);
                if (n > 0 && n < MAX_PATH && GetVolumePathNameW(final_path, root, MAX_PATH)) {
                    query_root = root;
                    if (wcsncmp(root, L"\\\\?\\UNC\\", 8) == 0) {        /* \\?\UNC\srv\share\ */
                        root[6] = L'\\';
                        query_root = root + 6;                          /* \\srv\share\ */
                    } else if (wcsncmp(root, L"\\\\?\\", 4) == 0) {
                        query_root = root + 4;                          /* C:\ */
                    }
                }
            }
            got = GetDiskFreeSpaceExW(query_root, &free_bytes, &total_bytes, &total_free);
            if (!got && query_root) {
                query_root = NULL;
                got = GetDiskFreeSpaceExW(NULL, &free_bytes, &total_bytes, &total_free);
            }
            {
                static LONG reported;
                char shown[MAX_PATH * 2];
                if (InterlockedExchange(&reported, 1) == 0)
                    fprintf(stderr, "[FILE] volume size query: root=%s ok=%d total=%llu free=%llu\n",
                            xbox_log_pathw(query_root ? query_root : L"(cwd)", shown, sizeof shown), (int)got,
                            got ? (unsigned long long)total_bytes.QuadPart : 0ull,
                            got ? (unsigned long long)free_bytes.QuadPart : 0ull);
            }
            if (got) {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                info->TotalAllocationUnits.QuadPart = total_bytes.QuadPart / cs;
                info->AvailableAllocationUnits.QuadPart = free_bytes.QuadPart / cs;
            } else {
                info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
                info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    if (!FlushFileBuffers(FileHandle)) {
        DWORD error = GetLastError();
        fprintf(stderr, "[FILE] flush failed: err=%lu\n", (unsigned long)error);   /* B4.4 (T1-1) */
        return file_error(IoStatusBlock, error);
    }
    return file_complete(IoStatusBlock,STATUS_SUCCESS);
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    WCHAR win_path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA fad;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (!translate_obj_path(ObjectAttributes, win_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;

    xbox_overlay_read_path(win_path, MAX_PATH);

    if (InterlockedCompareExchange(&s_shadow_count, 0, 0)) {
        /* Atomic saves: a save with a shadow open reports the shadow (its size so far). */
        SaveShadow *s = shadow_lock_target(win_path);
        if (s && s->open) wcscpy_s(win_path, MAX_PATH, s->temp);
        ReleaseSRWLockExclusive(&s_shadow_lock);
    }

    if (!GetFileAttributesExW(win_path, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return STATUS_OBJECT_NAME_NOT_FOUND;
        return STATUS_UNSUCCESSFUL;
    }

    FileInformation->CreationTime.LowPart    = fad.ftCreationTime.dwLowDateTime;
    FileInformation->CreationTime.HighPart   = fad.ftCreationTime.dwHighDateTime;
    FileInformation->LastAccessTime.LowPart  = fad.ftLastAccessTime.dwLowDateTime;
    FileInformation->LastAccessTime.HighPart = fad.ftLastAccessTime.dwHighDateTime;
    FileInformation->LastWriteTime.LowPart   = fad.ftLastWriteTime.dwLowDateTime;
    FileInformation->LastWriteTime.HighPart  = fad.ftLastWriteTime.dwHighDateTime;
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = ((LONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    FileInformation->AllocationSize.QuadPart = (FileInformation->EndOfFile.QuadPart + 4095) & ~4095LL;
    FileInformation->FileAttributes = fad.dwFileAttributes;
    return STATUS_SUCCESS;
}

#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE file_handle;
    HANDLE find_handle;
    BOOL   first_done;
    WIN32_FIND_DATAW find_data;
    WCHAR directory[MAX_PATH];
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

static DIR_CONTEXT* find_or_create_dir_context(HANDLE FileHandle, BOOL create)
{
    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle && s_dir_contexts[i].find_handle != NULL) {
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    if (!create) { LeaveCriticalSection(&s_dir_cs); return NULL; }
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].find_handle == NULL) {
            s_dir_contexts[i].file_handle = FileHandle;
            s_dir_contexts[i].first_done = FALSE;
            LeaveCriticalSection(&s_dir_cs);
            return &s_dir_contexts[i];
        }
    }
    LeaveCriticalSection(&s_dir_cs);
    return NULL;
}

/* A closed directory handle takes its enumeration with it. Host handle values
 * are reused, and a search abandoned part-way (a title that stops at the first
 * match) otherwise carried on under the next directory opened at the same
 * value: its first answer was the old search's next entry. */
void xbox_dir_context_drop(HANDLE FileHandle)
{
    /* Called for every file handle the title closes (xbox_NtClose and the bridge's NtClose). */
    if (test_host_sector()) unbuf_test_forget(FileHandle);
    if (!s_dir_cs_init)
        return;
    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        if (s_dir_contexts[i].file_handle == FileHandle) {
            if (s_dir_contexts[i].find_handle &&
                s_dir_contexts[i].find_handle != INVALID_HANDLE_VALUE)
                FindClose(s_dir_contexts[i].find_handle);
            s_dir_contexts[i].find_handle = NULL;
            s_dir_contexts[i].file_handle = NULL;
            s_dir_contexts[i].first_done = FALSE;
        }
    }
    LeaveCriticalSection(&s_dir_cs);
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    DIR_CONTEXT* ctx;
    PXBOX_FILE_DIRECTORY_INFORMATION entry;
    (void)Event; (void)ApcRoutine; (void)ApcContext;

    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    ctx = find_or_create_dir_context(FileHandle, TRUE);
    if (!ctx)
        return STATUS_INSUFFICIENT_RESOURCES;

    if (RestartScan || !ctx->first_done) {
        if (ctx->find_handle && ctx->find_handle != INVALID_HANDLE_VALUE) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
        }
        WCHAR search_path[MAX_PATH];
        WCHAR dir_path[MAX_PATH];
        DWORD path_len = GetFinalPathNameByHandleW(FileHandle, dir_path, MAX_PATH,
                                                   FILE_NAME_NORMALIZED);
        if (path_len == 0 || path_len >= MAX_PATH) {
            IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
            return STATUS_UNSUCCESSFUL;
        }
        WCHAR* clean_path = dir_path;
        if (wcsncmp(clean_path, L"\\\\?\\", 4) == 0)
            clean_path += 4;
        wcscpy_s(ctx->directory, MAX_PATH, dir_path);
        if (FileName && FileName->Buffer) {
            WCHAR pattern_wide[MAX_PATH];
            MultiByteToWideChar(CP_ACP, 0, FileName->Buffer, FileName->Length,
                                pattern_wide, MAX_PATH);
            pattern_wide[FileName->Length] = L'\0';
            swprintf_s(search_path, MAX_PATH, L"%s\\%s", clean_path, pattern_wide);
        } else {
            swprintf_s(search_path, MAX_PATH, L"%s\\*", clean_path);
        }
        ctx->find_handle = FindFirstFileW(search_path, &ctx->find_data);
        if (ctx->find_handle == INVALID_HANDLE_VALUE) {
            ctx->find_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        ctx->first_done = TRUE;
    } else {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    /* FATX enumeration never exposes the host's dot directories. */
    while (!wcscmp(ctx->find_data.cFileName, L".") ||
           !wcscmp(ctx->find_data.cFileName, L"..")) {
        if (!FindNextFileW(ctx->find_handle, &ctx->find_data)) {
            FindClose(ctx->find_handle);
            ctx->find_handle = NULL;
            ctx->file_handle = NULL;
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
    }

    /* Archive caches use directory sizes before opening the file. Report the
     * same overlay metadata that the subsequent read handle will expose. */
    if (!(ctx->find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        WCHAR file_path[MAX_PATH], original[MAX_PATH];
        if (swprintf_s(file_path, MAX_PATH, L"%s\\%s", ctx->directory, ctx->find_data.cFileName)>0) {
            wcscpy_s(original, MAX_PATH, file_path);
            xbox_overlay_read_path(file_path, MAX_PATH);
            WIN32_FILE_ATTRIBUTE_DATA attributes;
            if (wcscmp(original,file_path) && GetFileAttributesExW(file_path,GetFileExInfoStandard,&attributes)) {
                ctx->find_data.dwFileAttributes=attributes.dwFileAttributes;
                ctx->find_data.ftCreationTime=attributes.ftCreationTime;
                ctx->find_data.ftLastAccessTime=attributes.ftLastAccessTime;
                ctx->find_data.ftLastWriteTime=attributes.ftLastWriteTime;
                ctx->find_data.nFileSizeHigh=attributes.nFileSizeHigh;
                ctx->find_data.nFileSizeLow=attributes.nFileSizeLow;
            }
        }
    }
    entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);
    char filename_ansi[MAX_PATH];
    int name_len = WideCharToMultiByte(CP_ACP, 0, ctx->find_data.cFileName, -1,
                                       filename_ansi, MAX_PATH, NULL, NULL);
    if (name_len > 0) name_len--;

    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    entry->CreationTime.LowPart   = ctx->find_data.ftCreationTime.dwLowDateTime;
    entry->CreationTime.HighPart  = ctx->find_data.ftCreationTime.dwHighDateTime;
    entry->LastAccessTime.LowPart = ctx->find_data.ftLastAccessTime.dwLowDateTime;
    entry->LastAccessTime.HighPart = ctx->find_data.ftLastAccessTime.dwHighDateTime;
    entry->LastWriteTime.LowPart  = ctx->find_data.ftLastWriteTime.dwLowDateTime;
    entry->LastWriteTime.HighPart = ctx->find_data.ftLastWriteTime.dwHighDateTime;
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = ((LONGLONG)ctx->find_data.nFileSizeHigh << 32) | ctx->find_data.nFileSizeLow;
    entry->AllocationSize.QuadPart = (entry->EndOfFile.QuadPart + 4095) & ~4095LL;
    entry->FileAttributes = ctx->find_data.dwFileAttributes;
    entry->FileNameLength = name_len;
    {
        ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
        if (name_len > 0 && (header_size + name_len) <= Length)
            memcpy(entry->FileName, filename_ansi, name_len);
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = header_size + name_len;
    }
    return STATUS_SUCCESS;
}

/* ======================================================================== */
#else /* !_WIN32 */
/* ====================  POSIX backend  =================================== */
/* ======================================================================== */

/* Convert Xbox access mask + disposition to POSIX open() flags. */
static int posix_open_flags(ACCESS_MASK access, ULONG disposition)
{
    int wantWrite = (access & (XBOX_GENERIC_WRITE | XBOX_GENERIC_ALL |
                               XBOX_FILE_WRITE_DATA | XBOX_FILE_APPEND_DATA)) != 0;
    int rw = wantWrite ? O_RDWR : O_RDONLY;
    int extra;

    switch (disposition) {
        case XBOX_FILE_SUPERSEDE:    extra = O_CREAT | O_TRUNC; break;
        case XBOX_FILE_OPEN:         extra = 0;                 break;
        case XBOX_FILE_CREATE:       extra = O_CREAT | O_EXCL;  break;
        case XBOX_FILE_OPEN_IF:      extra = O_CREAT;           break;
        case XBOX_FILE_OVERWRITE:    extra = O_TRUNC;           break;
        case XBOX_FILE_OVERWRITE_IF: extra = O_CREAT | O_TRUNC; break;
        default:                     extra = 0;                 break;
    }
    /* O_TRUNC / O_CREAT imply write intent */
    if ((extra & (O_TRUNC | O_CREAT)) && rw == O_RDONLY)
        rw = O_RDWR;
    if (access & XBOX_FILE_APPEND_DATA)
        extra |= O_APPEND;
    return rw | extra;
}

static void unix_to_filetime(time_t sec, long nsec, LARGE_INTEGER* out)
{
    /* 100-ns ticks since 1601-01-01 */
    ULONGLONG t = 116444736000000000ULL
                + (ULONGLONG)sec * 10000000ULL
                + (ULONGLONG)nsec / 100ULL;
    out->LowPart  = (DWORD)(t & 0xFFFFFFFFULL);
    out->HighPart = (LONG)(t >> 32);
}

static ULONG mode_to_xbox_attrs(mode_t m)
{
    ULONG a = 0;
    if (S_ISDIR(m))      a |= XBOX_FILE_ATTRIBUTE_DIRECTORY;
    if (!(m & S_IWUSR))  a |= XBOX_FILE_ATTRIBUTE_READONLY;
    if (a == 0)          a = XBOX_FILE_ATTRIBUTE_NORMAL;
    return a;
}

static NTSTATUS errno_to_status(int e)
{
    switch (e) {
        case ENOENT:  return STATUS_OBJECT_NAME_NOT_FOUND;
        case ENOTDIR: return STATUS_OBJECT_PATH_NOT_FOUND;
        case EACCES:
        case EPERM:   return STATUS_ACCESS_DENIED;
        case EEXIST:  return STATUS_OBJECT_NAME_COLLISION;
        case EBADF:   return STATUS_INVALID_HANDLE;
        case EINVAL:  return STATUS_INVALID_PARAMETER;
        case ENOSPC:
#ifdef EDQUOT
        case EDQUOT:
#endif
            return STATUS_DISK_FULL;
        case ENOMEM:  return STATUS_NO_MEMORY;
        default:      return STATUS_UNSUCCESSFUL;
    }
}

static int reserve_file_space(int fd, off_t size)
{
    if (size <= 0)
        return 0;

#if defined(__APPLE__) && defined(F_PREALLOCATE)
    fstore_t store = {
        .fst_flags = F_ALLOCATECONTIG,
        .fst_posmode = F_PEOFPOSMODE,
        .fst_offset = 0,
        .fst_length = size,
    };
    if (fcntl(fd, F_PREALLOCATE, &store) == 0)
        return 0;
    store.fst_flags = F_ALLOCATEALL;
    if (fcntl(fd, F_PREALLOCATE, &store) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOTSUP
#ifdef EOPNOTSUPP
        && errno != EOPNOTSUPP
#endif
    )
        return -1;
#elif defined(FALLOC_FL_KEEP_SIZE)
    if (fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, size) == 0)
        return 0;
    if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP
#ifdef EOPNOTSUPP
        && errno != EOPNOTSUPP
#endif
    )
        return -1;
#endif

    struct stat status;
    if (fstat(fd, &status) != 0)
        return -1;
#if defined(__APPLE__)
    if (status.st_size >= size)
        return 0;
    if (ftruncate(fd, size) != 0)
        return -1;
    return ftruncate(fd, status.st_size);
#else
    int error = posix_fallocate(fd, 0, size);
    if (error != 0) {
        errno = error;
        return -1;
    }
    if (status.st_size < size && ftruncate(fd, status.st_size) != 0)
        return -1;
    return 0;
#endif
}

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions)
{
    char host_path[MAX_PATH];
    (void)AllocationSize; (void)FileAttributes; (void)ShareAccess;

    if (!FileHandle || !ObjectAttributes)
        return STATUS_INVALID_PARAMETER;

    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH)) {
        xbox_log(XBOX_LOG_ERROR, XBOX_LOG_FILE, "NtCreateFile: path translation failed");
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }

    if ((CreateOptions & XBOX_FILE_DIRECTORY_FILE) &&
        xbox_path_is_partition_device(xbox_path)) {
        struct stat status;
        if (lstat(host_path, &status) == 0 && S_ISREG(status.st_mode)) {
            char *slash = strrchr(host_path, '/');
            if (slash && slash != host_path) {
                *slash = '\0';
                xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE,
                         "NtCreateFile: directory open of a device image, "
                         "using its containing directory instead");
            }
        }
    }

    int fd, saving = 0;
    if (CreateOptions & XBOX_FILE_DIRECTORY_FILE) {
        if (CreateDisposition == XBOX_FILE_CREATE || CreateDisposition == XBOX_FILE_OPEN_IF)
            mkdir(host_path, 0755);   /* EEXIST is fine */
        fd = open(host_path, O_RDONLY | O_DIRECTORY);
    } else {
        int flags = posix_open_flags(DesiredAccess, CreateDisposition);
        /* Before the open, which may truncate it: closing the game waits for this save (guest_stop.h). */
        saving = (flags & O_ACCMODE) != O_RDONLY && xbox_path_is_save(host_path);
        if (saving) xbox_GuestSaveOpened();
        fd = open(host_path, flags, 0644);
    }

    if (fd < 0) {
        int e = errno;
        if (saving) xbox_GuestSaveClosed();
        XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile FAILED: %s (errno=%d)", host_path, e);
        if (IoStatusBlock) {
            IoStatusBlock->Status = STATUS_OBJECT_NAME_NOT_FOUND;
            IoStatusBlock->Information = 0;
        }
        return errno_to_status(e);
    }

    *FileHandle = w32_open_handle(fd, host_path);
    if (saving) w32_handle_on_close(*FileHandle, xbox_GuestSaveClosed);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = (CreateDisposition == XBOX_FILE_CREATE) ? 2 : 1;
    }
    XBOX_TRACE(XBOX_LOG_FILE, "NtCreateFile: %s -> handle=%p", host_path, *FileHandle);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    /* pread, not lseek + read: a duplicated handle shares this descriptor, and wave bank
     * reads run on their own thread (kernel_bridge.c, XwbRead). The position still moves
     * to the end of the read, as for a synchronous file object. */
    ssize_t n;
    if (ByteOffset && ByteOffset->QuadPart >= 0) {
        n = pread(fd, Buffer, Length, (off_t)ByteOffset->QuadPart);
        if (n >= 0)
            lseek(fd, (off_t)ByteOffset->QuadPart + n, SEEK_SET);
    } else {
        n = read(fd, Buffer, Length);
    }
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtReadFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Information = (ULONG_PTR)n;
    if (n == 0 && Length > 0) {
        IoStatusBlock->Status = STATUS_END_OF_FILE;
        return STATUS_END_OF_FILE;
    }
    IoStatusBlock->Status = STATUS_SUCCESS;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset)
{
    (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0) {
        IoStatusBlock->Status = STATUS_INVALID_HANDLE;
        return STATUS_INVALID_HANDLE;
    }

    if (ByteOffset && ByteOffset->QuadPart >= 0)
        lseek(fd, (off_t)ByteOffset->QuadPart, SEEK_SET);

    ssize_t n = write(fd, Buffer, Length);
    if (n < 0) {
        XBOX_TRACE(XBOX_LOG_FILE, "NtWriteFile(handle=%p) errno=%d", FileHandle, errno);
        IoStatusBlock->Status = STATUS_UNSUCCESSFUL;
        IoStatusBlock->Information = 0;
        return STATUS_UNSUCCESSFUL;
    }

    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = (ULONG_PTR)n;
    if (Event) SetEvent(Event);
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle)
{
    XBOX_TRACE(XBOX_LOG_FILE, "NtClose(handle=%p)", Handle);
    if (Handle && Handle != INVALID_HANDLE_VALUE) {
        xbox_dir_context_drop(Handle);
        CloseHandle(Handle);
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_HANDLE;
}

/* Atomic saves are Windows-only for now (kernel_file.c, Win32 backend): this ends a directory
 * search on the handle, then closes it. */
BOOL xbox_file_close(HANDLE Handle)
{
    xbox_dir_context_drop(Handle);
    return CloseHandle(Handle);
}

void xbox_file_handle_duplicated(HANDLE source, HANDLE dup, int closed_source)
{
    (void)source; (void)dup; (void)closed_source;
}

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    char host_path[MAX_PATH];
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    XBOX_TRACE(XBOX_LOG_FILE, "NtDeleteFile: %s", host_path);
    if (unlink(host_path) == 0) return STATUS_SUCCESS;
    if (rmdir(host_path)  == 0) return STATUS_SUCCESS;
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    if (Length < xbox_query_file_info_size(FileInformationClass))
        return STATUS_INFO_LENGTH_MISMATCH;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    struct stat st;
    if (FileInformationClass != XboxFilePositionInformation) {
        if (fstat(fd, &st) != 0)
            return STATUS_UNSUCCESSFUL;
    }

    switch (FileInformationClass) {
        case XboxFileBasicInformation: {
            PXBOX_FILE_BASIC_INFORMATION info = (PXBOX_FILE_BASIC_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_BASIC_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileStandardInformation: {
            PXBOX_FILE_STANDARD_INFORMATION info = (PXBOX_FILE_STANDARD_INFORMATION)FileInformation;
            info->EndOfFile.QuadPart = st.st_size;
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
            info->NumberOfLinks = (ULONG)st.st_nlink;
            info->DeletePending = FALSE;
            info->Directory = S_ISDIR(st.st_mode) ? TRUE : FALSE;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_STANDARD_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            off_t pos = lseek(fd, 0, SEEK_CUR);
            if (pos < 0) return STATUS_UNSUCCESSFUL;
            info->CurrentByteOffset.QuadPart = pos;
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_POSITION_INFORMATION);
            return STATUS_SUCCESS;
        }
        case XboxFileNetworkOpenInformation: {
            PXBOX_FILE_NETWORK_OPEN_INFORMATION info = (PXBOX_FILE_NETWORK_OPEN_INFORMATION)FileInformation;
            unix_to_filetime(st.st_ctime, 0, &info->CreationTime);
            unix_to_filetime(st.st_atime, 0, &info->LastAccessTime);
            unix_to_filetime(st.st_mtime, 0, &info->LastWriteTime);
            info->ChangeTime = info->LastWriteTime;
            info->EndOfFile.QuadPart = st.st_size;
            info->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
            info->FileAttributes = mode_to_xbox_attrs(st.st_mode);
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_NETWORK_OPEN_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryInformationFile: unhandled class %d", FileInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass)
{
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;

    int fd = w32_handle_fd(FileHandle);
    if (fd < 0)
        return STATUS_INVALID_HANDLE;

    switch (FileInformationClass) {
        case XboxFileRenameInformation: {
            PXBOX_FILE_RENAME_INFORMATION info =
                (PXBOX_FILE_RENAME_INFORMATION)FileInformation;
            char xbox_path[MAX_PATH];
            char destination[MAX_PATH];
            const char *source = w32_handle_path(FileHandle);
            struct stat existing;

            if (Length < sizeof(*info) || !info->FileName.Buffer ||
                !info->FileName.Length ||
                info->FileName.Length >= sizeof(xbox_path)) {
                IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
                IoStatusBlock->Information = 0;
                return STATUS_INVALID_PARAMETER;
            }
            memcpy(xbox_path, info->FileName.Buffer, info->FileName.Length);
            xbox_path[info->FileName.Length] = '\0';
            if (info->RootDirectory) {
                const char *root = w32_handle_path(info->RootDirectory);
                int length;
                for (char *p = xbox_path; *p; p++)
                    if (*p == '\\') *p = '/';
                length = root ? snprintf(destination, sizeof(destination),
                                         "%s/%s", root, xbox_path) : -1;
                if (length <= 0 || (size_t)length >= sizeof(destination)) {
                    IoStatusBlock->Status = STATUS_OBJECT_PATH_NOT_FOUND;
                    IoStatusBlock->Information = 0;
                    return STATUS_OBJECT_PATH_NOT_FOUND;
                }
            } else if (!xbox_translate_path(
                           xbox_path, destination, sizeof(destination))) {
                IoStatusBlock->Status = STATUS_OBJECT_PATH_NOT_FOUND;
                IoStatusBlock->Information = 0;
                return STATUS_OBJECT_PATH_NOT_FOUND;
            }
            if (!source) {
                IoStatusBlock->Status = STATUS_INVALID_HANDLE;
                IoStatusBlock->Information = 0;
                return STATUS_INVALID_HANDLE;
            }
            if (!info->ReplaceIfExists && lstat(destination, &existing) == 0) {
                IoStatusBlock->Status = STATUS_OBJECT_NAME_COLLISION;
                IoStatusBlock->Information = 0;
                return STATUS_OBJECT_NAME_COLLISION;
            }
            if (rename(source, destination) != 0) {
                NTSTATUS status = errno_to_status(errno);
                IoStatusBlock->Status = status;
                IoStatusBlock->Information = 0;
                return status;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 0;
            return STATUS_SUCCESS;
        }
        case XboxFilePositionInformation: {
            PXBOX_FILE_POSITION_INFORMATION info = (PXBOX_FILE_POSITION_INFORMATION)FileInformation;
            if (lseek(fd, (off_t)info->CurrentByteOffset.QuadPart, SEEK_SET) < 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileEndOfFileInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info = (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            if (ftruncate(fd, (off_t)info->EndOfFile.QuadPart) != 0)
                return STATUS_UNSUCCESSFUL;
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileAllocationInformation: {
            PXBOX_FILE_END_OF_FILE_INFORMATION info =
                (PXBOX_FILE_END_OF_FILE_INFORMATION)FileInformation;
            if (Length < sizeof(*info) || info->EndOfFile.QuadPart < 0) {
                IoStatusBlock->Status = STATUS_INVALID_PARAMETER;
                IoStatusBlock->Information = 0;
                return STATUS_INVALID_PARAMETER;
            }
            if (reserve_file_space(fd, (off_t)info->EndOfFile.QuadPart) != 0) {
                NTSTATUS status = errno_to_status(errno);
                IoStatusBlock->Status = status;
                IoStatusBlock->Information = 0;
                return status;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = 0;
            return STATUS_SUCCESS;
        }
        case XboxFileDispositionInformation: {
            PXBOX_FILE_DISPOSITION_INFORMATION info = (PXBOX_FILE_DISPOSITION_INFORMATION)FileInformation;
            /* POSIX: unlinking an open file removes it on last close -- this
             * matches NT "delete on close" semantics exactly. */
            if (info->DeleteFile) {
                const char* p = w32_handle_path(FileHandle);
                if (p) unlink(p);
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        }
        case XboxFileBasicInformation:
            /* Setting file times is non-essential for the game; accept it. */
            IoStatusBlock->Status = STATUS_SUCCESS;
            return STATUS_SUCCESS;
        default:
            /* stderr, not xbox_log: WARN is filtered out by default, and an
             * unimplemented info class is exactly the kind of silent gap that
             * surfaces far away. Halo's save path hits one, gets
             * STATUS_NOT_IMPLEMENTED, converts it to DOS error 317 and asserts
             * "couldn't open or create saved game file". */
            fprintf(stderr, "  [FILE] NtSetInformationFile: unhandled class %d\n",
                    (int)FileInformationClass);
            fflush(stderr);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass)
{
    if (!IoStatusBlock || !FsInformation)
        return STATUS_INVALID_PARAMETER;
    if (Length < xbox_query_fs_info_size(FsInformationClass))
        return STATUS_INFO_LENGTH_MISMATCH;

    switch (FsInformationClass) {
        case XboxFileFsSizeInformation: {
            PXBOX_FILE_FS_SIZE_INFORMATION info = (PXBOX_FILE_FS_SIZE_INFORMATION)FsInformation;
            struct statvfs vfs;
            int fd = w32_handle_fd(FileHandle);
            /* Xbox geometry, not the host's -- see the note on
             * XBOX_SECTORS_PER_CLUSTER above. */
            info->BytesPerSector = XBOX_BYTES_PER_SECTOR;
            info->SectorsPerAllocationUnit = XBOX_SECTORS_PER_CLUSTER;
            if (fd >= 0 && fstatvfs(fd, &vfs) == 0) {
                ULONGLONG cs = (ULONGLONG)info->BytesPerSector * info->SectorsPerAllocationUnit;
                ULONGLONG total = (ULONGLONG)vfs.f_blocks * vfs.f_frsize;
                ULONGLONG avail = (ULONGLONG)vfs.f_bavail * vfs.f_frsize;
                info->TotalAllocationUnits.QuadPart = total / cs;
                info->AvailableAllocationUnits.QuadPart = avail / cs;
            } else {
                info->TotalAllocationUnits.QuadPart = 1048576;
                info->AvailableAllocationUnits.QuadPart = 524288;
            }
            IoStatusBlock->Status = STATUS_SUCCESS;
            IoStatusBlock->Information = sizeof(XBOX_FILE_FS_SIZE_INFORMATION);
            return STATUS_SUCCESS;
        }
        default:
            xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE,
                "NtQueryVolumeInformationFile: unhandled class %d", FsInformationClass);
            return STATUS_NOT_IMPLEMENTED;
    }
}

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock)
{
    int fd = w32_handle_fd(FileHandle);
    if (fd >= 0) fsync(fd);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation)
{
    char host_path[MAX_PATH];
    struct stat st;

    if (!FileInformation)
        return STATUS_INVALID_PARAMETER;
    const char* xbox_path = get_xbox_path(ObjectAttributes);
    if (!xbox_path || !xbox_translate_path(xbox_path, host_path, MAX_PATH))
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (stat(host_path, &st) != 0)
        return STATUS_OBJECT_NAME_NOT_FOUND;

    unix_to_filetime(st.st_ctime, 0, &FileInformation->CreationTime);
    unix_to_filetime(st.st_atime, 0, &FileInformation->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &FileInformation->LastWriteTime);
    FileInformation->ChangeTime = FileInformation->LastWriteTime;
    FileInformation->EndOfFile.QuadPart = st.st_size;
    FileInformation->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    FileInformation->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    return STATUS_SUCCESS;
}

/* Directory enumeration state, keyed by the directory's Nt handle. */
#define MAX_DIR_CONTEXTS 64
typedef struct {
    HANDLE handle;
    DIR*   dir;
    char   pattern[64];
} DIR_CONTEXT;

static DIR_CONTEXT s_dir_contexts[MAX_DIR_CONTEXTS];
static CRITICAL_SECTION s_dir_cs;
static BOOL s_dir_cs_init = FALSE;

void xbox_dir_context_drop(HANDLE FileHandle)
{
    if (!s_dir_cs_init)
        return;

    EnterCriticalSection(&s_dir_cs);
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++) {
        DIR_CONTEXT *ctx = &s_dir_contexts[i];
        if (ctx->handle != FileHandle)
            continue;
        if (ctx->dir)
            closedir(ctx->dir);
        memset(ctx, 0, sizeof(*ctx));
    }
    LeaveCriticalSection(&s_dir_cs);
}

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan)
{
    (void)Event; (void)ApcRoutine; (void)ApcContext;
    if (!IoStatusBlock || !FileInformation)
        return STATUS_INVALID_PARAMETER;
    IoStatusBlock->Information = 0;
    if (FileInformationClass != XboxFileDirectoryInformation) {
        IoStatusBlock->Status = STATUS_INVALID_INFO_CLASS;
        return STATUS_INVALID_INFO_CLASS;
    }

    if (!s_dir_cs_init) { InitializeCriticalSection(&s_dir_cs); s_dir_cs_init = TRUE; }
    EnterCriticalSection(&s_dir_cs);

    /* Locate or create the per-handle enumeration context. */
    DIR_CONTEXT* ctx = NULL;
    for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
        if (s_dir_contexts[i].handle == FileHandle) { ctx = &s_dir_contexts[i]; break; }
    if (!ctx) {
        for (int i = 0; i < MAX_DIR_CONTEXTS; i++)
            if (s_dir_contexts[i].handle == NULL) { ctx = &s_dir_contexts[i]; break; }
        if (!ctx) { LeaveCriticalSection(&s_dir_cs); return STATUS_INSUFFICIENT_RESOURCES; }
        ctx->handle = FileHandle;
        ctx->dir = NULL;
    }

    if (RestartScan || ctx->dir == NULL) {
        if (ctx->dir) { closedir(ctx->dir); ctx->dir = NULL; }
        const char* dpath = w32_handle_path(FileHandle);
        if (!dpath) { LeaveCriticalSection(&s_dir_cs); return STATUS_UNSUCCESSFUL; }
        ctx->dir = opendir(dpath);
        if (!ctx->dir) {
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        if (FileName && FileName->Buffer && FileName->Length > 0) {
            USHORT n = FileName->Length;
            if (n >= sizeof(ctx->pattern)) n = sizeof(ctx->pattern) - 1;
            memcpy(ctx->pattern, FileName->Buffer, n);
            ctx->pattern[n] = '\0';
        } else {
            strcpy(ctx->pattern, "*");
        }
    }

    /* Advance to the next entry matching the search pattern. */
    struct dirent* de;
    const char* dpath = w32_handle_path(FileHandle);
    struct stat st;
    for (;;) {
        de = readdir(ctx->dir);
        if (!de) {
            closedir(ctx->dir);
            ctx->dir = NULL;
            ctx->handle = NULL;
            LeaveCriticalSection(&s_dir_cs);
            IoStatusBlock->Status = STATUS_NO_MORE_FILES;
            return STATUS_NO_MORE_FILES;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;
        if (fnmatch(ctx->pattern, de->d_name, FNM_CASEFOLD) == 0)
            break;
    }

    char full[MAX_PATH];
    snprintf(full, sizeof(full), "%s/%s", dpath ? dpath : ".", de->d_name);
    if (stat(full, &st) != 0)
        memset(&st, 0, sizeof(st));
    LeaveCriticalSection(&s_dir_cs);

    PXBOX_FILE_DIRECTORY_INFORMATION entry = (PXBOX_FILE_DIRECTORY_INFORMATION)FileInformation;
    memset(entry, 0, Length);

    int name_len = (int)strlen(de->d_name);
    entry->NextEntryOffset = 0;
    entry->FileIndex = 0;
    unix_to_filetime(st.st_ctime, 0, &entry->CreationTime);
    unix_to_filetime(st.st_atime, 0, &entry->LastAccessTime);
    unix_to_filetime(st.st_mtime, 0, &entry->LastWriteTime);
    entry->ChangeTime = entry->LastWriteTime;
    entry->EndOfFile.QuadPart = st.st_size;
    entry->AllocationSize.QuadPart = (st.st_size + 4095) & ~4095LL;
    entry->FileAttributes = mode_to_xbox_attrs(st.st_mode);
    entry->FileNameLength = name_len;

    ULONG header_size = (ULONG)((ULONG_PTR)&((PXBOX_FILE_DIRECTORY_INFORMATION)0)->FileName);
    if (name_len > 0 && (header_size + (ULONG)name_len) <= Length)
        memcpy(entry->FileName, de->d_name, name_len);
    IoStatusBlock->Status = STATUS_SUCCESS;
    IoStatusBlock->Information = header_size + name_len;
    return STATUS_SUCCESS;
}

#endif /* _WIN32 */

/* ======================================================================== */
/* ====================  Platform-independent  ============================ */
/* ======================================================================== */

NTSTATUS __stdcall xbox_NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG ShareAccess, ULONG OpenOptions)
{
    /* NtOpenFile is NtCreateFile with FILE_OPEN disposition */
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes,
        IoStatusBlock, NULL, 0, ShareAccess, XBOX_FILE_OPEN, OpenOptions);
}

NTSTATUS __stdcall xbox_IoCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG Disposition, ULONG CreateOptions, ULONG Options)
{
    (void)Options;
    return xbox_NtCreateFile(FileHandle, DesiredAccess, ObjectAttributes, IoStatusBlock,
        AllocationSize, FileAttributes, ShareAccess, Disposition, CreateOptions);
}

NTSTATUS __stdcall xbox_NtFsControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG FsControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtFsControlFile(0x%X) - stub", FsControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength)
{
    (void)FileHandle; (void)Event; (void)ApcRoutine; (void)ApcContext;
    (void)InputBuffer; (void)InputBufferLength; (void)OutputBuffer; (void)OutputBufferLength;
    xbox_log(XBOX_LOG_WARN, XBOX_LOG_FILE, "NtDeviceIoControlFile(0x%X) - stub", IoControlCode);
    if (IoStatusBlock) {
        IoStatusBlock->Status = STATUS_NOT_IMPLEMENTED;
        IoStatusBlock->Information = 0;
    }
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS __stdcall xbox_NtOpenSymbolicLinkObject(
    PHANDLE LinkHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes)
{
    /*
     * Xbox uses symbolic links for drive-letter mapping (D: -> \Device\CdRom0).
     * Path translation handles this transparently, so return a dummy handle.
     */
    if (LinkHandle)
        *LinkHandle = (HANDLE)(ULONG_PTR)0xDEAD0001;
    XBOX_TRACE(XBOX_LOG_FILE, "NtOpenSymbolicLinkObject(%s) - stub",
        get_xbox_path(ObjectAttributes) ? get_xbox_path(ObjectAttributes) : "?");
    return STATUS_SUCCESS;
}

NTSTATUS __stdcall xbox_NtQuerySymbolicLinkObject(
    HANDLE LinkHandle, PXBOX_ANSI_STRING LinkTarget, PULONG ReturnedLength)
{
    (void)LinkHandle;
    const char* target = "\\Device\\CdRom0";
    if (LinkTarget && LinkTarget->Buffer) {
        USHORT len = (USHORT)strlen(target);
        if (len < LinkTarget->MaximumLength) {
            memcpy(LinkTarget->Buffer, target, len + 1);
            LinkTarget->Length = len;
        }
    }
    if (ReturnedLength)
        *ReturnedLength = (ULONG)strlen(target);
    return STATUS_SUCCESS;
}
