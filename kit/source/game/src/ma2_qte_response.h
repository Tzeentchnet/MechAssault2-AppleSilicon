#pragma once
#include "platform/pc_frontend.h"
#include <stdint.h>
#include <string.h>

/* PC keyboard/mouse response forgiveness for the NeuroHack minigame (QTE object: +0 cue mask, +1 result flags,
 * +4 response window, +0xC stage, +0x18 bar, +0x4C + stage * 0x24 the stage's authored window, +0xC4 set for a
 * local player (it plays the cue sounds), clear for the AI side, which answers in its own first frame).
 *
 * 1.2.2 gave keyboard and mouse 1.25 x the authored window. 1.2.5 (report QLCI35, "it fails on the last input
 * consistently"): a cue lasts its whole window even when it is answered at once (the next cue comes when the window
 * runs out), and the AI side's bar also fills with time (sub_0018EDFA: rate x dt). So the longer window made every
 * cue of the round 25% longer on both sides -- the AI's too -- and the AI's bar gained 25% more time: in a test round
 * at 144 fps the AI won 3 of 4, each time during the player's fifth or sixth cue. Now only a local player's cue gets
 * the extra time, and a cue answered in time ends where the authored window ends (ma2_qte_answered), so the round
 * keeps the original pace and the extra time is there only for a late answer. */
static inline float ma2_qte_authored_window(uint32_t qte)
{
    uint32_t stage = MEM32(qte + 0xC);
    return stage < 8 ? MEMF(qte + 0x4C + stage * 0x24) : 0.0f;
}

/* Called only after the original new-cue timer write in 0018F27B (the window is the authored float). */
static inline void ma2_qte_response_window(uint32_t qte, float *remaining)
{
    uint32_t bits;
    float scaled;
    const enum PcInputDevice device = pc_input_device();
    if (device != PC_INPUT_KEYBOARD_MOUSE) return;
    if (!MEM8(qte + 0xC4)) return;                 /* the AI side: never stretched */
    memcpy(&bits, remaining, sizeof bits);
    /* Reject zero, negative and nonfinite values without float arithmetic. */
    if (bits == 0 || bits >= 0x7f800000u) return;
    scaled = *remaining * 1.25f;
    memcpy(&bits, &scaled, sizeof bits);
    if (bits < 0x7f800000u) memcpy(remaining, &scaled, sizeof scaled);
}

/* Called on entry to the cue-answered routine 0018EF60 (before its stage step): a stretched cue answered in time
 * keeps only what is left of the authored window; answered in the extra time, it ends now. */
static inline void ma2_qte_answered(uint32_t qte)
{
    float authored, left;
    if (pc_input_device() != PC_INPUT_KEYBOARD_MOUSE || !MEM8(qte + 0xC4)) return;
    authored = ma2_qte_authored_window(qte);
    left = MEMF(qte + 4);
    if (!(authored > 0.0f && authored < 10.0f) || !(left > 0.0f && left < 20.0f)) return;
    left -= authored * 0.25f;
    MEMF(qte + 4) = left > 0.0f ? left : 0.0f;
}
