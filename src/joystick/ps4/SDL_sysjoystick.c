/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2015 Sam Lantinga <slouken@libsdl.org>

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

#if SDL_JOYSTICK_PS4

/* This is the PS4 implementation of the SDL joystick API */
#include <orbis/Pad.h>
#include <orbis/UserService.h>

#include "../SDL_sysjoystick.h"
#include "SDL_events.h"
#include "SDL_error.h"
#include "SDL_timer.h"

#define ORBIS_USER_SERVICE_USER_ID_INVALID 0xFFFFFFFF
#define ORBIS_PAD_ERROR_ALREADY_OPENED 0x80920004
#define ORBIS_PAD_ERROR_DEVICE_NOT_CONNECTED 0x80920007

#define ORBIS_PAD_BUTTON_DUMMY 0
#define ORBIS_PAD_AXIS_LX   0
#define ORBIS_PAD_AXIS_LY   1
#define ORBIS_PAD_AXIS_RX   2
#define ORBIS_PAD_AXIS_RY   3
#define ORBIS_PAD_AXIS_L2   4
#define ORBIS_PAD_AXIS_R2   5

extern void PS4_LoadModules();

/* Un hueco por mando que la consola puede tener. "instance" es el identificador de SDL: nuevo en cada conexion y fijo
   hasta que ese mando se desconecta, para que quitar un mando no cambie el de los demas. */
typedef struct {
    int used;
    int32_t user;               /* usuario de la consola al que pertenece */
    int handle;                 /* acceso scePad; se conserva mientras el usuario siga activo */
    SDL_JoystickID instance;    /* -1: sin mando conectado */
    SDL_bool sensors;
    unsigned int buttons;
    unsigned char axes[6];
} PS4_Pad;

static PS4_Pad pads[ORBIS_USER_SERVICE_MAX_LOGIN_USERS];
static int SDL_numjoysticks = 0;     /* mandos conectados */

static PS4_Pad *PS4_PadByInstance(SDL_JoystickID instance) {
    int i;
    for (i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        if (pads[i].used && instance >= 0 && pads[i].instance == instance) {
            return &pads[i];
        }
    }
    return NULL;
}

/* mando conectado numero "device_index" de la lista de SDL */
static PS4_Pad *PS4_PadByIndex(int device_index) {
    int i;
    for (i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        if (pads[i].used && pads[i].instance >= 0 && device_index-- == 0) {
            return &pads[i];
        }
    }
    return NULL;
}

// "Sony DualShock 4 V2" buttons layout
static const unsigned int button_map[] = {
        ORBIS_PAD_BUTTON_CROSS,     // a:b0
        ORBIS_PAD_BUTTON_CIRCLE,    // b:b1
        ORBIS_PAD_BUTTON_SQUARE,    // x:b2
        ORBIS_PAD_BUTTON_TRIANGLE,  // y:b3
        ORBIS_PAD_BUTTON_OPTIONS,   // back:b4
        ORBIS_PAD_BUTTON_DUMMY,     // guide:b5
        ORBIS_PAD_BUTTON_TOUCH_PAD, // start:b6
        ORBIS_PAD_BUTTON_L3,        // leftstick:b7
        ORBIS_PAD_BUTTON_R3,        // rightstick:b8
        ORBIS_PAD_BUTTON_L1,        // leftshoulder:b9
        ORBIS_PAD_BUTTON_R1,        // rightshoulder:b10
        ORBIS_PAD_BUTTON_UP,        // dpup:b11
        ORBIS_PAD_BUTTON_DOWN,      // dpdown:b12
        ORBIS_PAD_BUTTON_LEFT,      // dpleft:b13
        ORBIS_PAD_BUTTON_RIGHT,     // dpright:b14
        ORBIS_PAD_BUTTON_L2,        // lefttrigger:b15
        ORBIS_PAD_BUTTON_R2         // righttrigger:b16
};

/* Map analog inputs to -32768 -> 32767 */
static int analog_map[256];

typedef struct {
    int x;
    int y;
} point;

/* 4 points define the bezier-curve. */
/* The Vita has a good amount of analog travel, so use a linear curve */
static point a = {0, 0};
static point b = {0, 0};
static point c = {128, 32767};
static point d = {128, 32767};

/* simple linear interpolation between two points */
static SDL_INLINE void lerp(point *dest, point *first, point *second, float t) {
    dest->x = first->x + (second->x - first->x) * t;
    dest->y = first->y + (second->y - first->y) * t;
}

/* evaluate a point on a bezier-curve. t goes from 0 to 1.0 */
static int calc_bezier_y(float t) {
    point ab, bc, cd, abbc, bccd, dest;
    lerp(&ab, &a, &b, t);           /* point between a and b */
    lerp(&bc, &b, &c, t);           /* point between b and c */
    lerp(&cd, &c, &d, t);           /* point between c and d */
    lerp(&abbc, &ab, &bc, t);       /* point between ab and bc */
    lerp(&bccd, &bc, &cd, t);       /* point between bc and cd */
    lerp(&dest, &abbc, &bccd, t);   /* point on the bezier-curve */
    return dest.y;
}

