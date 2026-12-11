/*
 * The keyboard as a pad on port 0. See keyboard.h.
 *
 * A title that waits on PRESS START is unreachable on a machine with no
 * controller plugged in, which is most machines someone brings this up on.
 * The whole point of a recompilation is to be able to look at the thing
 * running, and a build nobody can press a button in cannot be looked at.
 *
 * On by default (not on Android), with the original map by default; RECOMP_KEYBOARD=0 turns
 * it off, =1 on. It only ever answers for port 0, and is merged on top of a
 * pad connected there (input_core.c), so a real controller keeps working
 * beside it.
 *
 * Keys come from the game's window, which only receives them while it has
 * the focus, so typing in another window does not drive the game. Losing
 * the focus releases every key, or a key held across Alt-Tab or Cmd-Tab
 * would stay held for ever.
 */
#include "keyboard.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <stdatomic.h>
#include <string.h>

/* Reading this needs no lock. Each entry is written only by the window's
 * thread and read only by the game's poll, one byte at a time, and a press
 * seen a poll late is indistinguishable from one made a poll later. */
static volatile unsigned char s_key_down[256];

static void (*volatile s_activity)(void);
static int kb_on(void);
static int vk_mapped(int vk);

void xbox_InputKeyboardSetActivityHook(void (*fn)(void))
{
    s_activity = fn;
}

void xbox_InputKeySet(int vk, int down)
{
    if ((unsigned)vk < 256) {
        s_key_down[vk] = down ? 1 : 0;
        if (down && s_activity && vk_mapped(vk) && kb_on())
            s_activity();
    }
}

void xbox_InputKeysClear(void)
{
    memset((void *)s_key_down, 0, sizeof s_key_down);
}

int xbox_FramebufferKeyDown(int vk)
{
    if ((unsigned)vk > 255)
        return 0;
    return s_key_down[vk] != 0;
}

/* Default bindings on every host. Driving is on the
 * letters and the arrows both: W and Up the accelerator (right trigger), S
 * and Down the brake (left trigger), A D and Left Right the left stick. The
 * arrows are also the d-pad, so they move through the menus; a menu takes
 * the d-pad and the stick as one direction (checked on the game, BO3), and
 * driving ignores the d-pad, so one press of an arrow is not two inputs
 * anywhere. Space is A (boost, select), Backspace B (Crashbreaker, back),
 * Shift X (look back), Ctrl Y (change view), Q and E the white and black
 * buttons (E: the next track), Enter Start, Esc Back. */
const xbox_key_row xbox_key_map[] = {
    { "Up arrow",    { XBOX_VK_UP },     XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_UP,    0, "D-pad up" },
    { "Down arrow",  { XBOX_VK_DOWN },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_DOWN,  0, "D-pad down" },
    { "Left arrow",  { XBOX_VK_LEFT },   XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_LEFT,  0, "D-pad left" },
    { "Right arrow", { XBOX_VK_RIGHT },  XBOX_KEY_BUTTON, XBOX_GAMEPAD_DPAD_RIGHT, 0, "D-pad right" },
    { "Enter",       { XBOX_VK_RETURN }, XBOX_KEY_BUTTON, XBOX_GAMEPAD_START,      0, "START" },
    { "Esc",         { XBOX_VK_ESCAPE }, XBOX_KEY_BUTTON, XBOX_GAMEPAD_BACK,       0, "BACK" },
    { "Space",       { XBOX_VK_SPACE },  XBOX_KEY_ANALOG, XBOX_BUTTON_A,           0, "A" },
    { "Backspace",   { XBOX_VK_BACK },   XBOX_KEY_ANALOG, XBOX_BUTTON_B,           0, "B" },
    { "Shift",       { XBOX_VK_SHIFT },  XBOX_KEY_ANALOG, XBOX_BUTTON_X,           0, "X" },
    { "Ctrl",        { XBOX_VK_CONTROL },XBOX_KEY_ANALOG, XBOX_BUTTON_Y,           0, "Y" },
    { "Q",           { 'Q' },            XBOX_KEY_ANALOG, XBOX_BUTTON_WHITE,       0, "White" },
    { "E",           { 'E' },            XBOX_KEY_ANALOG, XBOX_BUTTON_BLACK,       0, "Black" },
    { "W or Up arrow",    { 'W', XBOX_VK_UP },    XBOX_KEY_ANALOG, XBOX_BUTTON_RTRIGGER, 0, "Right trigger" },
    { "S or Down arrow",  { 'S', XBOX_VK_DOWN },  XBOX_KEY_ANALOG, XBOX_BUTTON_LTRIGGER, 0, "Left trigger" },
    { "A or Left arrow",  { 'A', XBOX_VK_LEFT },  XBOX_KEY_AXIS, XBOX_KEY_LX, -1, "Left stick left" },
    { "D or Right arrow", { 'D', XBOX_VK_RIGHT }, XBOX_KEY_AXIS, XBOX_KEY_LX, +1, "Left stick right" },
};
const size_t xbox_key_map_count = sizeof xbox_key_map / sizeof xbox_key_map[0];

