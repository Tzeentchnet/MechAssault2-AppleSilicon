/* macOS stall watch (2026-12-15).
 *
 * A cold 180 s acceptance sample had two ~90 ms frame intervals, each with an audio underrun burst,
 * while the DSP thread kept up: something stopped the whole process, and the logs could not say
 * what. The Windows hitch sampler (nv2a_pb_exec.c, RECOMP_HITCH) suspends threads and prints their
 * stacks; this is the macOS counterpart, on by default under RECOMP_PERF (RECOMP_STALL_WATCH=0 off).
 *
 * A watcher thread (user-interactive QoS, so it keeps running when the game's threads do not) wakes
 * every 5 ms. Every other wake it records each thread's CPU time in a short ring. Once 60% of the
 * limit has passed without a flip it samples every thread's run state on each wake and the stacks of
 * the named threads (the first and the latest sample); waiting for the whole limit missed intervals
 * that ended within one poll of it. When a flip lands after the limit it writes
 *   [STALL] interval=ms ... process and system counters over the interval
 *   [STALL-T] name tid cpu=ms states R/W/U/S=... first: pc lr frames... last: ...
 * CPU time is measured from the last snapshot before the stall began to the first after it ended.
 * A thread that used no CPU and sat in W (waiting) was blocked; R with little CPU means it was
 * runnable but not scheduled; a watcher gap near the interval means the whole system stalled.
 * Addresses are image+offset (resolve with atos -o <image> -l <base>; the bases are printed once).
 *
 * The limit is 50 ms (the acceptance bar); RECOMP_STALL_WATCH=<ms>, 10 or more, sets another one.
 *
 * Thread names: the role hook (pc_cpu_topo.h) is not installed on Apple (no pc_cpu_topo_init), so
 * this file installs one that names each registered thread "ma2.<role>". */
#include "apple_stall_watch.h"
#include "../platform/pc_cpu_topo.h"

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif

enum {
    SW_THREADS = 160,     /* threads tracked per snapshot */
    SW_RING = 24,         /* CPU snapshots kept (10 ms apart: 240 ms of history) */
    SW_FRAMES = 8,        /* return addresses from the frame-pointer chain */
    SW_POLL_MS = 5,
    SW_STALL_MS = 50,
    SW_MAX_CAPTURE_MS = 2000,
    SW_MAX_REPORTS = 400,
};

typedef struct {
    uint64_t tid;
    uint64_t cpu_ns;
} SwCpu;

typedef struct {
    uint64_t at_ns;
    unsigned count;
    integer_t faults, pageins, csw;
    uint64_t compressions, decompressions, swapins, host_pageins;
    SwCpu threads[SW_THREADS];
} SwSnapshot;

typedef struct {
    uint64_t pc, lr, frames[SW_FRAMES];
    unsigned depth;
    int valid;
} SwStack;

typedef struct {
    uint64_t tid;
    char name[64];
    unsigned states[4];   /* R, W, U (uninterruptible), S (stopped) */
    SwStack first, last;
} SwThread;

static struct {
    _Atomic uint64_t last_flip_ns;
    _Atomic uint64_t flips;
    uint64_t limit_ns;          /* the shortest interval to report; set by the first flip */
    _Atomic uint64_t slow_ns;   /* the latest flip interval of limit_ns or more */
    _Atomic unsigned reports;
    int started;
    thread_t self;
    uint64_t main_tid;
    SwSnapshot ring[SW_RING];
    unsigned ring_next, ring_count;
    SwSnapshot end;
    SwThread capture[SW_THREADS];
    unsigned capture_count;
    /* last report, for the test hook */
    SwCpu last_cpu[SW_THREADS];
    unsigned last_cpu_count;
    pthread_mutex_t last_lock;
} s_sw = {.last_lock = PTHREAD_MUTEX_INITIALIZER};

static uint64_t sw_now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void sw_role_enter(int role)
{
    char name[32];
    snprintf(name, sizeof name, "ma2.%s", pc_thread_role_name(role));
    pthread_setname_np(name);
}

static void sw_role_leave(void)
{
}