void PS4_JoystickDetect() {
    static Uint32 next = 0;
    OrbisUserServiceLoginUserIdList users;
    OrbisPadData data;
    int i, j;
    const Uint32 now = SDL_GetTicks();

    if (next && !SDL_TICKS_PASSED(now, next)) {
        return;
    }
    next = now + 500;

    if (sceUserServiceGetLoginUserIdList(&users) != 0) {
        return;
    }

    /* un hueco por usuario activo */
    for (i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        int free_slot = -1, found = 0;
        if (users.userId[i] == ORBIS_USER_SERVICE_USER_ID_INVALID) {
            continue;
        }
        for (j = 0; j < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; j++) {
            if (pads[j].used && pads[j].user == users.userId[i]) {
                found = 1;
            } else if (!pads[j].used && free_slot < 0) {
                free_slot = j;
            }
        }
        if (!found && free_slot >= 0) {
            int handle = scePadGetHandle(users.userId[i], 0, 0);
            if (handle < 0) {
                handle = scePadOpen(users.userId[i], 0, 0, NULL);
            }
            if (handle >= 0) {
                SDL_zero(pads[free_slot]);
                pads[free_slot].used = 1;
                pads[free_slot].user = users.userId[i];
                pads[free_slot].handle = handle;
                pads[free_slot].instance = -1;
            }
        }
    }

    /* conexiones y desconexiones */
    for (i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        PS4_Pad *p = &pads[i];
        int logged = 0, connected;

        if (!p->used) {
            continue;
        }
        for (j = 0; j < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; j++) {
            logged |= (users.userId[j] == p->user);
        }
        connected = logged && scePadReadState(p->handle, &data) == 0 && data.connected;

        if (connected && p->instance < 0) {
            p->instance = SDL_GetNextJoystickInstanceID();
            p->sensors = SDL_FALSE;
            SDL_numjoysticks++;
            SDL_PrivateJoystickAdded(p->instance);
        } else if (!connected && p->instance >= 0) {
            const SDL_JoystickID instance = p->instance;
            p->instance = -1;
            p->sensors = SDL_FALSE;
            SDL_numjoysticks--;
            SDL_PrivateJoystickRemoved(instance);
        }
        if (!logged) {
            scePadClose(p->handle);
            p->used = 0;
        }
    }
}

/* Function to scan the system for joysticks.
 * Joystick 0 should be the system default joystick.
 * It should return number of joysticks, or -1 on an unrecoverable fatal error.
 */
int PS4_JoystickInit(void) {
    int i;
    uint32_t ret;

    // initialize modules if not already done
    PS4_LoadModules();

    ret = scePadInit();
    if (ret != 0) {
        return SDL_SetError("PS4_JoystickInit: scePadInit failed (0x%08x)\n", ret);
    }

    /* Create an accurate map from analog inputs (0 to 255)
       to SDL joystick positions (-32768 to 32767) */
    for (i = 0; i < 128; i++) {
        float t = (float) i / 127.0f;
        analog_map[i + 128] = calc_bezier_y(t);
        analog_map[127 - i] = -1 * analog_map[i + 128];
    }

    PS4_JoystickDetect();

    return 0;
}

int PS4_JoystickGetCount() {
    return SDL_numjoysticks;
}

/* Function to perform the mapping from device index to the instance id for this index */
SDL_JoystickID PS4_JoystickGetDeviceInstanceID(int device_index) {
    PS4_Pad *p = PS4_PadByIndex(device_index);
    return p ? p->instance : -1;
}

/* Function to get the device-dependent name of a joystick */
const char *PS4_JoystickGetDeviceName(int index) {
    return "Sony DualShock 4 V2";
}

static int
PS4_JoystickGetDevicePlayerIndex(int device_index) {
    return -1;
}

static void
PS4_JoystickSetDevicePlayerIndex(int device_index, int player_index) {
}

/* Function to open a joystick for use.
   The joystick to open is specified by the device index.
   This should fill the nbuttons and naxes fields of the joystick structure.
   It returns 0, or -1 if there is an error.
 */