/* Amped needs both sticks; keep the shared driving map unchanged unless the
 * project launcher explicitly opts in. The option is fixed on first use. */
static int amped_axes_on(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("AMPED_KEYBOARD_AXES");
        enabled = v && strcmp(v, "1") == 0;
    }
    return enabled;
}

/* Extra directions used by Amped, following the original shared map. */
static const xbox_key_row extra_rows[] = {
    {"R", {'R'}, XBOX_KEY_AXIS, XBOX_KEY_LY,  1, "Left stick up"},
    {"F", {'F'}, XBOX_KEY_AXIS, XBOX_KEY_LY, -1, "Left stick down"},
    {"J", {'J'}, XBOX_KEY_AXIS, XBOX_KEY_RX, -1, "Right stick left"},
    {"L", {'L'}, XBOX_KEY_AXIS, XBOX_KEY_RX,  1, "Right stick right"},
    {"I", {'I'}, XBOX_KEY_AXIS, XBOX_KEY_RY,  1, "Right stick up"},
    {"K", {'K'}, XBOX_KEY_AXIS, XBOX_KEY_RY, -1, "Right stick down"},
    {"", {0}, XBOX_KEY_BUTTON, XBOX_GAMEPAD_LEFT_THUMB, 0, "Left stick click"},
    {"", {0}, XBOX_KEY_BUTTON, XBOX_GAMEPAD_RIGHT_THUMB, 0, "Right stick click"}
};
enum { BINDING_COUNT = sizeof xbox_key_map / sizeof *xbox_key_map
                     + sizeof extra_rows / sizeof *extra_rows };
_Static_assert(BINDING_COUNT == AK_COUNT, "binding IDs must match their saved rows");
/* Zero uses both original keys. An override replaces the entire action. */
static atomic_uchar overrides[BINDING_COUNT];
static atomic_uint binding_generation;
unsigned amped_binding_generation(void) { return atomic_load(&binding_generation); }

