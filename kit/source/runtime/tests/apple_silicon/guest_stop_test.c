/* Stopping the guest (platform/guest_stop.h, kernel_bridge.c). Synthetic guest routines run on the threads
 * the kernel bridge gives them and block in the ways a title's threads do. No game code is involved.
 *   guest_stop_test threads | saves | stuck-save */
#include "kernel/kernel.h"
#include "kernel/xbox_memory_layout.h"
#include "platform/guest_stop.h"
#include "platform/posix_mmio.h"
#include "platform/win32_compat.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

typedef void (*guest_fn)(void);
guest_fn recomp_lookup_kernel(uint32_t address);
void ma2_xact_on_free(uint32_t address, uint32_t size) { (void)address; (void)size; }

extern RECOMP_TLS uint32_t g_esp, g_eax, g_ecx;
extern ptrdiff_t g_xbox_mem_offset;
#define MEM32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

enum { THUNKS = 0x100000, DATA = 0x101000, EVENT = DATA, LOCK = DATA + 0x20, FOREVER = DATA + 0x60,
       TICK = DATA + 0x70, HANDLES = DATA + 0x80, SCRATCH = DATA + 0x100 };
enum { CREATE_THREAD, CREATE_EVENT, WAIT_ONE, WAIT_MANY, DELAY, ENTER, LEAVE, INIT_LOCK, RAISE, LOWER, CALLS };
static const uint32_t ordinals[CALLS] = {255, 189, 233, 235, 99, 277, 294, 291, 160, 161};

/* A lifted call: stdcall arguments right to left, then the return address. */
static uint32_t kernel(unsigned slot, unsigned count, const uint32_t *arguments)
{
    while (count) { g_esp -= 4; MEM32(g_esp) = arguments[--count]; }
    g_esp -= 4; MEM32(g_esp) = 0;
    recomp_lookup_kernel(0xFE000000u + slot * 4)();
    return g_eax;
}
#define KERNEL(slot, ...) kernel(slot, sizeof((uint32_t[]){__VA_ARGS__}) / 4, (uint32_t[]){__VA_ARGS__})

static atomic_int ready, holding, returned, at_raised_irql, finished_raised, ran_suspended;

/* None of these gets past its blocking call in a normal run; `returned` counts any that do. */
static void wait_forever(void)
{
    ++ready;
    KERNEL(WAIT_ONE, MEM32(EVENT), 0, 0);
    ++returned;
}
static void wait_many_forever(void)
{
    ++ready;
    KERNEL(WAIT_MANY, 1, HANDLES, 1, 1, 0, 0);
    ++returned;
}
static void sleep_for_an_hour(void)
{
    ++ready;
    KERNEL(DELAY, 0, 0, FOREVER);
    ++returned;
}
static void hold_lock(void)
{
    KERNEL(ENTER, LOCK);
    KERNEL(ENTER, LOCK);
    ++holding;
    wait_forever();
}
static void queue_on_lock(void)
{
    while (!holding) KERNEL(DELAY, 0, 0, TICK);
    ++ready;
    KERNEL(ENTER, LOCK);
    ++returned;
}
/* Must only ever be stopped back at passive level. */
static void raise_and_lower(void)
{
    ++ready;
    for (;;) {
        at_raised_irql = 1;
        g_ecx = 2; kernel(RAISE, 0, NULL);
        for (int i = 0; i < 5; ++i) KERNEL(DELAY, 0, 0, TICK);
        at_raised_irql = 0;
        g_ecx = 0; kernel(LOWER, 0, NULL);
    }
}
static void never_resumed(void) { ++ran_suspended; }

static const guest_fn workers[] = {wait_forever, wait_many_forever, sleep_for_an_hour, hold_lock,
                                   queue_on_lock, raise_and_lower};
enum { WORKERS = sizeof(workers) / sizeof(workers[0]), GAME = 0x200000, WORKER = 0x200100, SUSPENDED = 0x200200 };

static void create_thread(uint32_t routine, uint32_t suspended)
{
    KERNEL(CREATE_THREAD, SCRATCH, 0, 0, 0, 0, 0, 0, suspended, 0, routine);
}

