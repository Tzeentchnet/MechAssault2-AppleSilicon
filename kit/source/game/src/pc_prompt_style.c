/* 1.2.2: the button prompt style (see pc_prompt_style.h). */
#include "pc_prompt_style.h"
#include "platform/pc_frontend.h"

int xbox_InputPortPadType(int port);   /* xinput_device.c: 0 none, 1 Xbox, 2 PlayStation, 3 other */

int pc_prompt_style(int player)
{
    int setting = pc_setting_get(PC_BUTTON_PROMPTS, 0);
    if (player < 0) player = 0;
    /* Player 1 on the keyboard and mouse sees keys; a guest always plays on a pad. */
    if (player == 0 && pc_input_device() != PC_INPUT_GAMEPAD) return PC_PROMPTS_KEYBOARD;
    if (setting == 1) return PC_PROMPTS_XBOX;
    if (setting == 2) return PC_PROMPTS_PLAYSTATION;
    return xbox_InputPortPadType(player) == 2 ? PC_PROMPTS_PLAYSTATION : PC_PROMPTS_XBOX;
}