static const xbox_key_row *binding_row(int i)
{
    return (size_t)i < xbox_key_map_count ? &xbox_key_map[i] : &extra_rows[i - xbox_key_map_count];
}
int amped_binding_count(void) { return BINDING_COUNT; }
const char *amped_binding_action(int i) { return binding_row(i)->guest; }
static const char *key_name(int vk)
{
    static const char letters[][2] = {
        "A","B","C","D","E","F","G","H","I","J","K","L","M",
        "N","O","P","Q","R","S","T","U","V","W","X","Y","Z"
    };
    static const char digits[][2] = {"0","1","2","3","4","5","6","7","8","9"};
    if (vk >= 'A' && vk <= 'Z') return letters[vk-'A'];
    if (vk >= '0' && vk <= '9') return digits[vk-'0'];
    switch (vk) {
    case XBOX_VK_BACK: return "Backspace";
    case XBOX_VK_RETURN: return "Enter";
    case XBOX_VK_SHIFT: return "Shift";
    case XBOX_VK_CONTROL: return "Ctrl";
    case XBOX_VK_ESCAPE: return "Esc";
    case XBOX_VK_SPACE: return "Space";
    case XBOX_VK_LEFT: return "Left";
    case XBOX_VK_RIGHT: return "Right";
    case XBOX_VK_UP: return "Up";
    case XBOX_VK_DOWN: return "Down";
    }
    return NULL;
}
const char *amped_binding_primary(int row)
{
    int key = atomic_load(&overrides[row]);
    const char *name = key_name(key ? key : binding_row(row)->vk[0]);
    return name ? name : "Unbound";
}
const char *amped_binding_name(int row)
{
    int vk = atomic_load(&overrides[row]);
    if (vk) return key_name(vk);
    const char *name = binding_row(row)->keys;
    return *name ? name : "Unbound";
}
static int uses_key(int i, int vk)
{
    int code = atomic_load(&overrides[i]);
    const xbox_key_row *row = binding_row(i);
    return vk && (code ? code == vk : (row->vk[0] == vk || row->vk[1] == vk));
}
static int active_rows(void)
{
    return amped_axes_on() ? BINDING_COUNT : (int)xbox_key_map_count;
}
static int vk_mapped(int vk)
{
    for (int i = 0, n = active_rows(); i < n; ++i)
        if (uses_key(i, vk)) return 1;
    return 0;
}
static int row_held(int i)
{
    int code = atomic_load(&overrides[i]);
    if (code) return xbox_FramebufferKeyDown(code);
    const xbox_key_row *row = binding_row(i);
    return (row->vk[0] && xbox_FramebufferKeyDown(row->vk[0]))
        || (row->vk[1] && xbox_FramebufferKeyDown(row->vk[1]));
}
#ifdef _WIN32
/* Load before polling begins. Keep the small versioned map beside settings.
 * Replace the file first so an I/O failure leaves the active map intact. */
static wchar_t binding_path[32768];
void amped_bindings_load(void)
{
    const wchar_t *settings = _wgetenv(L"RECOMP_SETTINGS");
    if (!settings || !*settings) return;
    const wchar_t *slash = wcsrchr(settings, L'\\'), *other = wcsrchr(settings, L'/');
    if (!slash || (other && other > slash)) slash = other;
    size_t dir = slash ? (size_t)(slash - settings + 1) : 0;
    if (dir + 40 >= sizeof binding_path / sizeof *binding_path) return;
    wmemcpy(binding_path, settings, dir);
    wcscpy(binding_path + dir, L"keyboard-v1.cfg");
    FILE *f = _wfopen(binding_path, L"rb");
    if (!f) return;
    unsigned char keys[BINDING_COUNT];
    int valid = fread(keys, 1, sizeof keys, f) == sizeof keys && fgetc(f) == EOF;
    fclose(f);
    for (int i = 0; valid && i < BINDING_COUNT; ++i) {
        if (!keys[i]) continue;
        if (!key_name(keys[i])) valid = 0;
        for (int j = 0; j < BINDING_COUNT; ++j) {
            if (j == i) continue;
            const xbox_key_row *row = binding_row(j);
            if (keys[j] ? keys[i] == keys[j] : (keys[i] == row->vk[0] || keys[i] == row->vk[1]))
                valid = 0;
        }
    }
    if (valid) for (int i = 0; i < BINDING_COUNT; ++i) atomic_store(&overrides[i], keys[i]);
    else fprintf(stderr, "[INPUT] Invalid keyboard bindings; using defaults.\n");
}
int amped_binding_save(int row, int vk)
{
    if (row < -1 || row >= BINDING_COUNT || !*binding_path) return -1;
    if (row >= 0) {
        if (!key_name(vk)) return -1;
        if (uses_key(row, vk)) return 0;
        for (int i = 0; i < BINDING_COUNT; ++i)
            if (i != row && uses_key(i, vk)) return i + 1;
    }
    unsigned char keys[BINDING_COUNT];
    for (int i = 0; i < BINDING_COUNT; ++i)
        keys[i] = row < 0 ? 0 : (i == row ? vk : atomic_load(&overrides[i]));
    wchar_t temporary[32768];
    swprintf(temporary, sizeof temporary / sizeof *temporary, L"%ls.%lu.tmp", binding_path, GetCurrentProcessId());
    FILE *f = _wfopen(temporary, L"wb");
    if (!f) return -1;
    int good = fwrite(keys, 1, sizeof keys, f) == sizeof keys;
    if (fclose(f) != 0 || !good || !MoveFileExW(temporary, binding_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary);
        return -1;
    }
    for (int i = 0; i < BINDING_COUNT; ++i) atomic_store(&overrides[i], keys[i]);
    atomic_fetch_add(&binding_generation, 1);
    return 0;
}
#endif

