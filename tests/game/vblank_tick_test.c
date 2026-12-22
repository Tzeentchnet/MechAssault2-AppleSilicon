/* 12-04 rt-tests-2: the emulated GPU vertical blank (kernel_vblank_tick in kit/source/runtime/src/kernel/
 * kernel_bridge.c, RECOMP_VBLANK, on for MechAssault 2). The kernel timer thread calls it every pass (about 1 ms);
 * it raises the NV2A interrupt at 60 Hz with PCRTC_INTR_0 bit 0 and PMC_INTR_0 bit 24 set first.
 *
 * The function is sliced out of kernel_bridge.c by run_tests.py (vblank_tick_test_slice.inc) and runs on a fake
 * QPC, with the guest registers, the interrupt connection, the IRQL check and the ISR call replaced. Checks: 60 Hz
 * at 1, 10 and 15.6 ms polls with no drift over a minute; a poll slower than 60 Hz gives one per poll and never
 * bursts; a short stall catches up (bounded), a long one resets instead of bursting; no ISR while the interrupt is
 * not connected or the IRQL blocks it, and the clock keeps running meanwhile (no burst on connect); the register
 * bits are ORed in; with RECOMP_VBLANK unset nothing is raised (a child run of this exe).
 * Build: py -3.13 tests/game/run_tests.py --only vblank_tick_test */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <io.h>

#define FREQ 10000000LL
static LONGLONG now_t = 5000000000LL;
static BOOL t_QPC(LARGE_INTEGER *c) { c->QuadPart = now_t; return TRUE; }
static BOOL t_QPF(LARGE_INTEGER *f) { f->QuadPart = FREQ; return TRUE; }
static uint32_t reg_pmc, reg_pcrtc, reg_other;
static volatile uint32_t *reg(uint32_t va)
{
    if (va == 0xFD000000u + 0x00000100u) return &reg_pmc;
    if (va == 0xFD000000u + 0x00600100u) return &reg_pcrtc;
    printf("FAIL unexpected register %08X\n", va);
    return &reg_other;
}
static uint32_t connected = 1;
static int irql_blocks, raised, raise_result = 1, last_irql_level = -1;
static uint32_t xbox_GetConnectedInterrupt(uint32_t vector) { return vector == 3 ? connected : 0; }
static int xbox_IrqlBlocksInterrupt(int level) { last_irql_level = level; return irql_blocks; }
static int kernel_raise_interrupt(uint32_t vector)
{
    if (vector != 3) printf("FAIL raised vector %u\n", vector);
    if (!(reg_pcrtc & 1u) || !(reg_pmc & (1u << 24))) printf("FAIL ISR called before the vblank bits were set\n");
    raised++;
    if (raise_result > 0) { reg_pcrtc &= ~1u; reg_pmc &= ~(1u << 24); }   /* an ISR that claims it acknowledges */
    return raise_result;
}
#define XBOX_MAX_BUS_IRQ 27u
#define BRIDGE_MEM32(addr) (*reg((uint32_t)(addr)))
#define QueryPerformanceCounter t_QPC
#define QueryPerformanceFrequency t_QPF
#include "vblank_tick_test_slice.inc"
#undef QueryPerformanceCounter
#undef QueryPerformanceFrequency

static int checks, failures;
static void check(int ok, const char *what) { checks++; if (!ok) { failures++; printf("FAIL %s\n", what); } }

/* polls every poll_us microseconds for ms milliseconds; returns raised vblanks; *most = most in one poll */
static int poll_for(double poll_us, double ms, int *most)
{
    int before = raised, polls = (int)(ms * 1000.0 / poll_us + 0.5), i, b;
    double acc = 0;
    *most = 0;
    for (i = 0; i < polls; i++) {
        acc += poll_us * 10.0;                       /* 100 ns ticks */
        now_t += (LONGLONG)acc; acc -= (LONGLONG)acc;
        b = raised; kernel_vblank_tick();
        if (raised - b > *most) *most = raised - b;
    }
    return raised - before;
}

