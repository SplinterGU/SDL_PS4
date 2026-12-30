/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2021 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_PS4

/* USB keyboard and mouse (libSceKeyboard, libSceMouse). Polled from PS4_PumpEvents. */

#include <stdbool.h>
#include <stdint.h>
#include <orbis/Sysmodule.h>
#include <orbis/UserService.h>
#include <orbis/Keyboard.h>

#include "../../events/SDL_keyboard_c.h"
#include "../../events/SDL_mouse_c.h"
#include "SDL_events.h"
#include "SDL_log.h"
#include "SDL_ps4input.h"

/* orbis/Mouse.h has no signatures: declared here. */
typedef struct PS4_MouseData
{
    uint64_t timestamp;
    uint8_t connected;
    uint32_t buttons;
    int32_t x_axis;
    int32_t y_axis;
    int32_t wheel;
    int32_t tilt;
    uint8_t reserved[8];
} PS4_MouseData;

int32_t sceMouseInit(void);
int32_t sceMouseOpen(int32_t user_id, int32_t type, int32_t index, const void *param);
int32_t sceMouseRead(int32_t handle, PS4_MouseData *data, int32_t num);
int32_t sceMouseClose(int32_t handle);

#define PS4_MOUSE_READS 16

static int32_t keyboard_handle = -1;
static int32_t mouse_handle = -1;
static uint8_t keys_down[SDL_NUM_SCANCODES];
static uint32_t mouse_buttons = 0;

void
PS4_InitInput(void)
{
    int32_t user = 0;
    int ret;

    SDL_memset(keys_down, 0, sizeof(keys_down));
    mouse_buttons = 0;

    ret = sceUserServiceGetInitialUser(&user);
    if (ret != 0) {
        SDL_Log("PS4_InitInput: sceUserServiceGetInitialUser failed (0x%08x)\n", ret);
        return;
    }

    /* Neither device is required: failures are only logged. */
    ret = sceSysmoduleLoadModule(ORBIS_SYSMODULE_KEYBOARD);
    if (ret == 0) {
        sceKeyboardInit();
        keyboard_handle = sceKeyboardOpen(user, 0, 0, NULL);
    }
    SDL_Log("PS4_InitInput: keyboard module 0x%08x, handle 0x%08x\n", ret, keyboard_handle);

    ret = sceSysmoduleLoadModule(ORBIS_SYSMODULE_MOUSE);
    if (ret == 0) {
        sceMouseInit();
        mouse_handle = sceMouseOpen(user, 0, 0, NULL);
    }
    SDL_Log("PS4_InitInput: mouse module 0x%08x, handle 0x%08x\n", ret, mouse_handle);
}

static void
PS4_SendKeyText(const OrbisKeyboardData *data, int scancode)
{
    OrbisKeyboardKey2Char k2c;
    char text[5];
    Uint32 c;

    if (!SDL_IsTextInputActive()) {
        return;
    }
    /* no text for shortcuts (ctrl, or left alt; right alt is AltGr) */
    if (data->mods & (ORBIS_KEYBOARD_MOD_LEFT_CTRL | ORBIS_KEYBOARD_MOD_RIGHT_CTRL | ORBIS_KEYBOARD_MOD_LEFT_ALT)) {
        return;
    }
    SDL_zero(k2c);
    if (sceKeyboardGetKey2Char(keyboard_handle, false, data->locks, data->mods, scancode, &k2c) < 0 || !k2c.ok) {
        return;
    }
    c = (Uint32) k2c.keycode & 0xffff;
    if (c < 32 || c == 127) {
        return;
    }
    if (c < 0x80) {
        text[0] = (char) c;
        text[1] = '\0';
    } else if (c < 0x800) {
        text[0] = (char) (0xc0 | (c >> 6));
        text[1] = (char) (0x80 | (c & 0x3f));
        text[2] = '\0';
    } else {
        text[0] = (char) (0xe0 | (c >> 12));
        text[1] = (char) (0x80 | ((c >> 6) & 0x3f));
        text[2] = (char) (0x80 | (c & 0x3f));
        text[3] = '\0';
    }
    SDL_SendKeyboardText(text);
}

