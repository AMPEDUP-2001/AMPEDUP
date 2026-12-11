/* Inline control pictures in the European retail font. Both the localized
 * Windows menu footer and the UTF-16 riding tips use the same bindings. */
#include "../toolkit/src/input/keyboard.h"
#include "../toolkit/src/input/pad_glyphs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int keyboard_active(void)
{
    return xbox_InputActivePadFamily() == XBOX_PAD_FAMILY_KEYBOARD;
}

int amped_prompt_changed(void)
{
    /* Only the guest UI thread consumes this notification. */
    static unsigned previous = ~0u;
    unsigned current = 2u * amped_binding_generation() + keyboard_active();
    int changed = current != previous;
    previous = current;
    return changed;
}

static int glyph_label(unsigned glyph, char *out, size_t capacity)
{
    /* The retail glyph IDs are not sequential for directions. */
    static const signed char row[] = {
        -1,-1,AK_A,AK_B,AK_X,AK_Y,AK_WHITE,AK_BLACK,AK_LT,AK_RT,AK_START,AK_BACK,
        -1,-1,-1,-1,AK_DOWN,-1,AK_RIGHT,-1,AK_UP,-1,AK_LEFT
    };
    if (glyph < sizeof row && row[glyph] >= 0)
        return snprintf(out, capacity, "%s", amped_binding_primary(row[glyph]));
    static const unsigned char directions[][4] = {
        {AK_UP,AK_LEFT,AK_DOWN,AK_RIGHT}, {AK_LY_POS,AK_LX_NEG,AK_LY_NEG,AK_LX_POS},
        {AK_RY_POS,AK_RX_NEG,AK_RY_NEG,AK_RX_POS}
    };
    if (glyph == 28) glyph = 15; /* French, Italian and Spanish right-stick glyph. */
    if (glyph >= 13 && glyph <= 15) {
        const unsigned char *d = directions[glyph-13];
        return snprintf(out, capacity, "%s/%s/%s/%s", amped_binding_primary(d[0]),
                        amped_binding_primary(d[1]), amped_binding_primary(d[2]),
                        amped_binding_primary(d[3]));
    }
    return 0;
}

int amped_keyboard_prompt(const char *text, char *out, unsigned capacity)
{
    if (!keyboard_active()) return 0;
    unsigned used = 0;
    int changed = 0;
    for (; *text; ++text) {
        char label[64];
        int n = glyph_label((unsigned char)*text, label, sizeof label);
        /* The native footer is right-aligned inside its original 4:3 safe area. */
        if (n > 0 && !strcmp(label, "Backspace")) {
            memcpy(label, "Bksp", 5);
            n = 4;
        }
        if (n > 0) {
            if ((unsigned)n >= sizeof label || used + (unsigned)n + 1 >= capacity) return 0;
            memcpy(out + used, label, n);
            used += n;
            if ((unsigned char)text[1] > ' ') out[used++] = ' ';
            else if ((unsigned char)text[1] >= 2 && (unsigned char)text[1] <= 28) out[used++] = '/';
            changed = 1;
        } else {
            if (used + 1 >= capacity) return 0;
            out[used++] = *text;
        }
    }
    out[used] = 0;
    if (changed && getenv("RECOMP_OVERLAY_TEST")) (fprintf)(stderr, "[KEYBOARD_PROMPT] %s\n", out);
    return changed;
}

unsigned amped_keyboard_tip(const char *id, const unsigned char *utf16, unsigned count,
                            uint16_t *out, unsigned capacity)
{
    if (!keyboard_active() || (strncmp(id, "HudTutorText", 12) && strncmp(id, "Controller_", 11)))
        return 0;
    unsigned used = 0;
    int changed = 0;
    if (!strcmp(id, "Controller_AButtonRightThumb")) {
        /* Both alternatives are keys here, even when the disc describes a stick click. */
        const char *jump = amped_binding_primary(AK_A);
        const char *click = amped_binding_primary(AK_RCLICK);
        char keys[48];
        int n = !strcmp(click, "Unbound") ? snprintf(keys, sizeof keys, "%s", jump)
                                          : snprintf(keys, sizeof keys, "%s / %s", jump, click);
        if (n <= 0 || (unsigned)n >= sizeof keys || (unsigned)n > capacity) return 0;
        for (int j = 0; j < n; ++j) out[j] = (unsigned char)keys[j];
        return (unsigned)n;
    }
    for (unsigned i = 0; i < count; ++i) {
        uint16_t ch;
        memcpy(&ch, utf16 + 2*i, sizeof ch);
        char label[64];
        int n = glyph_label(ch, label, sizeof label);
        if (n > 0) {
            if ((unsigned)n >= sizeof label || used + (unsigned)n > capacity) return 0;
            for (int j = 0; j < n; ++j) out[used++] = (unsigned char)label[j];
            changed = 1;
        } else {
            if (used == capacity) return 0;
            out[used++] = ch;
        }
    }
    if (changed && getenv("RECOMP_OVERLAY_TEST")) (fprintf)(stderr, "[KEYBOARD_TIP] %s\n", id);
    return changed ? used : 0;
}
