/* 1.2.2: which button names and icons a player sees (PLAN-1.2.2 items 2 and 3).
 *
 *   pc_prompt_style(player)   player 0 = player 1 (guest port 0), 1 = the split-screen guest (port 1)
 *     PC_PROMPTS_KEYBOARD     0  keyboard and mouse (player 1 only, while it uses them)
 *     PC_PROMPTS_XBOX         1  Xbox names (A, B, X, Y, LB/RB, LT/RT, Menu)
 *     PC_PROMPTS_PLAYSTATION  2  PlayStation names (Cross, Circle, Square, Triangle, L1/R1, L2/R2, Options)
 *
 * It follows Controller settings > Button prompts ([Input] ButtonPrompts in pc_settings.ini):
 *   Automatic (0, default)  the pad in use: PlayStation when SDL3 reads it as one, Xbox for every other pad
 *   Xbox (1) / PlayStation (2)  those names on any pad (for pads that cannot be told apart, such as a
 *                           PlayStation pad through Steam Input, which looks like an Xbox pad)
 * Keyboard and mouse prompts follow the last device player 1 used, whatever the setting.
 * Cheap enough to call every frame; safe from any thread. */
#ifndef MA2_PC_PROMPT_STYLE_H
#define MA2_PC_PROMPT_STYLE_H

#ifdef __cplusplus
extern "C" {
#endif

enum { PC_PROMPTS_KEYBOARD = 0, PC_PROMPTS_XBOX = 1, PC_PROMPTS_PLAYSTATION = 2 };

int pc_prompt_style(int player);

#ifdef __cplusplus
}
#endif

#endif