static void
PS4_PollKeyboard(void)
{
    OrbisKeyboardData data;
    uint8_t now[SDL_NUM_SCANCODES];
    int i;

    if (keyboard_handle < 0) {
        return;
    }

    SDL_zero(data);
    SDL_memset(now, 0, sizeof(now));

    if (sceKeyboardReadState(keyboard_handle, &data) == 0) {
        for (i = 0; i < data.nkeys && i < (int) SDL_arraysize(data.keycodes); i++) {
            /* HID usage ids, same numbering as SDL scancodes */
            if (data.keycodes[i] >= SDL_SCANCODE_A && data.keycodes[i] < SDL_NUM_SCANCODES) {
                now[data.keycodes[i]] = 1;
            }
        }
        /* modifier bits: LCtrl, LShift, LAlt, LGui, RCtrl, RShift, RAlt, RGui */
        for (i = 0; i < 8; i++) {
            if (data.mods & (1u << i)) {
                now[SDL_SCANCODE_LCTRL + i] = 1;
            }
        }
    }

    /* modifiers first, so that they apply to the keys of the same poll */
    for (i = SDL_SCANCODE_LCTRL; i <= SDL_SCANCODE_RGUI; i++) {
        if (now[i] != keys_down[i]) {
            SDL_SendKeyboardKey(now[i] ? SDL_PRESSED : SDL_RELEASED, (SDL_Scancode) i);
            keys_down[i] = now[i];
        }
    }
    for (i = SDL_SCANCODE_A; i < SDL_NUM_SCANCODES; i++) {
        if (now[i] != keys_down[i]) {
            SDL_SendKeyboardKey(now[i] ? SDL_PRESSED : SDL_RELEASED, (SDL_Scancode) i);
            if (now[i]) {
                PS4_SendKeyText(&data, i);
            }
            keys_down[i] = now[i];
        }
    }
}

static void
PS4_PollMouse(void)
{
    static const struct { uint32_t mask; Uint8 button; } buttons[] = {
        { 0x01, SDL_BUTTON_LEFT }, { 0x02, SDL_BUTTON_RIGHT }, { 0x04, SDL_BUTTON_MIDDLE },
        { 0x08, SDL_BUTTON_X1 }, { 0x10, SDL_BUTTON_X2 }
    };
    PS4_MouseData data[PS4_MOUSE_READS];
    SDL_Window *window;
    int count, i, b;

    if (mouse_handle < 0) {
        return;
    }

    count = sceMouseRead(mouse_handle, data, PS4_MOUSE_READS);
    window = SDL_GetMouseFocus();

    for (i = 0; i < count && i < PS4_MOUSE_READS; i++) {
        uint32_t state = data[i].connected ? data[i].buttons : 0;

        if (data[i].connected && (data[i].x_axis || data[i].y_axis)) {
            SDL_SendMouseMotion(window, 0, 1, data[i].x_axis, data[i].y_axis);
        }
        for (b = 0; b < (int) SDL_arraysize(buttons); b++) {
            if ((state ^ mouse_buttons) & buttons[b].mask) {
                SDL_SendMouseButton(window, 0, (state & buttons[b].mask) ? SDL_PRESSED : SDL_RELEASED, buttons[b].button);
            }
        }
        mouse_buttons = state;
        if (data[i].connected && (data[i].wheel || data[i].tilt)) {
            SDL_SendMouseWheel(window, 0, (float) data[i].tilt, (float) data[i].wheel, SDL_MOUSEWHEEL_NORMAL);
        }
    }
}

void
PS4_PollInput(void)
{
    PS4_PollKeyboard();
    PS4_PollMouse();
}

void
PS4_QuitInput(void)
{
    if (keyboard_handle >= 0) {
        sceKeyboardClose(keyboard_handle);
        keyboard_handle = -1;
    }
    if (mouse_handle >= 0) {
        sceMouseClose(mouse_handle);
        mouse_handle = -1;
    }
}

#endif /* SDL_VIDEO_DRIVER_PS4 */
