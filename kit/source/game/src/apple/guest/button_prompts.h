#ifndef MA2_APPLE_BUTTON_PROMPTS_H
#define MA2_APPLE_BUTTON_PROMPTS_H

#include <stdint.h>

/* Puts every controller button icon of a form next to its caption in the
 * widescreen layout. guest is the host address of guest address 0, root the
 * form's root widget. Returns the number of icon and caption pairs changed. */
unsigned ma2_button_prompts_align(uint8_t *guest, uint32_t root);

/* The same for every form in a guest vector of form pointers. */
unsigned ma2_button_prompts_align_forms(uint8_t *guest, uint32_t begin, uint32_t end);

#endif