__attribute__((constructor)) static void sw_install(void)
{
    /* Constructors run on the main thread. */
    pthread_threadid_np(NULL, &s_sw.main_tid);
    if (!pc_cpu_topo_api.role_enter) {
        pc_cpu_topo_api.role_enter = sw_role_enter;
        pc_cpu_topo_api.role_leave = sw_role_leave;
    }
}

static uint64_t sw_strip(uint64_t address)
{
#if __has_feature(ptrauth_calls)
    return (uint64_t)ptrauth_strip((void *)address, ptrauth_key_return_address);
#else
    return address & 0x0000FFFFFFFFFFFFull;
#endif
}

/* Thread id, CPU time, run state and name. 0 when the thread is gone. */
static int sw_thread_info(thread_t port, uint64_t *tid, uint64_t *cpu_ns, int *state, char *name, size_t name_size)
{
    thread_identifier_info_data_t ident;
    mach_msg_type_number_t count = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(port, THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &count) != KERN_SUCCESS) return 0;
    thread_extended_info_data_t ext;
    count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(port, THREAD_EXTENDED_INFO, (thread_info_t)&ext, &count) != KERN_SUCCESS) return 0;
    *tid = ident.thread_id;
    *cpu_ns = ext.pth_user_time + ext.pth_system_time;
    if (state) *state = ext.pth_run_state;
    if (name) snprintf(name, name_size, "%s", ext.pth_name);
    return 1;
}

static void sw_counters(SwSnapshot *snap)
{
    task_events_info_data_t events;
    mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&events, &count) == KERN_SUCCESS) {
        snap->faults = events.faults;
        snap->pageins = events.pageins;
        snap->csw = events.csw;
    }
    vm_statistics64_data_t vm;
    count = HOST_VM_INFO64_COUNT;
    mach_port_t host = mach_host_self();
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &count) == KERN_SUCCESS) {
        snap->compressions = vm.compressions;
        snap->decompressions = vm.decompressions;
        snap->swapins = vm.swapins;
        snap->host_pageins = vm.pageins;
    }
    mach_port_deallocate(mach_task_self(), host);
}

/* Frame-pointer walk of a suspended thread, inside its stack [bottom, top). No allocation, no
 * locks: the thread may hold any of them. */
static void sw_stack(thread_t port, uint64_t bottom, uint64_t top, SwStack *out)
{
    memset(out, 0, sizeof *out);
#if defined(__arm64__)
    arm_thread_state64_t ts;
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&ts, &count) != KERN_SUCCESS) return;
    out->pc = sw_strip((uint64_t)arm_thread_state64_get_pc(ts));
    out->lr = sw_strip((uint64_t)arm_thread_state64_get_lr(ts));
    uint64_t fp = (uint64_t)arm_thread_state64_get_fp(ts);
    while (out->depth < SW_FRAMES && fp && !(fp & 7) && fp >= bottom && fp + 16 <= top) {
        const uint64_t *frame = (const uint64_t *)(uintptr_t)fp;
        uint64_t next = frame[0], ret = sw_strip(frame[1]);
        if (!ret) break;
        out->frames[out->depth++] = ret;
        if (next <= fp) break;
        fp = next;
    }
#else
    (void)port;
    (void)bottom;
    (void)top;
#endif
    out->valid = 1;
}

static SwThread *sw_capture_slot(uint64_t tid)
{
    for (unsigned i = 0; i < s_sw.capture_count; ++i)
        if (s_sw.capture[i].tid == tid) return &s_sw.capture[i];
    if (s_sw.capture_count >= SW_THREADS) return NULL;
    SwThread *slot = &s_sw.capture[s_sw.capture_count++];
    memset(slot, 0, sizeof *slot);
    slot->tid = tid;
    return slot;
}

/* One pass over the task's threads: CPU times into snap (may be NULL); while capturing, run states
 * and the named threads' stacks. */
