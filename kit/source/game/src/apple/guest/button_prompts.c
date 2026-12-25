#include "button_prompts.h"

#include <string.h>

/* The disc's forms give a button icon and its caption separate widescreen
 * modes and rectangles. They fit together on a 720 pixel wide 16:9 screen. The
 * widescreen patch lays the menus out 853 units wide, which moves the caption
 * (mode 2: authored size, centred) but not the icon (mode 3: keeps its own
 * place), so the caption ends up under the icon or away from it.
 *
 * The Windows edition fixes this in its menu overlay (patch_legends in
 * build_pc_assets.py), which also swaps the icons for key names. The Mac reads
 * the disc's own forms and keeps the icons, so it makes the same correction to
 * the loaded widgets: both take mode 2 and their 4:3 rectangles. */

enum {
    IMAGE_VTABLE = 0x482C68,
    TEXT_VTABLE = 0x4830F0,

    NEXT = 0x18,
    CHILD = 0x1C,
    RECT = 0x4C,      /* x, y, width, height */
    WIDE_RECT = 0x5C,
    MODE = 0x80,
    USE_WIDE_RECT = 0x84, /* byte: the widescreen rectangle differs from the 4:3 one */
    FORM = 0x8C,
    FORM_ROOT = 0x38,

    MODE_INHERIT = 0,
    MODE_CENTRED = 2,

    MAX_DEPTH = 40,
    MAX_WIDGETS = 4096,
    MAX_FORMS = 256
};

static int valid(uint32_t address)
{
    return address >= 0x10000u && address < 0x03FFF000u && !(address & 3u);
}

static uint32_t load(const uint8_t *guest, uint32_t address)
{
    uint32_t value;
    memcpy(&value, guest + address, sizeof value);
    return value;
}

/* A widget without a mode of its own uses its form's, and mode 2 when that has none. */
static uint32_t layout_mode(const uint8_t *guest, uint32_t widget)
{
    uint32_t mode = load(guest, widget + MODE);
    uint32_t form = load(guest, widget + FORM);
    if (mode == MODE_INHERIT && valid(form)) {
        uint32_t root = load(guest, form + FORM_ROOT);
        if (valid(root))
            mode = load(guest, root + MODE);
    }
    return mode == MODE_INHERIT ? MODE_CENTRED : mode;
}

/* A button prompt is a small image whose first child is text just right of it. */
static int is_prompt(const uint8_t *guest, uint32_t icon, uint32_t caption)
{
    int32_t i[4], c[4];
    uint32_t mode;
    if (load(guest, icon) != IMAGE_VTABLE || !valid(caption) ||
        load(guest, caption) != TEXT_VTABLE)
        return 0;
    memcpy(i, guest + icon + RECT, sizeof i);
    memcpy(c, guest + caption + RECT, sizeof c);
    if (i[2] < 24 || i[2] > 48 || i[3] < 24 || i[3] > 48)
        return 0;
    if (c[0] < i[0] + 16 || c[0] > i[0] + 48 || c[1] < i[1] - 12 || c[1] > i[1] + 12)
        return 0;
    mode = layout_mode(guest, icon);
    return layout_mode(guest, caption) == MODE_CENTRED && mode >= 2 && mode <= 4;
}

static int centre(uint8_t *guest, uint32_t widget)
{
    const uint32_t mode = MODE_CENTRED;
    if (layout_mode(guest, widget) == mode && !guest[widget + USE_WIDE_RECT])
        return 0;
    memcpy(guest + widget + MODE, &mode, sizeof mode);
    memcpy(guest + widget + WIDE_RECT, guest + widget + RECT, 16);
    guest[widget + USE_WIDE_RECT] = 0;
    return 1;
}

static unsigned align(uint8_t *guest, uint32_t widget, int depth, int *budget)
{
    unsigned changed = 0;
    for (; valid(widget) && (*budget)-- > 0; widget = load(guest, widget + NEXT)) {
        uint32_t child = load(guest, widget + CHILD);
        if (is_prompt(guest, widget, child)) {
            int moved = centre(guest, widget);
            moved |= centre(guest, child);
            changed += (unsigned)moved;
        }
        if (depth < MAX_DEPTH)
            changed += align(guest, child, depth + 1, budget);
    }
    return changed;
}

unsigned ma2_button_prompts_align(uint8_t *guest, uint32_t root)
{
    int budget = MAX_WIDGETS;
    return align(guest, root, 0, &budget);
}

unsigned ma2_button_prompts_align_forms(uint8_t *guest, uint32_t begin, uint32_t end)
{
    unsigned changed = 0;
    if (!valid(begin) || !valid(end) || end < begin || end - begin > MAX_FORMS * 4u)
        return 0;
    for (uint32_t entry = begin; entry < end; entry += 4) {
        uint32_t form = load(guest, entry);
        if (valid(form))
            changed += ma2_button_prompts_align(guest, load(guest, form + FORM_ROOT));
    }
    return changed;
}