void xbox_InputKeyboardState(XBOX_INPUT_STATE *out)
{
    static DWORD packet;
    /* Per thumb axis, whether a key holds it each way: a digital key means
     * full deflection, and opposite keys together cancel. */
    int pos[4] = { 0, 0, 0, 0 }, neg[4] = { 0, 0, 0, 0 }, axis[4];

    memset(out, 0, sizeof *out);
    for (int i = 0, count = active_rows(); i < count; ++i) {
        const xbox_key_row *r = binding_row(i);
        if (!row_held(i))
            continue;
        switch (r->kind) {
        case XBOX_KEY_BUTTON:
            out->Gamepad.wButtons |= r->target;
            break;
        case XBOX_KEY_ANALOG:
            /* Analog on the console, so a key is 255 rather than a flag --
             * a title that reads these as a pressure never sees a press if
             * they are 1. */
            out->Gamepad.bAnalogButtons[r->target] = 255;
            break;
        case XBOX_KEY_AXIS:
            if (r->sign > 0) pos[r->target] = 1; else neg[r->target] = 1;
            break;
        }
    }
    for (int a = 0; a < 4; a++)
        axis[a] = (pos[a] - neg[a]) * 32767;
    out->Gamepad.sThumbLX = (SHORT)axis[XBOX_KEY_LX];
    out->Gamepad.sThumbLY = (SHORT)axis[XBOX_KEY_LY];
    out->Gamepad.sThumbRX = (SHORT)axis[XBOX_KEY_RX];
    out->Gamepad.sThumbRY = (SHORT)axis[XBOX_KEY_RY];

    /* The title's input layer looks for button edges, so the packet number
     * has to move whenever the state does or a press is never noticed. */
    out->dwPacketNumber = ++packet;
}

/* On unless RECOMP_KEYBOARD starts with 0. Not on Android unless it is set
 * to 1: a handheld's own buttons can reach SDL as key events as well as pad
 * buttons, and the keys would add a Start to every A. */
static int kb_on(void)
{
#if defined(__ANDROID__)
    return recomp_env_on(RENV_KEYBOARD);
#else
    const char *v = recomp_env(RENV_KEYBOARD);
    return !(v && *v == '0');
#endif
}

int xbox_InputKeyboardPoll(XBOX_INPUT_STATE *out)
{
    if (!kb_on())
        return 0;
    xbox_InputKeyboardState(out);
    return 1;
}

static const char *const k_readme_head[] = {
    "| Key | Guest control |",
    "|---|---|",
};

size_t xbox_InputKeyMapReadmeRow(size_t i, char *buf, size_t size)
{
    const size_t nh = sizeof k_readme_head / sizeof k_readme_head[0];
    int n;

    if (!buf || !size)
        return 0;
    if (i < nh)
        n = snprintf(buf, size, "%s", k_readme_head[i]);
    else if (i - nh < xbox_key_map_count)
        n = snprintf(buf, size, "| %s | %s |",
                     xbox_key_map[i - nh].keys, xbox_key_map[i - nh].guest);
    else
        return 0;
    return n > 0 ? (size_t)n : 0;
}