static void sw_pass(SwSnapshot *snap, int capturing)
{
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
    if (snap) {
        snap->at_ns = sw_now_ns();
        snap->count = 0;
        sw_counters(snap);
    }
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_t port = threads[i];
        uint64_t tid = 0, cpu = 0;
        int state = 0;
        char name[64] = "";
        if (port != s_sw.self && sw_thread_info(port, &tid, &cpu, &state, name, sizeof name)) {
            if (snap && snap->count < SW_THREADS) snap->threads[snap->count++] = (SwCpu){tid, cpu};
            SwThread *slot = capturing ? sw_capture_slot(tid) : NULL;
            if (slot) {
                if (!slot->name[0]) {
                    if (name[0]) snprintf(slot->name, sizeof slot->name, "%s", name);
                    else if (tid == s_sw.main_tid) snprintf(slot->name, sizeof slot->name, "main");
                }
                int index = state == TH_STATE_RUNNING ? 0 : state == TH_STATE_WAITING ? 1
                          : state == TH_STATE_UNINTERRUPTIBLE ? 2 : 3;
                slot->states[index]++;
                /* Stacks of the threads that matter: ours (ma2.*) and the main thread. */
                if (!strncmp(slot->name, "ma2.", 4) || tid == s_sw.main_tid) {
                    /* Stack bounds first: pthread_from_mach_thread_np takes the thread-list lock,
                     * which the suspended thread could hold. */
                    pthread_t thread = pthread_from_mach_thread_np(port);
                    uint64_t top = thread ? (uint64_t)(uintptr_t)pthread_get_stackaddr_np(thread) : 0;
                    uint64_t bottom = thread ? top - pthread_get_stacksize_np(thread) : 0;
                    SwStack stack;
                    if (thread_suspend(port) == KERN_SUCCESS) {
                        sw_stack(port, bottom, top, &stack);
                        thread_resume(port);
                        if (!slot->first.valid) slot->first = stack;
                        slot->last = stack;
                    }
                }
            }
        }
        mach_port_deallocate(mach_task_self(), port);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(thread_t));
}

static void sw_format_address(char *out, size_t size, uint64_t address)
{
    Dl_info info;
    if (address && dladdr((const void *)(uintptr_t)address, &info) && info.dli_fbase) {
        const char *base = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
        base = base ? base + 1 : info.dli_fname ? info.dli_fname : "?";
        if (info.dli_sname && info.dli_saddr)
            snprintf(out, size, " %s+0x%llx(%s+%llu)", base,
                     (unsigned long long)(address - (uint64_t)(uintptr_t)info.dli_fbase), info.dli_sname,
                     (unsigned long long)(address - (uint64_t)(uintptr_t)info.dli_saddr));
        else
            snprintf(out, size, " %s+0x%llx", base,
                     (unsigned long long)(address - (uint64_t)(uintptr_t)info.dli_fbase));
    } else {
        snprintf(out, size, " 0x%llx", (unsigned long long)address);
    }
}

static void sw_format_stack(char *out, size_t size, const char *label, const SwStack *stack)
{
    size_t used = (size_t)snprintf(out, size, " %s:", label);
    char part[192];
    sw_format_address(part, sizeof part, stack->pc);
    used += (size_t)snprintf(out + used, used < size ? size - used : 0, "%s", part);
    sw_format_address(part, sizeof part, stack->lr);
    used += (size_t)snprintf(out + used, used < size ? size - used : 0, " lr%s", part);
    for (unsigned i = 0; i < stack->depth && used < size; ++i) {
        sw_format_address(part, sizeof part, stack->frames[i]);
        used += (size_t)snprintf(out + used, size - used, "%s", part);
    }
}

static uint64_t sw_cpu_of(const SwSnapshot *snap, uint64_t tid, int *found)
{
    for (unsigned i = 0; i < snap->count; ++i)
        if (snap->threads[i].tid == tid) { *found = 1; return snap->threads[i].cpu_ns; }
    *found = 0;
    return 0;
}

