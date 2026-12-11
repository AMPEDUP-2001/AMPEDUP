#include "keyboard.h"
#include "pad_glyphs.h"
#include <stdio.h>
#include <string.h>
#include <wchar.h>

extern int amped_keyboard_prompt(const char *, char *, unsigned);
extern unsigned amped_keyboard_tip(const char *, const unsigned char *, unsigned, uint16_t *, unsigned);
#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); return 1; } } while (0)
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    amped_bindings_load();
    int write = !strcmp(argv[1], "save");
    if (write) {
        CHECK(amped_binding_save(AK_A, 'Q') == AK_WHITE + 1);
        CHECK(amped_binding_save(AK_A, 'V') == 0);
        CHECK(amped_binding_save(AK_LX_NEG, 'Z') == 0);
        CHECK(amped_binding_save(AK_RCLICK, 'C') == 0);
    }
    CHECK(!strcmp(amped_binding_name(AK_A), "V"));
    xbox_InputKeySet('V', 1);
    xbox_InputKeySet('Z', 1);
    xbox_InputKeySet('C', 1);
    XBOX_INPUT_STATE state;
    xbox_InputKeyboardState(&state);
    CHECK(state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] == 255);
    CHECK(state.Gamepad.sThumbLX == -32767);
    CHECK(state.Gamepad.wButtons & XBOX_GAMEPAD_RIGHT_THUMB);
    xbox_InputKeysClear();
    xbox_InputKeySet(XBOX_VK_SPACE, 1);
    xbox_InputKeySet('A', 1);
    xbox_InputKeyboardState(&state);
    CHECK(!state.Gamepad.bAnalogButtons[XBOX_BUTTON_A] && !state.Gamepad.sThumbLX);
    char out[128];
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_KEYBOARD, 0);
    CHECK(amped_keyboard_prompt("\002Select", out, sizeof out) && !strcmp(out, "V Select"));
    CHECK(!amped_keyboard_prompt("\002Select", out, 3));
    CHECK(amped_keyboard_prompt("\003Back", out, sizeof out) && !strcmp(out, "Bksp Back"));
    const wchar_t tip[] = L"Hold \002, \004 or \005.";
    uint16_t wide[128] = {0};
    unsigned n = amped_keyboard_tip("HudTutorText4", (const unsigned char *)tip, wcslen(tip), wide, 128);
    CHECK(n && !wcscmp((wchar_t *)wide, L"Hold V, Shift or Ctrl."));
    CHECK(amped_keyboard_prompt("\026\022 Change", out, sizeof out) && !strcmp(out, "Left/Right Change"));
    const wchar_t jump[] = L"\002/Cliquer\034";
    n = amped_keyboard_tip("Controller_AButtonRightThumb", (const unsigned char *)jump, wcslen(jump), wide, 128);
    CHECK(n == 5 && !wmemcmp((wchar_t *)wide, L"V / C", n));
    xbox_InputSetActivePad(XBOX_PAD_FAMILY_XBOX_MODERN, 0);
    CHECK(!amped_keyboard_prompt("\002Select", out, sizeof out));
    CHECK(!amped_keyboard_tip("HudTutorText4", (const unsigned char *)tip, wcslen(tip), wide, 128));
    if (!write) {
        CHECK(amped_binding_save(-1, 0) == 0);
        CHECK(!strcmp(amped_binding_name(AK_A), "Space"));
    }
    return 0;
}
