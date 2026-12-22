/* 12-04 rt-tests-2: the GPU device-lost recovery state machine (kit/source/runtime/src/kernel/nv2a_gpu_recovery.h).
 * After a TDR, a driver update or a removed GPU the renderer recreates its device. This checks, on a manual clock:
 * which HRESULTs count as a lost device, one try per boundary with a 1 s delay after a failed try, healthy frames
 * before the device counts as recovered, the 30-try and 60 s budgets (also through immediate relapses, so a bad
 * driver cannot loop forever), the verification timeout, minimised time not eating the budget, and that STOPPED
 * is final. Build: cl /nologo /W3 /WX tests\game\gpu_recovery_test.c */
#include <stdio.h>
#include <string.h>
#include "../../kit/source/runtime/src/kernel/nv2a_gpu_recovery.h"

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

int main(void)
{
    Nv2aGpuRecovery r;
    uint64_t t;
    unsigned i, tries;

    /* which failures are a lost device */
    check(nv2a_gpu_device_loss_status(0x887A0005u, 0), "DXGI_ERROR_DEVICE_REMOVED");
    check(nv2a_gpu_device_loss_status(0x887A0006u, 0), "DXGI_ERROR_DEVICE_HUNG");
    check(nv2a_gpu_device_loss_status(0x887A0007u, 0), "DXGI_ERROR_DEVICE_RESET");
    check(nv2a_gpu_device_loss_status(0x887A0020u, 0), "DXGI_ERROR_DRIVER_INTERNAL_ERROR");
    check(!nv2a_gpu_device_loss_status(0x80070057u, 0), "E_INVALIDARG on a healthy device is not a loss");
    check(!nv2a_gpu_device_loss_status(0x8007000Eu, 0), "E_OUTOFMEMORY on a healthy device is not a loss");
    check(!nv2a_gpu_device_loss_status(0x887A0001u, 0), "DXGI_ERROR_INVALID_CALL is not a loss");
    check(!nv2a_gpu_device_loss_status(0, 0), "S_OK is not a loss");
    check(nv2a_gpu_device_loss_status(0x80070057u, 0x887A0006u), "any failure while GetDeviceRemovedReason fails");

    /* the normal path: lost, one try, healthy frames, ready */
    memset(&r, 0, sizeof r);
    check(r.phase == NV2A_GPU_READY && nv2a_gpu_recovery_poll(&r, 5) == 0 && !nv2a_gpu_recovery_discard(&r), "ready: nothing to do");
    check(!nv2a_gpu_recovery_presented(&r, 5), "ready: a present is not a recovery");
    nv2a_gpu_recovery_lost(&r, 1000);
    check(r.phase == NV2A_GPU_LOST && nv2a_gpu_recovery_discard(&r), "lost: commands are discarded");
    check(nv2a_gpu_recovery_poll(&r, 1000) == 1 && r.attempts == 1 && r.phase == NV2A_GPU_RESTORING, "lost: first try at once");
    check(nv2a_gpu_recovery_poll(&r, 1001) == 0, "restoring: no second try before the result");
    check(nv2a_gpu_recovery_discard(&r), "restoring: still discarding");
    nv2a_gpu_recovery_retry(&r, 1100);                    /* creation failed */
    check(nv2a_gpu_recovery_poll(&r, 2099) == 0, "failed try: waits the delay");
    check(nv2a_gpu_recovery_poll(&r, 2100) == 1 && r.attempts == 2, "failed try: next try after 1 s");
    nv2a_gpu_recovery_created(&r, 2200);
    check(r.phase == NV2A_GPU_VERIFYING && !nv2a_gpu_recovery_discard(&r), "created: verifying, drawing again");
    for (i = 1, t = 2200; i < NV2A_GPU_RECOVERY_HEALTHY_FRAMES; i++)
        check(!nv2a_gpu_recovery_presented(&r, t += 16), "verifying: not healthy yet");
    check(nv2a_gpu_recovery_presented(&r, t += 16) && r.phase == NV2A_GPU_READY, "60 healthy frames: ready");
    /* a later loss starts a fresh budget */
    nv2a_gpu_recovery_lost(&r, 500000);
    check(r.attempts == 0 && r.started_ms == 500000, "a new loss after recovery: fresh budget");
    nv2a_gpu_recovery_lost(&r, 500500);
    check(r.started_ms == 500000, "a second report of the same loss keeps its start");

    /* the try budget: 30 failed creations */
    memset(&r, 0, sizeof r);
    nv2a_gpu_recovery_lost(&r, 0);
    for (t = 0, tries = 0; tries < 100; t += 10) {
        int p = nv2a_gpu_recovery_poll(&r, t);
        if (p < 0) break;
        if (p == 1) { tries++; nv2a_gpu_recovery_retry(&r, t); }
    }
    check(tries == NV2A_GPU_RECOVERY_ATTEMPTS && r.phase == NV2A_GPU_STOPPED, "30 failed tries: stopped");
    check(t < NV2A_GPU_RECOVERY_TIMEOUT_MS, "30 failed tries stop before the time budget");
    /* STOPPED is final */
    nv2a_gpu_recovery_lost(&r, t + 1); nv2a_gpu_recovery_retry(&r, t + 2);
    check(r.phase == NV2A_GPU_STOPPED && nv2a_gpu_recovery_poll(&r, t + 5000) == -1, "stopped stays stopped");
    check(nv2a_gpu_recovery_discard(&r) && !nv2a_gpu_recovery_presented(&r, t + 6000), "stopped: discards, presents ignored");

    /* immediate relapses (device made, lost on its first frame) are bounded by the same budget */
    memset(&r, 0, sizeof r);
    nv2a_gpu_recovery_lost(&r, 0);
    for (t = 0, tries = 0; tries < 1000; t += 5) {
        int p = nv2a_gpu_recovery_poll(&r, t);
        if (p < 0) break;
        if (p == 1) { tries++; nv2a_gpu_recovery_created(&r, t); nv2a_gpu_recovery_presented(&r, t); nv2a_gpu_recovery_lost(&r, t + 1); }
    }
    check(tries == NV2A_GPU_RECOVERY_ATTEMPTS && r.phase == NV2A_GPU_STOPPED, "immediate relapses: stopped after 30 tries");

    /* the time budget: slow failures stop at 60 s even with tries left */
    memset(&r, 0, sizeof r);
    nv2a_gpu_recovery_lost(&r, 1000);
    for (t = 1000, tries = 0; tries < 100; t += 500) {
        int p = nv2a_gpu_recovery_poll(&r, t);
        if (p < 0) break;
        if (p == 1) { tries++; nv2a_gpu_recovery_retry(&r, t + 4000); }        /* each creation takes 4 s to fail */
    }
    check(r.phase == NV2A_GPU_STOPPED && tries < NV2A_GPU_RECOVERY_ATTEMPTS, "slow failures: stopped by time");
    check(t - 1000 >= NV2A_GPU_RECOVERY_TIMEOUT_MS && t - 1000 <= NV2A_GPU_RECOVERY_TIMEOUT_MS + 500, "slow failures: at 60 s");

    /* verification: a made device that never presents stops after 60 s without progress; presents keep it alive */
    memset(&r, 0, sizeof r);
    nv2a_gpu_recovery_lost(&r, 0);
    nv2a_gpu_recovery_poll(&r, 0);
    nv2a_gpu_recovery_created(&r, 100);
    check(nv2a_gpu_recovery_poll(&r, 100 + NV2A_GPU_RECOVERY_TIMEOUT_MS - 1) == 0, "verifying: waits up to 60 s");
    check(nv2a_gpu_recovery_poll(&r, 100 + NV2A_GPU_RECOVERY_TIMEOUT_MS) == -1, "verifying: 60 s with no frame stops");
    memset(&r, 0, sizeof r);
    nv2a_gpu_recovery_lost(&r, 0);
    nv2a_gpu_recovery_poll(&r, 0);
    nv2a_gpu_recovery_created(&r, 100);
    for (t = 100; t < 100 + 3 * NV2A_GPU_RECOVERY_TIMEOUT_MS; t += 1000) {
        nv2a_gpu_recovery_suspended(&r, t);               /* minimised: Present says occluded */
        if (nv2a_gpu_recovery_poll(&r, t) != 0) break;
    }
    check(r.phase == NV2A_GPU_VERIFYING, "minimised for 3 minutes while verifying: not stopped");
    nv2a_gpu_recovery_lost(&r, t);                        /* lost again on restore */
    check(nv2a_gpu_recovery_poll(&r, t) == 1, "minimised time did not use up the time budget");
    check(r.attempts == 2, "the try count is kept through the relapse");
    /* suspended outside verification changes nothing */
    {
        Nv2aGpuRecovery before = r;
        nv2a_gpu_recovery_suspended(&r, t + 99999);
        check(!memcmp(&before, &r, sizeof r), "suspended while restoring: no change");
    }
    /* a loss reported while a creation is in flight tries again at once (no stale RESTORING) */
    nv2a_gpu_recovery_lost(&r, t + 10);
    check(r.phase == NV2A_GPU_LOST && nv2a_gpu_recovery_poll(&r, t + 10) == 1, "lost while restoring: next try at once");

    printf("gpu_recovery_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