int main(int argc, char **argv)
{
    int n, most;
    _dup2(_fileno(stdout), _fileno(stderr));          /* the tick's own [NV2A] lines go before the summary */
    if (argc > 1 && !strcmp(argv[1], "off")) {         /* child: RECOMP_VBLANK unset */
        n = poll_for(1000, 1000, &most);
        printf("off: %d raised\n", n);
        return n != 0;
    }
    _putenv("RECOMP_VBLANK=1");

    kernel_vblank_tick();
    check(raised == 1, "first call: a vblank at once");
    check(last_irql_level == 24, "IRQL checked at the NV2A's level (27 - 3)");
    /* 60 Hz at a 1 ms poll, a minute long: no drift, never two in a poll */
    n = poll_for(1000, 60000, &most);
    check(n >= 3599 && n <= 3601 && most == 1, "1 ms polls: 60 Hz over a minute, one per poll");
    n = poll_for(10000, 60000, &most);
    check(n >= 3599 && n <= 3601 && most == 1, "10 ms polls: 60 Hz over a minute (the fractional period is kept)");
    n = poll_for(15625, 60000, &most);
    check(n >= 3599 && n <= 3601 && most == 1, "15.6 ms polls (Sleep(1) at the default resolution): 60 Hz");
    /* slower than 60 Hz: one per poll, the clock falls behind and resets rather than bursting */
    n = poll_for(20000, 10000, &most);
    check(n >= 499 && n <= 501 && most == 1, "20 ms polls: one vblank a poll (50 Hz), no burst");
    n = poll_for(1000, 1000, &most);                  /* the lag (under 250 ms) is caught up first, one a poll */
    check(n >= 59 && n <= 61 + 15 && most == 1, "back to 1 ms polls: lag caught up, bounded to 250 ms of vblanks");
    n = poll_for(1000, 1000, &most);
    check(n >= 59 && n <= 61 && most == 1, "back to 1 ms polls: 60 Hz again");
    /* a 200 ms stall (under the 250 ms reset): caught up one per poll, bounded */
    now_t += FREQ / 5;
    n = poll_for(1000, 100, &most);
    check(most == 1 && n >= 12 + 5 && n <= 12 + 7, "200 ms stall: 12 missed vblanks caught up, one a poll");
    n = poll_for(1000, 1000, &most);
    check(n >= 59 && n <= 61, "after the catch-up: 60 Hz");
    /* a 2 s stall: resets, no burst of 120 */
    now_t += 2 * FREQ;
    n = poll_for(1000, 100, &most);
    check(n >= 6 && n <= 7 && most == 1, "2 s stall: one vblank, then 60 Hz (no burst)");
    /* not connected: no ISR, the clock keeps running, no burst when it connects */
    connected = 0;
    n = poll_for(1000, 500, &most);
    check(n == 0, "interrupt not connected: no ISR");
    check(!(reg_pcrtc & 1u) && !(reg_pmc & (1u << 24)), "not connected: registers untouched");
    connected = 1;
    n = poll_for(1000, 100, &most);
    check(n >= 5 && n <= 7 && most == 1, "connected after 500 ms: 60 Hz from there, no burst");
    /* IRQL above the NV2A's: no ISR, no bits, the clock keeps running */
    irql_blocks = 1;
    n = poll_for(1000, 300, &most);
    check(n == 0 && !(reg_pcrtc & 1u), "IRQL blocks: no ISR, no bits");
    irql_blocks = 0;
    n = poll_for(1000, 100, &most);
    check(n >= 5 && n <= 7 && most == 1, "IRQL lowered: 60 Hz, no burst");
    /* bits are ORed into the registers; other bits kept */
    raise_result = 0;                                 /* the ISR declines: bits stay set */
    reg_pmc = 0x00000010u; reg_pcrtc = 0x00000100u;
    n = poll_for(1000, 17, &most);
    check(n >= 1 && reg_pmc == (0x00000010u | (1u << 24)) && reg_pcrtc == (0x00000100u | 1u), "bits ORed in, others kept");
    raise_result = -1;                                /* no callable ISR */
    n = poll_for(1000, 1000, &most);
    check(n >= 59 && n <= 61, "an ISR that cannot be called: the tick goes on");

    /* RECOMP_VBLANK unset: a child run of this exe raises nothing */
    {
        char self[MAX_PATH], cmd[MAX_PATH + 16];
        STARTUPINFOA si = {sizeof si};
        PROCESS_INFORMATION pi;
        DWORD code = 99;
        GetModuleFileNameA(NULL, self, MAX_PATH);
        snprintf(cmd, sizeof cmd, "\"%s\" off", self);
        SetEnvironmentVariableA("RECOMP_VBLANK", NULL);
        if (CreateProcessA(self, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 10000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
        check(code == 0, "RECOMP_VBLANK unset: no vblank raised");
    }
    printf("vblank_tick_test: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