/* The title's main routine: runs inside the first PsCreateSystemThreadEx, as MechAssault 2's does. */
static void game(void)
{
    KERNEL(CREATE_EVENT, EVENT, 0, 0, 0);
    MEM32(HANDLES) = MEM32(EVENT);
    KERNEL(INIT_LOCK, LOCK);
    for (uint32_t i = 0; i < WORKERS; ++i) create_thread(WORKER + i, 0);
    create_thread(SUSPENDED, 1);
    for (;;) KERNEL(DELAY, 0, 0, TICK);
}

guest_fn recomp_lookup(uint32_t address)
{
    if (address == GAME) return game;
    if (address == SUSPENDED) return never_resumed;
    if (address >= WORKER && address < WORKER + WORKERS) return workers[address - WORKER];
    return NULL;
}
guest_fn recomp_lookup_manual(uint32_t address) { (void)address; return NULL; }

static jmp_buf exit_jump;
static void exit_handler(UINT code, PVOID context) { *(volatile UINT *)context = code; longjmp(exit_jump, 1); }

static void fault_handler(int signal_number, siginfo_t *info, void *context)
{
    if (!xbox_PosixMmioFault(context, info->si_addr)) _exit(80 + signal_number);
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }
static void put_interval(uint32_t va, int64_t ms)
{
    uint64_t ticks = (uint64_t)(-ms * 10000);
    MEM32(va) = (uint32_t)ticks; MEM32(va + 4) = (uint32_t)(ticks >> 32);
}

static void *request_when_blocked(void *unused)
{
    (void)unused;
    while (ready < WORKERS) usleep(1000);
    usleep(150000);                 /* let each reach its blocking call, several polls deep */
    if (returned) fprintf(stderr, "a worker returned before the stop\n");
    xbox_GuestStopRequest();
    return NULL;
}

static int test_threads(void)
{
    uint8_t xbe[0x1000] = {0};
    put32(xbe + 0x104, XBOX_BASE_ADDRESS);
    put32(xbe + 0x108, sizeof(xbe));
    put32(xbe + 0x11c, 1);
    put32(xbe + 0x120, XBOX_BASE_ADDRESS + 0x180);
    put32(xbe + 0x180, 4);
    put32(xbe + 0x184, 0x200000);
    put32(xbe + 0x188, 0x1000);
    put32(xbe + 0x18c, 0x300);
    put32(xbe + 0x190, 4);
    struct sigaction action = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGSEGV);
    sigaddset(&action.sa_mask, SIGBUS);
    CHECK(sigaction(SIGSEGV, &action, NULL) == 0 && sigaction(SIGBUS, &action, NULL) == 0);
    CHECK(xbox_PosixMmioStart());
    CHECK(xbox_MemoryLayoutInit(xbe, sizeof(xbe)));
    CHECK(xbox_PosixMmioAttach(NULL) && xbox_PosixMmioRegisterThread());

    for (unsigned i = 0; i < CALLS; ++i) MEM32(THUNKS + i * 4) = 0x80000000u | ordinals[i];
    put_interval(FOREVER, 3600 * 1000);
    put_interval(TICK, 1);
    xbox_kernel_set_thunk_address(THUNKS, CALLS);
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP;

    pthread_t requester;
    CHECK(pthread_create(&requester, NULL, request_when_blocked, NULL) == 0);
    volatile UINT code = 99;        /* read after the longjmp */
    if (!setjmp(exit_jump)) {
        Win32CompatSetExitProcessHandler(exit_handler, (PVOID)&code);
        xbox_kernel_set_game_thread_stop(1);
        create_thread(GAME, 0);
        CHECK(!"the game routine returned");
    }
    ULONGLONG start = GetTickCount64();
    xbox_kernel_set_game_thread_stop(0);
    Win32CompatSetExitProcessHandler(NULL, NULL);
    CHECK(code == 0 && xbox_GuestStopRequested());
    CHECK(pthread_join(requester, NULL) == 0);

    CHECK(xbox_GuestStopJoinWorkers(2000));
    fprintf(stderr, "workers stopped in %llu ms\n", (unsigned long long)(GetTickCount64() - start));
    CHECK(GetTickCount64() - start < 1000);
    CHECK(!returned && !at_raised_irql && !ran_suspended);
    CHECK(!xbox_GuestWorkerEnter());

    /* This thread's own waits work again: teardown relies on them. */
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
    CHECK(WaitForSingleObject(event, 120) == WAIT_TIMEOUT);
    CloseHandle(event);

    /* Nothing of the guest is left to hold any of this up. */
    CHECK(xbox_kernel_bridge_quiesce());
    CHECK(xbox_PosixMmioUnregisterThread() && xbox_PosixMmioSealProducers());
    CHECK(xbox_PosixMmioBeginShutdown() && xbox_PosixMmioStop());
    CHECK(xbox_MemoryLayoutShutdownChecked());
    return 0;
}