static void sw_report(const SwSnapshot *before, const SwSnapshot *after, double interval_ms, double since_s,
                      unsigned polls, double watcher_gap_ms, int ongoing)
{
    static int images_printed;
    if (!images_printed) {
        images_printed = 1;
        Dl_info info;
        if (dladdr((const void *)&sw_report, &info) && info.dli_fbase) {
            const char *base = info.dli_fname ? strrchr(info.dli_fname, '/') : NULL;
            fprintf(stderr, "[STALL] image %s base=0x%llx (atos -o <image> -l <base> <address>)\n",
                    base ? base + 1 : "?", (unsigned long long)(uintptr_t)info.dli_fbase);
        }
    }
    double window_ms = (double)(after->at_ns - before->at_ns) / 1e6;
    uint64_t process_cpu = 0;
    for (unsigned i = 0; i < after->count; ++i) {
        int found = 0;
        uint64_t was = sw_cpu_of(before, after->threads[i].tid, &found);
        process_cpu += after->threads[i].cpu_ns - (found ? was : 0);
    }
    fprintf(stderr,
            "[STALL] interval=%.1fms%s at=%.3fs window=%.1fms polls=%u watcher-gap=%.1fms process-cpu=%.1fms "
            "faults=+%d pageins=+%d csw=+%d host: compressions=+%llu decompressions=+%llu swapins=+%llu "
            "pageins=+%llu\n",
            interval_ms, ongoing ? " (still waiting)" : "", since_s, window_ms, polls, watcher_gap_ms,
            process_cpu / 1e6, after->faults - before->faults, after->pageins - before->pageins,
            after->csw - before->csw, (unsigned long long)(after->compressions - before->compressions),
            (unsigned long long)(after->decompressions - before->decompressions),
            (unsigned long long)(after->swapins - before->swapins),
            (unsigned long long)(after->host_pageins - before->host_pageins));

    pthread_mutex_lock(&s_sw.last_lock);
    s_sw.last_cpu_count = 0;
    for (unsigned i = 0; i < s_sw.capture_count; ++i) {
        const SwThread *t = &s_sw.capture[i];
        int found_before = 0, found_after = 0;
        uint64_t was = sw_cpu_of(before, t->tid, &found_before);
        uint64_t now = sw_cpu_of(after, t->tid, &found_after);
        double cpu_ms = found_after ? (double)(now - (found_before ? was : 0)) / 1e6 : 0.0;
        if (s_sw.last_cpu_count < SW_THREADS) s_sw.last_cpu[s_sw.last_cpu_count++] = (SwCpu){t->tid, (uint64_t)(cpu_ms * 1e6)};
        /* Named threads always; others only when they ran or were runnable. */
        int named = t->name[0] != 0;
        if (!named && cpu_ms < 2.0 && !t->states[0] && !t->states[2]) continue;
        char line[2048];
        size_t used = (size_t)snprintf(line, sizeof line, "[STALL-T] %s tid=%llu cpu=%.1fms R/W/U/S=%u/%u/%u/%u",
                                       named ? t->name : "?", (unsigned long long)t->tid, cpu_ms, t->states[0],
                                       t->states[1], t->states[2], t->states[3]);
        if (t->first.valid && used < sizeof line)
            sw_format_stack(line + used, sizeof line - used, "first", &t->first);
        used = strlen(line);
        if (t->last.valid && polls > 1 && used < sizeof line)
            sw_format_stack(line + used, sizeof line - used, "last", &t->last);
        fprintf(stderr, "%s\n", line);
    }
    pthread_mutex_unlock(&s_sw.last_lock);
    atomic_fetch_add(&s_sw.reports, 1);
}

static const SwSnapshot *sw_snapshot_before(uint64_t at_ns)
{
    const SwSnapshot *best = NULL;
    for (unsigned i = 0; i < s_sw.ring_count; ++i) {
        const SwSnapshot *snap = &s_sw.ring[i];
        if (snap->at_ns <= at_ns && (!best || snap->at_ns > best->at_ns)) best = snap;
    }
    return best;
}

