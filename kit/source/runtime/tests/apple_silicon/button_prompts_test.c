/* Button icons and captions of made-up menu forms in a widescreen layout. */
#include "button_prompts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { IMAGE = 0x482C68, TEXT = 0x4830F0, FORM = 0x20000, ROOT = 0x21000, FIRST = 0x22000 };

static uint8_t *guest;
static int failures;

#define CHECK(condition) do { if (!(condition)) { ++failures; \
    fprintf(stderr, "line %d: %s\n", __LINE__, #condition); } } while (0)

static void put(uint32_t address, uint32_t value) { memcpy(guest + address, &value, 4); }
static uint32_t get(uint32_t address) { uint32_t v; memcpy(&v, guest + address, 4); return v; }

static void widget(uint32_t w, uint32_t vtable, uint32_t mode, int x, int y, int width, int wide_x)
{
    memset(guest + w, 0, 0x100);
    put(w, vtable); put(w + 0x80, mode); put(w + 0x8C, FORM);
    guest[w + 0x84] = x != wide_x; /* the game sets it only when the rectangles differ */
    put(w + 0x4C, (uint32_t)x); put(w + 0x50, (uint32_t)y); put(w + 0x54, (uint32_t)width); put(w + 0x58, 32);
    put(w + 0x5C, (uint32_t)wide_x); put(w + 0x60, (uint32_t)y); put(w + 0x64, (uint32_t)width); put(w + 0x68, 32);
}

static uint32_t reset(uint32_t root_mode)
{
    memset(guest + FORM, 0, 0x8000);
    put(FORM + 0x38, ROOT);
    widget(ROOT, IMAGE, root_mode, 0, 0, 640, 0);
    put(ROOT + 0x1C, FIRST);
    return FIRST;
}

/* Left edge on a 16:9 screen, 0..1, as the game computes it for an 853 unit wide layout. */
static double left(uint32_t w)
{
    uint32_t rect = w + (guest[w + 0x84] ? 0x5C : 0x4C);
    double x = (int32_t)get(rect) / 640.0, width = (int32_t)get(rect + 8) / 640.0;
    uint32_t mode = get(w + 0x80) ? get(w + 0x80) : get(ROOT + 0x80);
    return mode == 3 ? x + 0.125 * width : 0.125 + 0.75 * x;
}

static double gap(uint32_t icon, uint32_t caption) { return (left(caption) - left(icon)) * 640.0 / 0.75; }

int main(void)
{
    const uint32_t icon = FIRST, caption = FIRST + 0x200, icon2 = FIRST + 0x400, caption2 = FIRST + 0x600;
    guest = calloc(1, 64u << 20);
    if (!guest)
        return 77;

    /* Icon in mode 3, caption in mode 0 (from the form) and 2: they overlap, then sit 29 units apart. */
    reset(0);
    widget(icon, IMAGE, 3, 454, 406, 32, 441); widget(caption, TEXT, 0, 483, 406, 99, 483);
    widget(icon2, IMAGE, 3, 56, 406, 32, 87); widget(caption2, TEXT, 2, 85, 406, 170, 85);
    put(icon + 0x1C, caption); put(icon + 0x18, icon2); put(icon2 + 0x1C, caption2);
    CHECK(gap(icon, caption) < 0);
    CHECK(gap(icon2, caption2) > 60);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 2);
    CHECK(gap(icon, caption) > 28.9 && gap(icon, caption) < 29.1);
    CHECK(gap(icon2, caption2) > 28.9 && gap(icon2, caption2) < 29.1);
    CHECK(get(icon + 0x4C) == 454 && get(icon + 0x54) == 32 && get(caption + 0x4C) == 483);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);

    /* Found through a menu's list of forms. */
    put(icon + 0x80, 3); put(icon + 0x5C, 441); guest[icon + 0x84] = 1; put(FORM + 0x7000, FORM);
    CHECK(ma2_button_prompts_align_forms(guest, FORM + 0x7000, FORM + 0x7004) == 1);
    CHECK(ma2_button_prompts_align_forms(guest, 0, 0) == 0);
    CHECK(ma2_button_prompts_align_forms(guest, FORM + 0x7004, FORM + 0x7000) == 0);

    /* An icon in mode 3 with equal rectangles, and a pair that already agrees. */
    reset(2);
    widget(icon, IMAGE, 3, 454, 406, 32, 454); widget(caption, TEXT, 0, 483, 406, 99, 483);
    put(icon + 0x1C, caption);
    CHECK(gap(icon, caption) < 0);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 1);
    CHECK(gap(icon, caption) > 28.9 && gap(icon, caption) < 29.1);
    reset(0);
    widget(icon, IMAGE, 0, 454, 406, 32, 454); widget(caption, TEXT, 0, 483, 406, 99, 483);
    put(icon + 0x1C, caption);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);
    CHECK(gap(icon, caption) > 28.9 && gap(icon, caption) < 29.1);

    /* Not prompts: a panel with a title, a distant caption, other modes. */
    reset(0);
    widget(icon, IMAGE, 3, 64, 112, 512, 80); widget(caption, TEXT, 2, 112, 122, 416, 112);
    put(icon + 0x1C, caption);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);
    widget(icon, IMAGE, 3, 188, 406, 32, 204); widget(caption, TEXT, 2, 85, 379, 200, 85);
    put(icon + 0x1C, caption);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);
    reset(3);
    widget(icon, IMAGE, 0, 364, 406, 32, 364); widget(caption, TEXT, 0, 393, 406, 188, 393);
    put(icon + 0x1C, caption);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);

    /* Damaged trees end: a loop, a wild pointer. */
    reset(0);
    widget(icon, IMAGE, 3, 454, 406, 32, 441);
    put(icon + 0x18, icon); put(icon + 0x1C, icon);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);
    put(icon + 0x18, 0xFFFFFFF0u); put(icon + 0x1C, 0x22001);
    CHECK(ma2_button_prompts_align(guest, ROOT) == 0);
    CHECK(ma2_button_prompts_align(guest, 0) == 0);

    free(guest);
    printf("button prompts: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