int PS4_JoystickOpen(SDL_Joystick *joystick, int device_index) {
    PS4_Pad *p = PS4_PadByIndex(device_index);

    if (!p) {
        return SDL_SetError("PS4_JoystickOpen: invalid device index: %i\n", device_index);
    }

    joystick->nbuttons = SDL_arraysize(button_map);
    joystick->naxes = 6;
    joystick->nhats = 1;
    joystick->instance_id = p->instance;

    /* estado de partida: palancas al centro, gatillos sueltos */
    p->buttons = 0;
    p->axes[0] = p->axes[1] = p->axes[2] = p->axes[3] = 128;
    p->axes[4] = p->axes[5] = 0;

    SDL_PrivateJoystickAddSensor(joystick, SDL_SENSOR_GYRO, 250.0f);
    SDL_PrivateJoystickAddSensor(joystick, SDL_SENSOR_ACCEL, 250.0f);

    return 0;
}

/* Function to update the state of a joystick - called as a device poll.
 * This function shouldn't update the joystick structure directly,
 * but instead should call SDL_PrivateJoystick*() to deliver events
 * and update joystick device state.
 */
static void PS4_JoystickUpdate(SDL_Joystick *joystick) {
    int i;
    unsigned int buttons, changed;
    unsigned char hat = 0;
    unsigned char axes[6];
    OrbisPadData pad;
    PS4_Pad *p = PS4_PadByInstance(SDL_JoystickInstanceID(joystick));

    if (!p || scePadReadState(p->handle, &pad) != 0 || !pad.connected) {
        return;
    }

    if (p->sensors) {
        /* La cabecera de OpenOrbis tiene cruzados los nombres: "vel" es la aceleracion (en G; en reposo, modulo 1) y
           "acell" la velocidad angular (rad/s). Los ejes del DualShock 4 son los de SDL. */
        float accel[3] = { pad.vel.x * SDL_STANDARD_GRAVITY, pad.vel.y * SDL_STANDARD_GRAVITY, pad.vel.z * SDL_STANDARD_GRAVITY };
        float gyro[3] = { pad.acell.x, pad.acell.y, pad.acell.z };
        SDL_PrivateJoystickSensor(joystick, SDL_SENSOR_ACCEL, accel, 3);
        SDL_PrivateJoystickSensor(joystick, SDL_SENSOR_GYRO, gyro, 3);
    }

    axes[ORBIS_PAD_AXIS_LX] = pad.leftStick.x;
    axes[ORBIS_PAD_AXIS_LY] = pad.leftStick.y;
    axes[ORBIS_PAD_AXIS_RX] = pad.rightStick.x;
    axes[ORBIS_PAD_AXIS_RY] = pad.rightStick.y;
    axes[ORBIS_PAD_AXIS_L2] = pad.analogButtons.l2;
    axes[ORBIS_PAD_AXIS_R2] = pad.analogButtons.r2;
    for (i = 0; i < 6; i++) {
        if (p->axes[i] != axes[i]) {
            SDL_PrivateJoystickAxis(joystick, i, analog_map[axes[i]]);
            p->axes[i] = axes[i];
        }
    }

    buttons = pad.buttons;
    changed = p->buttons ^ buttons;
    p->buttons = buttons;

    if (changed) {
        for (i = 0; i < SDL_arraysize(button_map); i++) {
            if (changed & button_map[i]) {
                SDL_PrivateJoystickButton(joystick, i, (buttons & button_map[i]) ? SDL_PRESSED : SDL_RELEASED);
            }
        }
        /* la cruceta segun todo lo pulsado, no solo lo que acaba de cambiar */
        if (buttons & ORBIS_PAD_BUTTON_UP) hat |= SDL_HAT_UP;
        if (buttons & ORBIS_PAD_BUTTON_DOWN) hat |= SDL_HAT_DOWN;
        if (buttons & ORBIS_PAD_BUTTON_LEFT) hat |= SDL_HAT_LEFT;
        if (buttons & ORBIS_PAD_BUTTON_RIGHT) hat |= SDL_HAT_RIGHT;
        SDL_PrivateJoystickHat(joystick, 0, hat);
    }
}

/* Function to close a joystick after use */
void PS4_JoystickClose(SDL_Joystick *joystick) {
    PS4_Pad *p = PS4_PadByInstance(SDL_JoystickInstanceID(joystick));

    /* el acceso scePad se conserva: el mismo usuario puede volver a conectar */
    if (p) {
        p->sensors = SDL_FALSE;
    }
}

/* Function to perform any system-specific joystick related cleanup */
void PS4_JoystickQuit(void) {
}

SDL_JoystickGUID PS4_JoystickGetDeviceGUID(int device_index) {
    SDL_JoystickGUID guid;
    /* the GUID is just the first 16 chars of the name for now */
    const char *name = PS4_JoystickGetDeviceName(device_index);
    SDL_zero(guid);
    SDL_memcpy(&guid, name, SDL_min(sizeof(guid), SDL_strlen(name)));
    return guid;
}

static int
PS4_JoystickRumble(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble) {
    PS4_Pad *p = PS4_PadByInstance(SDL_JoystickInstanceID(joystick));
    OrbisPadVibeParam param = {high_frequency_rumble / 256, low_frequency_rumble / 256};

    if (!p) {
        return SDL_SetError("PS4_JoystickRumble: joystick disconnected\n");
    }
    scePadSetVibration(p->handle, &param);

    return 0;
}

