/* The game's update check answer (kit/source/game/src/pc_update_check.h): {"ok":..,"latest":..,"notes":..} from the
 * relay, the version compare, the relay address check, and the notes as the Messages inbox reflows them. */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define MA2_UPDATE_NO_NETWORK
#include <windows.h>
#include "fuzz_common.h"
#include "pc_update_check.h"
#include "pc_messages.h"

static int fuzz_one(const uint8_t *data, size_t size)
{
    char *body = (char *)malloc(size + 1);
    memcpy(body, data, size); body[size] = 0;
    char latest[16], tiny[2], notes[8192], small[7];
    int parts[4], pre;
    if (ma2_update_parse_reply(body, latest, sizeof latest)) {
        if (strlen(latest) >= sizeof latest || ma2_update_parse_version(latest, parts, &pre) < 2 || pre) abort();
        ma2_update_is_newer(latest, "1.2.3"); ma2_update_is_newer(latest, "1.2.3-preview.2"); ma2_update_is_newer("1.2.4", latest);
    }
    ma2_update_parse_reply(body, tiny, sizeof tiny);
    if (ma2_update_parse_notes(body, notes, sizeof notes)) {
        if (strlen(notes) >= sizeof notes) abort();
        ma2_msg_reflow(notes);
    }
    ma2_update_parse_notes(body, small, sizeof small);
    /* the whole body as a version, an address, and the own version text */
    ma2_update_parse_version(body, parts, &pre);
    ma2_update_is_newer(body, body);
    ma2_update_relay_ok(body);
    free(body);
    return 0;
}