static void *sw_main(void *unused)
{
    (void)unused;
    s_sw.self = mach_thread_self();
    pthread_setname_np("ma2.stall-watch");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t start_ns = sw_now_ns(), previous_wake = 0;
    uint64_t capture_flips = 0, capture_since = 0, capture_flip_ns = 0;
    unsigned wake = 0, polls = 0;
    double watcher_gap = 0;
    int capturing = 0;
    const SwSnapshot *before = NULL;
    for (;;) {
        struct timespec pause = {0, SW_POLL_MS * 1000000L};
        nanosleep(&pause, NULL);
        uint64_t now = sw_now_ns();
        double gap = previous_wake ? (double)(now - previous_wake) / 1e6 : 0;
        previous_wake = now;
        uint64_t flips = atomic_load(&s_sw.flips), last = atomic_load(&s_sw.last_flip_ns);
        if (!last) continue;
        if (capturing) {
            if (gap > watcher_gap) watcher_gap = gap;
            int landed = flips != capture_flips;
            int too_long = (now - capture_since) / 1000000ull >= SW_MAX_CAPTURE_MS;
            if (landed || too_long) {
                sw_pass(&s_sw.end, 0);
                uint64_t slow = atomic_exchange(&s_sw.slow_ns, 0);
                double interval = landed ? (double)slow / 1e6 : (double)(now - capture_flip_ns) / 1e6;
                /* No slow interval: the flip landed after sampling began but within the limit. */
                if ((slow || !landed) && atomic_load(&s_sw.reports) < SW_MAX_REPORTS)
                    sw_report(before, &s_sw.end, interval, (double)(capture_flip_ns - start_ns) / 1e9, polls,
                              watcher_gap, !landed);
                capturing = 0;
                if (!landed) {
                    /* Wait for a flip before watching again (a load or a pause). */
                    while (atomic_load(&s_sw.flips) == capture_flips) nanosleep(&pause, NULL);
                }
                continue;
            }
            sw_pass(NULL, 1);
            polls++;
            continue;
        }
        if (now > last && now - last >= s_sw.limit_ns / 10 * 6) {
            before = sw_snapshot_before(last);
            if (!before) continue;   /* no snapshot from before the stall (just started) */
            atomic_store(&s_sw.slow_ns, 0);
            if (atomic_load(&s_sw.flips) != flips) continue;   /* it landed just now */
            capturing = 1;
            capture_flips = flips;
            capture_flip_ns = last;
            capture_since = now;
            s_sw.capture_count = 0;
            watcher_gap = gap;
            polls = 1;
            sw_pass(NULL, 1);
            continue;
        }
        if (wake++ & 1) continue;
        SwSnapshot *snap = &s_sw.ring[s_sw.ring_next];
        s_sw.ring_next = (s_sw.ring_next + 1) % SW_RING;
        if (s_sw.ring_count < SW_RING) s_sw.ring_count++;
        sw_pass(snap, 0);
    }
    return NULL;
}

void apple_stall_watch_flip(void)
{
    uint64_t now = sw_now_ns();
    uint64_t previous = atomic_exchange(&s_sw.last_flip_ns, now);
    if (previous && s_sw.limit_ns && now - previous >= s_sw.limit_ns) atomic_store(&s_sw.slow_ns, now - previous);
    atomic_fetch_add(&s_sw.flips, 1);
    if (!s_sw.started) {
        s_sw.started = 1;
        const char *setting = getenv("RECOMP_STALL_WATCH");
        if (setting && *setting == '0') {
            fprintf(stderr, "[STALL] watch off (RECOMP_STALL_WATCH=0)\n");
            return;
        }
        int limit_ms = setting ? atoi(setting) : 0;
        if (limit_ms < 2 * SW_POLL_MS) limit_ms = SW_STALL_MS;
        s_sw.limit_ns = (uint64_t)limit_ms * 1000000ull;
        pthread_t thread;
        if (pthread_create(&thread, NULL, sw_main, NULL) == 0) {
            pthread_detach(thread);
            fprintf(stderr, "[STALL] watching for frame intervals over %d ms\n", limit_ms);
        }
    }
}

unsigned apple_stall_watch_reports(void)
{
    return atomic_load(&s_sw.reports);
}

double apple_stall_watch_last_cpu_ms(uint64_t thread_id)
{
    double result = -1;
    pthread_mutex_lock(&s_sw.last_lock);
    for (unsigned i = 0; i < s_sw.last_cpu_count; ++i)
        if (s_sw.last_cpu[i].tid == thread_id) result = (double)s_sw.last_cpu[i].cpu_ns / 1e6;
    pthread_mutex_unlock(&s_sw.last_lock);
    return result;
}