static int
PS4_JoystickRumbleTriggers(SDL_Joystick *joystick, Uint16 left, Uint16 right) {
    return SDL_Unsupported();
}

static Uint32
PS4_JoystickGetCapabilities(SDL_Joystick *joystick) {
    // always return LED and rumble supported for now
    return SDL_JOYCAP_LED | SDL_JOYCAP_RUMBLE;
}


static int
PS4_JoystickSetLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue) {
    PS4_Pad *p = PS4_PadByInstance(SDL_JoystickInstanceID(joystick));
    OrbisPadColor color = {red, green, blue, 255};

    if (!p) {
        return SDL_SetError("PS4_JoystickSetLED: joystick disconnected\n");
    }
    scePadSetLightBar(p->handle, &color);

    return 0;
}

static int
PS4_JoystickSendEffect(SDL_Joystick *joystick, const void *data, int size) {
    return SDL_Unsupported();
}

static int
PS4_JoystickSetSensorsEnabled(SDL_Joystick *joystick, SDL_bool enabled) {
    PS4_Pad *p = PS4_PadByInstance(SDL_JoystickInstanceID(joystick));

    if (!p) {
        return SDL_SetError("PS4_JoystickSetSensorsEnabled: joystick disconnected\n");
    }
    ((void (*)(int, int)) scePadSetMotionSensorState)(p->handle, enabled);
    p->sensors = enabled;
    return 0;
}

static SDL_bool
PS4_JoystickGetGamepadMapping(int device_index, SDL_GamepadMapping *out) {
    out->a.kind = EMappingKind_Button;
    out->a.target = 0;
    out->b.kind = EMappingKind_Button;
    out->b.target = 1;
    out->x.kind = EMappingKind_Button;
    out->x.target = 2;
    out->y.kind = EMappingKind_Button;
    out->y.target = 3;
    out->back.kind = EMappingKind_Button;
    out->back.target = 4;
    //out->guide.kind = EMappingKind_Button;
    //out->guide.target = 5;
    out->start.kind = EMappingKind_Button;
    out->start.target = 6;
    out->leftstick.kind = EMappingKind_Button;
    out->leftstick.target = 7;
    out->rightstick.kind = EMappingKind_Button;
    out->rightstick.target = 8;
    out->leftshoulder.kind = EMappingKind_Button;
    out->leftshoulder.target = 9;
    out->rightshoulder.kind = EMappingKind_Button;
    out->rightshoulder.target = 10;
    out->dpup.kind = EMappingKind_Button;
    out->dpup.target = 11;
    out->dpdown.kind = EMappingKind_Button;
    out->dpdown.target = 12;
    out->dpleft.kind = EMappingKind_Button;
    out->dpleft.target = 13;
    out->dpright.kind = EMappingKind_Button;
    out->dpright.target = 14;
    out->leftx.kind = EMappingKind_Axis;
    out->leftx.target = ORBIS_PAD_AXIS_LX;
    out->lefty.kind = EMappingKind_Axis;
    out->lefty.target = ORBIS_PAD_AXIS_LY;
    out->rightx.kind = EMappingKind_Axis;
    out->rightx.target = ORBIS_PAD_AXIS_RX;
    out->righty.kind = EMappingKind_Axis;
    out->righty.target = ORBIS_PAD_AXIS_RY;
    out->lefttrigger.kind = EMappingKind_Axis;
    out->lefttrigger.target = ORBIS_PAD_AXIS_L2;
    out->righttrigger.kind = EMappingKind_Axis;
    out->righttrigger.target = ORBIS_PAD_AXIS_R2;

    return SDL_TRUE;
}

SDL_JoystickDriver SDL_PS4_JoystickDriver = {
        PS4_JoystickInit,
        PS4_JoystickGetCount,
        PS4_JoystickDetect,
        PS4_JoystickGetDeviceName,
        PS4_JoystickGetDevicePlayerIndex,
        PS4_JoystickSetDevicePlayerIndex,
        PS4_JoystickGetDeviceGUID,
        PS4_JoystickGetDeviceInstanceID,

        PS4_JoystickOpen,

        PS4_JoystickRumble,
        PS4_JoystickRumbleTriggers,

        PS4_JoystickGetCapabilities,
        PS4_JoystickSetLED,
        PS4_JoystickSendEffect,
        PS4_JoystickSetSensorsEnabled,

        PS4_JoystickUpdate,
        PS4_JoystickClose,
        PS4_JoystickQuit,
        PS4_JoystickGetGamepadMapping
};

#endif /* SDL_JOYSTICK_PS4 */

/* vi: set ts=4 sw=4 expandtab: */