static HANDLE open_file(const char *path, ACCESS_MASK access, ULONG disposition)
{
    XBOX_ANSI_STRING name = {.Length = (USHORT)strlen(path), .MaximumLength = (USHORT)strlen(path),
                             .Buffer = (char *)path};
    XBOX_OBJECT_ATTRIBUTES attributes = {.ObjectName = &name};
    XBOX_IO_STATUS_BLOCK status;
    HANDLE file = NULL;
    return xbox_NtCreateFile(&file, access, &attributes, &status, NULL, 0, 0, disposition, 0) == 0 ? file : NULL;
}

static int test_saves(int stuck)
{
    char root[] = "/tmp/ma2-guest-stop-XXXXXX";
    CHECK(mkdtemp(root));
    xbox_path_init(root, root);
    HANDLE cache = open_file("Z:\\cache.bin", XBOX_GENERIC_WRITE, XBOX_FILE_OVERWRITE_IF);
    HANDLE save = open_file("U:\\save.bin", XBOX_GENERIC_WRITE, XBOX_FILE_OVERWRITE_IF);
    CHECK(cache && save);
    CHECK(!open_file("U:\\missing\\save.bin", XBOX_GENERIC_WRITE, XBOX_FILE_OVERWRITE_IF));
    CHECK(!xbox_GuestStopDue());

    ULONGLONG start = GetTickCount64();
    xbox_GuestStopRequest();
    if (stuck) {
        while (!xbox_GuestStopDue() && GetTickCount64() - start < 4000) usleep(5000);
        ULONGLONG waited = GetTickCount64() - start;
        CHECK(waited >= 1900 && waited < 2500);
    } else {
        usleep(400000);
        CHECK(!xbox_GuestStopDue());        /* still open */
        HANDLE again = NULL;
        CHECK(DuplicateHandle(GetCurrentProcess(), save, GetCurrentProcess(), &again, 0, FALSE,
                              DUPLICATE_SAME_ACCESS));
        CHECK(xbox_NtClose(save) == 0);
        usleep(300000);
        CHECK(!xbox_GuestStopDue());        /* the second handle holds it */
        CHECK(xbox_NtClose(again) == 0);
        CHECK(!xbox_GuestStopDue());        /* the save's next file may follow */
        HANDLE read = open_file("U:\\save.bin", XBOX_GENERIC_READ, XBOX_FILE_OPEN);
        CHECK(read);
        usleep(300000);
        CHECK(xbox_GuestStopDue());         /* neither a save being read nor the cache counts */
        xbox_NtClose(read);
        save = NULL;
    }
    if (save) xbox_NtClose(save);
    xbox_NtClose(cache);
    char command[128];
    snprintf(command, sizeof(command), "/bin/rm -rf '%s'", root);
    return system(command) != 0;
}

int main(int argc, char **argv)
{
#if !defined(__aarch64__)
    (void)argc; (void)argv;
    return 77;
#else
    CHECK(argc == 2);
    if (!strcmp(argv[1], "threads")) return test_threads();
    if (!strcmp(argv[1], "saves")) return test_saves(0);
    if (!strcmp(argv[1], "stuck-save")) return test_saves(1);
    return 2;
#endif
}
