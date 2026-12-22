#ifndef NV2A_GPU_PACING_H
#define NV2A_GPU_PACING_H
#include <windows.h>
#include "../platform/pc_wine.h"   /* Wine/Proton: in-process naps */

/* One reusable timer per presentation thread. Unsupported Windows versions
 * retain the previous Sleep/yield path; no system-wide timer policy changes.
 *
 * 1.2.5 (issue #5, report 64G4GA): the timed wait ends `margin` ms before the deadline and the rest is
 * yielded. The margin was a fixed 0.25 ms, but the high-resolution timer often fires later than that
 * (measured on our 144 Hz PC, Mission_01b at cap 144: 20% of limiter releases 0.25-0.5 ms behind the
 * cadence), so the release, and the game's clock step sampled right after it, jumped by more than
 * 0.5 ms on about 1 frame in 8. The margin now follows the timer: a wake later than the margin raises
 * it at once to that lateness + 0.1 ms (at most 1.5 ms), and it decays back by 1/32 a frame towards
 * the lateness seen, never below 0.25 ms. A precise timer keeps the old 0.25 ms. */
typedef struct { HANDLE timer; int initialized; double margin_ms; } Nv2aFramePacer;
#define NV2A_PACER_MARGIN_MIN 0.25
#define NV2A_PACER_MARGIN_MAX 1.5

static void nv2a_frame_pacer_close(Nv2aFramePacer *pacer)
{
    if(pacer->timer)CloseHandle(pacer->timer);
    pacer->timer=NULL;
    pacer->initialized=0;
    pacer->margin_ms=0.0;
}

/* A timed wait that was due at `due` returned at `now`: learn how late the timer fires. */
static void nv2a_frame_pacer_learn(Nv2aFramePacer *pacer,LONGLONG frequency,LONGLONG due,LONGLONG now)
{
    double late=(double)(now-due)*1000.0/(double)frequency,need=late+0.1;
    if(need<NV2A_PACER_MARGIN_MIN)need=NV2A_PACER_MARGIN_MIN;
    if(need>NV2A_PACER_MARGIN_MAX)need=NV2A_PACER_MARGIN_MAX;
    if(need>pacer->margin_ms)pacer->margin_ms=need;
    else pacer->margin_ms+=(need-pacer->margin_ms)/32.0;
}

static void nv2a_frame_pacer_wait(Nv2aFramePacer *pacer,LONGLONG frequency,
    LONGLONG target,int high_resolution)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if(now.QuadPart>=target)return;
    if(!pacer->initialized) {
        pacer->initialized=1;
        pacer->margin_ms=NV2A_PACER_MARGIN_MIN;
        if(high_resolution)
            pacer->timer=CreateWaitableTimerExW(NULL,NULL,0x00000002,TIMER_ALL_ACCESS);
    }
    while(now.QuadPart<target) {
        double ms=(double)(target-now.QuadPart)*1000.0/frequency,margin=pacer->margin_ms;
        LONGLONG due=now.QuadPart+(LONGLONG)((ms-margin)*(double)frequency/1000.0);
        if(high_resolution && ms>margin+0.25 && pc_wine_nap((LONGLONG)((ms-margin)*10000.0))) {
            /* Wine/Proton: an in-process sleep (pc_wine.h); a timer wait there rounds up to whole ms */
            QueryPerformanceCounter(&now);
            nv2a_frame_pacer_learn(pacer,frequency,due,now.QuadPart);
            continue;
        }
        else if(pacer->timer && ms>margin+0.25) {
            LARGE_INTEGER relative;
            /* Leave the final yielding margin, then check the same QPC deadline
             * again. A relative due time uses units of 100 ns. */
            relative.QuadPart=-(LONGLONG)((ms-margin)*10000.0);
            if(!SetWaitableTimer(pacer->timer,&relative,0,NULL,NULL,FALSE) ||
                WaitForSingleObject(pacer->timer,1000)!=WAIT_OBJECT_0) {
                CloseHandle(pacer->timer);
                pacer->timer=NULL;
            } else {
                QueryPerformanceCounter(&now);
                nv2a_frame_pacer_learn(pacer,frequency,due,now.QuadPart);
                continue;
            }
        }
        else if(!pacer->timer && ms>1.5)Sleep((DWORD)(ms-0.5));
        else SwitchToThread();
        QueryPerformanceCounter(&now);
    }
}
#endif
