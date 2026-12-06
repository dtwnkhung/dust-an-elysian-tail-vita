/*
 * input_mfi.c — PS Vita controller + front touch -> iOS MFi (GCController) shim
 *
 * - Polls sceCtrlPeekBufferPositiveExt2 + sceTouchPeek(SCE_TOUCH_PORT_FRONT)
 * - Registers GCController, GCExtendedGamepad, GCGamepad, GCControllerDirectionPad,
 *   GCControllerButtonInput, GCControllerAxisInput via objc_runtime.h
 * - Maps Vita controls to MFi extended gamepad:
 *     Left Stick / D-Pad -> leftThumbstick / dpad
 *     Right Stick        -> rightThumbstick
 *     Cross (X)          -> buttonA
 *     Circle (O)         -> buttonB
 *     Square ([])        -> buttonX
 *     Triangle (/\)      -> buttonY
 *     L                  -> leftShoulder
 *     R                  -> rightShoulder
 *     Select             -> leftTrigger
 *     Start              -> controllerPausedHandler
 * - Clean #ifndef __vita__ host stub mode for unit testing
 */

#include "reimpl/input_mfi.h"
#include "reimpl/gles2_vita.h"
#include "reimpl/logger.h"
#include "reimpl/mem_profiler.h"
#include "objc/objc_runtime.h"
#include "objc/foundation_shim.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/touch.h>
#endif

extern void *dust_block_copy(const void *arg);
extern void  dust_block_release(const void *arg);

/* Internal ObjC block layout (Apple ABI) for controllerPausedHandler invocation */
typedef struct {
    void *isa;
    int   flags;
    int   reserved;
    void (*invoke)(void *block, id controller);
} dust_objc_block_1_t;

typedef enum {
    BTN_A = 0,
    BTN_B,
    BTN_X,
    BTN_Y,
    BTN_L_SHOULDER,
    BTN_R_SHOULDER,
    BTN_L_TRIGGER,
    BTN_R_TRIGGER,
    BTN_DPAD_UP,
    BTN_DPAD_DOWN,
    BTN_DPAD_LEFT,
    BTN_DPAD_RIGHT,
    BTN_LSTICK_UP,
    BTN_LSTICK_DOWN,
    BTN_LSTICK_LEFT,
    BTN_LSTICK_RIGHT,
    BTN_RSTICK_UP,
    BTN_RSTICK_DOWN,
    BTN_RSTICK_LEFT,
    BTN_RSTICK_RIGHT,
    BTN_COUNT
} mfi_btn_id_t;

typedef enum {
    AXIS_DPAD_X = 0,
    AXIS_DPAD_Y,
    AXIS_LSTICK_X,
    AXIS_LSTICK_Y,
    AXIS_RSTICK_X,
    AXIS_RSTICK_Y,
    AXIS_COUNT
} mfi_axis_id_t;

typedef enum {
    DPAD_MAIN = 0,
    DPAD_LSTICK,
    DPAD_RSTICK,
    DPAD_COUNT
} mfi_dpad_id_t;

static int                g_input_inited = 0;
static dust_input_state_t g_state;

/* Singleton MFi ObjC objects */
static id g_gc_controller       = nil;
static id g_gc_controller_array = nil;
static id g_gc_extended_gamepad = nil;
static id g_gc_dpads[DPAD_COUNT];
static id g_gc_buttons[BTN_COUNT];
static id g_gc_axes[AXIS_COUNT];
static int32_t g_player_index   = 0;
static void   *g_paused_handler = NULL;
static void   *g_value_handler  = NULL;

/* ============================================================================
 * Analog normalization
 * ============================================================================ */

#ifdef __vita__
static float normalize_axis(uint8_t raw, int invert_y) {
    float v = ((float)raw - 127.5f) / 127.5f;
    if (invert_y) v = -v;
    const float deadzone = 0.15f;
    if (fabsf(v) < deadzone) return 0.0f;
    float sign = (v < 0.0f) ? -1.0f : 1.0f;
    float mag  = (fabsf(v) - deadzone) / (1.0f - deadzone);
    if (mag > 1.0f) mag = 1.0f;
    return sign * mag;
}
#endif

static float get_button_value(mfi_btn_id_t bid) {
    uint32_t b = g_state.buttons;
    switch (bid) {
        case BTN_A:          return (b & DUST_BTN_CROSS)    ? 1.0f : 0.0f;
        case BTN_B:          return (b & DUST_BTN_CIRCLE)   ? 1.0f : 0.0f;
        case BTN_X:          return (b & DUST_BTN_SQUARE)   ? 1.0f : 0.0f;
        case BTN_Y:          return (b & DUST_BTN_TRIANGLE) ? 1.0f : 0.0f;
        case BTN_L_SHOULDER: return (b & DUST_BTN_L)        ? 1.0f : 0.0f;
        case BTN_R_SHOULDER: return (b & DUST_BTN_R)        ? 1.0f : 0.0f;
        case BTN_L_TRIGGER:  return (b & (DUST_BTN_SELECT | DUST_BTN_L2)) ? 1.0f : 0.0f;
        case BTN_R_TRIGGER:  return (b & DUST_BTN_R2)       ? 1.0f : 0.0f;
        case BTN_DPAD_UP:    return (b & DUST_BTN_UP)       ? 1.0f : 0.0f;
        case BTN_DPAD_DOWN:  return (b & DUST_BTN_DOWN)     ? 1.0f : 0.0f;
        case BTN_DPAD_LEFT:  return (b & DUST_BTN_LEFT)     ? 1.0f : 0.0f;
        case BTN_DPAD_RIGHT: return (b & DUST_BTN_RIGHT)    ? 1.0f : 0.0f;
        case BTN_LSTICK_UP:    return (g_state.ly >  0.25f) ? g_state.ly  : 0.0f;
        case BTN_LSTICK_DOWN:  return (g_state.ly < -0.25f) ? -g_state.ly : 0.0f;
        case BTN_LSTICK_LEFT:  return (g_state.lx < -0.25f) ? -g_state.lx : 0.0f;
        case BTN_LSTICK_RIGHT: return (g_state.lx >  0.25f) ? g_state.lx  : 0.0f;
        case BTN_RSTICK_UP:    return (g_state.ry >  0.25f) ? g_state.ry  : 0.0f;
        case BTN_RSTICK_DOWN:  return (g_state.ry < -0.25f) ? -g_state.ry : 0.0f;
        case BTN_RSTICK_LEFT:  return (g_state.rx < -0.25f) ? -g_state.rx : 0.0f;
        case BTN_RSTICK_RIGHT: return (g_state.rx >  0.25f) ? g_state.rx  : 0.0f;
        default:             return 0.0f;
    }
}

static float get_axis_value(mfi_axis_id_t aid) {
    switch (aid) {
        case AXIS_DPAD_X:   return g_state.dpad_x;
        case AXIS_DPAD_Y:   return g_state.dpad_y;
        case AXIS_LSTICK_X: return g_state.lx;
        case AXIS_LSTICK_Y: return g_state.ly;
        case AXIS_RSTICK_X: return g_state.rx;
        case AXIS_RSTICK_Y: return g_state.ry;
        default:            return 0.0f;
    }
}

/* ============================================================================
 * Objective-C IMPs for GameController.framework classes
 * ============================================================================ */

static uintptr_t arr_count(id self, SEL sel) {
    (void)self; (void)sel;
    return g_gc_controller ? 1u : 0u;
}

static id arr_object_at_index(id self, SEL sel, uintptr_t idx) {
    (void)self; (void)sel;
    return (idx == 0) ? g_gc_controller : nil;
}

/* GCControllerButtonInput */
static DUST_SOFTFP float btn_value(id self, SEL sel) {
    (void)sel;
    uintptr_t bid = (uintptr_t)dust_objc_get_priv(self);
    return get_button_value((mfi_btn_id_t)bid);
}

static BOOL btn_is_pressed(id self, SEL sel) {
    (void)sel;
    uintptr_t bid = (uintptr_t)dust_objc_get_priv(self);
    return (get_button_value((mfi_btn_id_t)bid) > 0.1f) ? YES : NO;
}

/* GCControllerAxisInput */
static DUST_SOFTFP float axis_value(id self, SEL sel) {
    (void)sel;
    uintptr_t aid = (uintptr_t)dust_objc_get_priv(self);
    return get_axis_value((mfi_axis_id_t)aid);
}

/* GCControllerDirectionPad */
static id dpad_xAxis(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_axes[AXIS_LSTICK_X];
    if (did == DPAD_RSTICK) return g_gc_axes[AXIS_RSTICK_X];
    return g_gc_axes[AXIS_DPAD_X];
}

static id dpad_yAxis(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_axes[AXIS_LSTICK_Y];
    if (did == DPAD_RSTICK) return g_gc_axes[AXIS_RSTICK_Y];
    return g_gc_axes[AXIS_DPAD_Y];
}

static id dpad_up(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_buttons[BTN_LSTICK_UP];
    if (did == DPAD_RSTICK) return g_gc_buttons[BTN_RSTICK_UP];
    return g_gc_buttons[BTN_DPAD_UP];
}

static id dpad_down(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_buttons[BTN_LSTICK_DOWN];
    if (did == DPAD_RSTICK) return g_gc_buttons[BTN_RSTICK_DOWN];
    return g_gc_buttons[BTN_DPAD_DOWN];
}

static id dpad_left(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_buttons[BTN_LSTICK_LEFT];
    if (did == DPAD_RSTICK) return g_gc_buttons[BTN_RSTICK_LEFT];
    return g_gc_buttons[BTN_DPAD_LEFT];
}

static id dpad_right(id self, SEL sel) {
    (void)sel;
    uintptr_t did = (uintptr_t)dust_objc_get_priv(self);
    if (did == DPAD_LSTICK) return g_gc_buttons[BTN_LSTICK_RIGHT];
    if (did == DPAD_RSTICK) return g_gc_buttons[BTN_RSTICK_RIGHT];
    return g_gc_buttons[BTN_DPAD_RIGHT];
}

/* GCExtendedGamepad */
static id gp_controller(id self, SEL sel)      { (void)self; (void)sel; return g_gc_controller; }
static id gp_dpad(id self, SEL sel)            { (void)self; (void)sel; return g_gc_dpads[DPAD_MAIN]; }
static id gp_leftThumbstick(id self, SEL sel)  { (void)self; (void)sel; return g_gc_dpads[DPAD_LSTICK]; }
static id gp_rightThumbstick(id self, SEL sel) { (void)self; (void)sel; return g_gc_dpads[DPAD_RSTICK]; }
static id gp_buttonA(id self, SEL sel)         { (void)self; (void)sel; return g_gc_buttons[BTN_A]; }
static id gp_buttonB(id self, SEL sel)         { (void)self; (void)sel; return g_gc_buttons[BTN_B]; }
static id gp_buttonX(id self, SEL sel)         { (void)self; (void)sel; return g_gc_buttons[BTN_X]; }
static id gp_buttonY(id self, SEL sel)         { (void)self; (void)sel; return g_gc_buttons[BTN_Y]; }
static id gp_leftShoulder(id self, SEL sel)    { (void)self; (void)sel; return g_gc_buttons[BTN_L_SHOULDER]; }
static id gp_rightShoulder(id self, SEL sel)   { (void)self; (void)sel; return g_gc_buttons[BTN_R_SHOULDER]; }
static id gp_leftTrigger(id self, SEL sel)     { (void)self; (void)sel; return g_gc_buttons[BTN_L_TRIGGER]; }
static id gp_rightTrigger(id self, SEL sel)    { (void)self; (void)sel; return g_gc_buttons[BTN_R_TRIGGER]; }
static void *gp_valueChangedHandler(id self, SEL sel) { (void)self; (void)sel; return g_value_handler; }
static void gp_setValueChangedHandler(id self, SEL sel, void *h) {
    (void)self; (void)sel;
    void *old = g_value_handler;
    g_value_handler = h ? dust_block_copy(h) : NULL;
    if (old) dust_block_release(old);
}

/* GCController */
static id gc_controllers(id cls, SEL sel) {
    (void)cls; (void)sel;
    return g_gc_controller_array;
}

static void gc_startWirelessDiscovery(id cls, SEL sel, void *handler) {
    (void)cls; (void)sel; (void)handler;
}

static void gc_stopWirelessDiscovery(id cls, SEL sel) {
    (void)cls; (void)sel;
}

static id gc_extendedGamepad(id self, SEL sel) { (void)self; (void)sel; return g_gc_extended_gamepad; }
static id gc_gamepad(id self, SEL sel)         { (void)self; (void)sel; return g_gc_extended_gamepad; }
static BOOL gc_isAttached(id self, SEL sel)    { (void)self; (void)sel; return YES; }
static int32_t gc_playerIndex(id self, SEL sel) { (void)self; (void)sel; return g_player_index; }
static void gc_setPlayerIndex(id self, SEL sel, int32_t idx) { (void)self; (void)sel; g_player_index = idx; }
static void *gc_pausedHandler(id self, SEL sel) { (void)self; (void)sel; return g_paused_handler; }
static void gc_setPausedHandler(id self, SEL sel, void *h) {
    (void)self; (void)sel;
    void *old = g_paused_handler;
    g_paused_handler = h ? dust_block_copy(h) : NULL;
    if (old) dust_block_release(old);
}

static id gc_vendorName(id self, SEL sel) {
    (void)self; (void)sel;
    Class nsstr = dust_objc_lookUpClass("NSString");
    if (nsstr) {
        return dust_objc_send1((id)nsstr, "stringWithUTF8String:", (void *)"PS Vita Controller");
    }
    return nil;
}

static void register_mfi_objc_classes(void) {
    if (g_gc_controller) return;

    Class cls_arr = dust_objc_register_class("DustGCControllerArray", "NSArray", 0);
    if (cls_arr) {
        dust_objc_add_method(cls_arr, "count", (void *)arr_count, "I@:");
        dust_objc_add_method(cls_arr, "objectAtIndex:", (void *)arr_object_at_index, "@@:I");
    }

    Class cls_btn = dust_objc_register_class("GCControllerButtonInput", "NSObject", 0);
    if (cls_btn) {
        dust_objc_add_method(cls_btn, "value", (void *)btn_value, "f@:");
        dust_objc_add_method(cls_btn, "isPressed", (void *)btn_is_pressed, "c@:");
    }

    Class cls_axis = dust_objc_register_class("GCControllerAxisInput", "NSObject", 0);
    if (cls_axis) {
        dust_objc_add_method(cls_axis, "value", (void *)axis_value, "f@:");
    }

    Class cls_dpad = dust_objc_register_class("GCControllerDirectionPad", "NSObject", 0);
    if (cls_dpad) {
        dust_objc_add_method(cls_dpad, "xAxis", (void *)dpad_xAxis, "@@:");
        dust_objc_add_method(cls_dpad, "yAxis", (void *)dpad_yAxis, "@@:");
        dust_objc_add_method(cls_dpad, "up",    (void *)dpad_up,    "@@:");
        dust_objc_add_method(cls_dpad, "down",  (void *)dpad_down,  "@@:");
        dust_objc_add_method(cls_dpad, "left",  (void *)dpad_left,  "@@:");
        dust_objc_add_method(cls_dpad, "right", (void *)dpad_right, "@@:");
    }

    Class cls_gp = dust_objc_register_class("GCExtendedGamepad", "NSObject", 0);
    if (cls_gp) {
        dust_objc_add_method(cls_gp, "controller",              (void *)gp_controller,            "@@:");
        dust_objc_add_method(cls_gp, "dpad",                    (void *)gp_dpad,                  "@@:");
        dust_objc_add_method(cls_gp, "leftThumbstick",          (void *)gp_leftThumbstick,        "@@:");
        dust_objc_add_method(cls_gp, "rightThumbstick",         (void *)gp_rightThumbstick,       "@@:");
        dust_objc_add_method(cls_gp, "buttonA",                 (void *)gp_buttonA,               "@@:");
        dust_objc_add_method(cls_gp, "buttonB",                 (void *)gp_buttonB,               "@@:");
        dust_objc_add_method(cls_gp, "buttonX",                 (void *)gp_buttonX,               "@@:");
        dust_objc_add_method(cls_gp, "buttonY",                 (void *)gp_buttonY,               "@@:");
        dust_objc_add_method(cls_gp, "leftShoulder",            (void *)gp_leftShoulder,          "@@:");
        dust_objc_add_method(cls_gp, "rightShoulder",           (void *)gp_rightShoulder,         "@@:");
        dust_objc_add_method(cls_gp, "leftTrigger",             (void *)gp_leftTrigger,           "@@:");
        dust_objc_add_method(cls_gp, "rightTrigger",            (void *)gp_rightTrigger,          "@@:");
        dust_objc_add_method(cls_gp, "valueChangedHandler",     (void *)gp_valueChangedHandler,   "@?@:");
        dust_objc_add_method(cls_gp, "setValueChangedHandler:", (void *)gp_setValueChangedHandler,"v@:@?");
    }

    /* Register GCGamepad as well in case the game queries it */
    dust_objc_register_class("GCGamepad", "GCExtendedGamepad", 0);

    Class cls_ctrl = dust_objc_register_class("GCController", "NSObject", 0);
    if (cls_ctrl) {
        dust_objc_add_class_method(cls_ctrl, "controllers", (void *)gc_controllers, "@@:");
        dust_objc_add_class_method(cls_ctrl, "startWirelessControllerDiscoveryWithCompletionHandler:", (void *)gc_startWirelessDiscovery, "v@:@?");
        dust_objc_add_class_method(cls_ctrl, "stopWirelessControllerDiscovery", (void *)gc_stopWirelessDiscovery, "v@:");

        dust_objc_add_method(cls_ctrl, "extendedGamepad",            (void *)gc_extendedGamepad, "@@:");
        dust_objc_add_method(cls_ctrl, "gamepad",                    (void *)gc_gamepad,         "@@:");
        dust_objc_add_method(cls_ctrl, "vendorName",                 (void *)gc_vendorName,      "@@:");
        dust_objc_add_method(cls_ctrl, "isAttachedToDevice",         (void *)gc_isAttached,      "c@:");
        dust_objc_add_method(cls_ctrl, "playerIndex",                (void *)gc_playerIndex,     "i@:");
        dust_objc_add_method(cls_ctrl, "setPlayerIndex:",            (void *)gc_setPlayerIndex,  "v@:i");
        dust_objc_add_method(cls_ctrl, "controllerPausedHandler",    (void *)gc_pausedHandler,   "@?@:");
        dust_objc_add_method(cls_ctrl, "setControllerPausedHandler:",(void *)gc_setPausedHandler,"v@:@?");
    }

    /* Allocate singleton instances */
    for (int i = 0; i < BTN_COUNT; i++) {
        g_gc_buttons[i] = dust_objc_alloc(cls_btn);
        dust_objc_set_priv(g_gc_buttons[i], (void *)(uintptr_t)i);
    }
    for (int i = 0; i < AXIS_COUNT; i++) {
        g_gc_axes[i] = dust_objc_alloc(cls_axis);
        dust_objc_set_priv(g_gc_axes[i], (void *)(uintptr_t)i);
    }
    for (int i = 0; i < DPAD_COUNT; i++) {
        g_gc_dpads[i] = dust_objc_alloc(cls_dpad);
        dust_objc_set_priv(g_gc_dpads[i], (void *)(uintptr_t)i);
    }
    g_gc_extended_gamepad = dust_objc_alloc(cls_gp);
    g_gc_controller       = dust_objc_alloc(cls_ctrl);
    g_gc_controller_array = dust_objc_alloc(cls_arr);
}

/* ============================================================================
 * Opt-in frame-counted autotest script runner (ux0:data/dust/autotest.txt)
 * Deleted immediately on boot after parsing so it never leaks into manual play.
 * ============================================================================ */

#define DUST_AUTOTEST_PATH "ux0:data/dust/autotest.txt"
#define DUST_MAX_AUTO_STEPS 128

typedef enum {
    AUTO_PRESS = 1,
    AUTO_SHOT  = 2,
    AUTO_SNAP  = 3,
    AUTO_QUIT  = 4,
    AUTO_TRACE = 5
} auto_cmd_t;

typedef struct {
    auto_cmd_t cmd;
    uint32_t   start_frame;
    uint32_t   duration;
    uint32_t   btn_mask;
    float      lx, ly, rx, ry;
    int        fired;
    char       arg[64];
} auto_step_t;

static auto_step_t g_auto_steps[DUST_MAX_AUTO_STEPS];
static int         g_auto_count  = 0;
static int         g_auto_active = 0;

static void parse_btn_token(const char *tok, auto_step_t *st) {
    if (!tok) return;
    if (strcmp(tok, "cross") == 0 || strcmp(tok, "a") == 0)         st->btn_mask |= DUST_BTN_CROSS;
    else if (strcmp(tok, "circle") == 0 || strcmp(tok, "b") == 0)   st->btn_mask |= DUST_BTN_CIRCLE;
    else if (strcmp(tok, "square") == 0 || strcmp(tok, "x") == 0)   st->btn_mask |= DUST_BTN_SQUARE;
    else if (strcmp(tok, "triangle") == 0 || strcmp(tok, "y") == 0) st->btn_mask |= DUST_BTN_TRIANGLE;
    else if (strcmp(tok, "start") == 0)                             st->btn_mask |= DUST_BTN_START;
    else if (strcmp(tok, "select") == 0)                            st->btn_mask |= DUST_BTN_SELECT;
    else if (strcmp(tok, "l") == 0)                                 st->btn_mask |= DUST_BTN_L;
    else if (strcmp(tok, "r") == 0)                                 st->btn_mask |= DUST_BTN_R;
    else if (strcmp(tok, "l2") == 0)                                st->btn_mask |= DUST_BTN_L2;
    else if (strcmp(tok, "r2") == 0)                                st->btn_mask |= DUST_BTN_R2;
    else if (strcmp(tok, "up") == 0)                                st->btn_mask |= DUST_BTN_UP;
    else if (strcmp(tok, "down") == 0)                              st->btn_mask |= DUST_BTN_DOWN;
    else if (strcmp(tok, "left") == 0)                              st->btn_mask |= DUST_BTN_LEFT;
    else if (strcmp(tok, "right") == 0)                             st->btn_mask |= DUST_BTN_RIGHT;
    else if (strcmp(tok, "lx+") == 0)                               st->lx =  1.0f;
    else if (strcmp(tok, "lx-") == 0)                               st->lx = -1.0f;
    else if (strcmp(tok, "ly+") == 0)                               st->ly =  1.0f;
    else if (strcmp(tok, "ly-") == 0)                               st->ly = -1.0f;
    else if (strcmp(tok, "rx+") == 0)                               st->rx =  1.0f;
    else if (strcmp(tok, "rx-") == 0)                               st->rx = -1.0f;
}

static void autotest_load_if_present(void) {
    g_auto_count = 0;
    g_auto_active = 0;
    FILE *fp = fopen(DUST_AUTOTEST_PATH, "rb");
    if (!fp) return;

    char line[256];
    while (fgets(line, sizeof(line), fp) && g_auto_count < DUST_MAX_AUTO_STEPS) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0' || *p == '#' || *p == '\r' || *p == '\n') continue;

        char verb[32] = {0}, a1[64] = {0}, a2[64] = {0}, a3[64] = {0};
        int n = sscanf(p, "%31s %63s %63s %63s", verb, a1, a2, a3);
        if (n < 2) continue;

        auto_step_t st;
        memset(&st, 0, sizeof(st));
        if (strcmp(verb, "press") == 0 && n >= 4) {
            st.cmd = AUTO_PRESS;
            st.start_frame = (uint32_t)strtoul(a1, NULL, 10);
            st.duration    = (uint32_t)strtoul(a2, NULL, 10);
            if (st.duration == 0) st.duration = 6;
            parse_btn_token(a3, &st);
            snprintf(st.arg, sizeof(st.arg), "%s", a3);
            g_auto_steps[g_auto_count++] = st;
        } else if (strcmp(verb, "shot") == 0 && n >= 3) {
            st.cmd = AUTO_SHOT;
            st.start_frame = (uint32_t)strtoul(a1, NULL, 10);
            snprintf(st.arg, sizeof(st.arg), "%s", a2);
            g_auto_steps[g_auto_count++] = st;
        } else if (strcmp(verb, "snap") == 0 && n >= 3) {
            st.cmd = AUTO_SNAP;
            st.start_frame = (uint32_t)strtoul(a1, NULL, 10);
            snprintf(st.arg, sizeof(st.arg), "%s", a2);
            g_auto_steps[g_auto_count++] = st;
        } else if (strcmp(verb, "trace") == 0 && n >= 2) {
            st.cmd = AUTO_TRACE;
            st.start_frame = (uint32_t)strtoul(a1, NULL, 10);
            g_auto_steps[g_auto_count++] = st;
        } else if (strcmp(verb, "quit") == 0 && n >= 2) {
            st.cmd = AUTO_QUIT;
            st.start_frame = (uint32_t)strtoul(a1, NULL, 10);
            g_auto_steps[g_auto_count++] = st;
        }
    }
    fclose(fp);
#ifdef __vita__
    sceIoRemove(DUST_AUTOTEST_PATH);
#endif
    if (g_auto_count > 0) {
        g_auto_active = 1;
        dust_log("[AUTOTEST] Loaded %d scripted steps from %s (script consumed)", g_auto_count, DUST_AUTOTEST_PATH);
    }
}

static void autotest_apply(void) {
    if (!g_auto_active) return;
    uint32_t f = dust_gles2_get_swap_count();
    for (int i = 0; i < g_auto_count; i++) {
        auto_step_t *st = &g_auto_steps[i];
        if (st->cmd == AUTO_PRESS) {
            if (f >= st->start_frame && f < st->start_frame + st->duration) {
                if (!st->fired) {
                    st->fired = 1;
                    dust_log("[AUTOTEST] f=%u press '%s' dur=%u", (unsigned)f, st->arg, (unsigned)st->duration);
                }
                g_state.buttons |= st->btn_mask;
                if (st->lx != 0.0f) g_state.lx = st->lx;
                if (st->ly != 0.0f) g_state.ly = st->ly;
                if (st->rx != 0.0f) g_state.rx = st->rx;
                if (st->ry != 0.0f) g_state.ry = st->ry;
            }
        } else if (!st->fired && f >= st->start_frame) {
            st->fired = 1;
            if (st->cmd == AUTO_SHOT) {
                char path[256];
                snprintf(path, sizeof(path), "ux0:data/dust/shots/%s.bmp", st->arg);
                dust_log("[AUTOTEST] f=%u shot '%s'", (unsigned)f, st->arg);
                dust_gles2_request_screenshot(path);
            } else if (st->cmd == AUTO_SNAP) {
                dust_log("[AUTOTEST] f=%u snap '%s'", (unsigned)f, st->arg);
                dust_mem_log_snapshot(st->arg);
                dust_log_flush();
            } else if (st->cmd == AUTO_TRACE) {
                dust_log("[AUTOTEST] f=%u trace armed", (unsigned)f);
                dust_gles2_request_trace();
            } else if (st->cmd == AUTO_QUIT) {
                dust_log("[AUTOTEST] f=%u quit requested -> flushing & exiting cleanly", (unsigned)f);
                dust_mem_log_snapshot("autotest_end");
                dust_log_flush();
                dust_log_close();
#ifdef __vita__
                sceKernelExitProcess(0);
#endif
            }
        }
    }
}

/* ============================================================================
 * Lifecycle hooks
 * ============================================================================ */

static id g_GCControllerDidConnectNotification    = nil;
static id g_GCControllerDidDisconnectNotification = nil;

int dust_input_init(void) {
    if (g_input_inited) {
        return 0;
    }
    memset(&g_state, 0, sizeof(g_state));

#ifdef __vita__
    sceCtrlSetSamplingModeExt(SCE_CTRL_MODE_ANALOG_WIDE);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
#endif

    g_GCControllerDidConnectNotification = dust_nsstring_create("GCControllerDidConnectNotification");
    if (g_GCControllerDidConnectNotification) g_GCControllerDidConnectNotification->retain_count = 0x70000000;
    g_GCControllerDidDisconnectNotification = dust_nsstring_create("GCControllerDidDisconnectNotification");
    if (g_GCControllerDidDisconnectNotification) g_GCControllerDidDisconnectNotification->retain_count = 0x70000000;

    register_mfi_objc_classes();
    autotest_load_if_present();
    g_input_inited = 1;
    dust_log("[INPUT] PS Vita MFi gamepad & front/rear touch initialized");
    return 0;
}

void dust_input_poll(void) {
    if (!g_input_inited) {
        return;
    }

    g_state.prev_buttons = g_state.buttons;

#ifdef __vita__
    SceCtrlData pad;
    memset(&pad, 0, sizeof(pad));
    if (sceCtrlPeekBufferPositiveExt2(0, &pad, 1) >= 0) {
        uint32_t btn = 0;
        if (pad.buttons & SCE_CTRL_SELECT)   btn |= DUST_BTN_SELECT;
        if (pad.buttons & SCE_CTRL_START)    btn |= DUST_BTN_START;
        if (pad.buttons & SCE_CTRL_UP)       btn |= DUST_BTN_UP;
        if (pad.buttons & SCE_CTRL_RIGHT)    btn |= DUST_BTN_RIGHT;
        if (pad.buttons & SCE_CTRL_DOWN)     btn |= DUST_BTN_DOWN;
        if (pad.buttons & SCE_CTRL_LEFT)     btn |= DUST_BTN_LEFT;
        if (pad.buttons & (SCE_CTRL_L1 | SCE_CTRL_LTRIGGER)) btn |= DUST_BTN_L;
        if (pad.buttons & (SCE_CTRL_R1 | SCE_CTRL_RTRIGGER)) btn |= DUST_BTN_R;
        if (pad.buttons & SCE_CTRL_L2)       btn |= DUST_BTN_L2;
        if (pad.buttons & SCE_CTRL_R2)       btn |= DUST_BTN_R2;
        if (pad.buttons & SCE_CTRL_TRIANGLE) btn |= DUST_BTN_TRIANGLE;
        if (pad.buttons & SCE_CTRL_CIRCLE)   btn |= DUST_BTN_CIRCLE;
        if (pad.buttons & SCE_CTRL_CROSS)    btn |= DUST_BTN_CROSS;
        if (pad.buttons & SCE_CTRL_SQUARE)   btn |= DUST_BTN_SQUARE;

        g_state.buttons = btn;
        g_state.lx = normalize_axis(pad.lx, 0);
        g_state.ly = normalize_axis(pad.ly, 1);
        g_state.rx = normalize_axis(pad.rx, 0);
        g_state.ry = normalize_axis(pad.ry, 1);
    }

    SceTouchData touch;
    memset(&touch, 0, sizeof(touch));
    g_state.touch_count = 0;
    if (sceTouchPeek(SCE_TOUCH_PORT_FRONT, &touch, 1) >= 0) {
        int n = (int)touch.reportNum;
        if (n > DUST_MAX_TOUCHES) n = DUST_MAX_TOUCHES;
        for (int i = 0; i < n; i++) {
            g_state.touches[i].active = 1;
            g_state.touches[i].id     = touch.report[i].id;
            g_state.touches[i].x      = (float)touch.report[i].x * (848.0f / 1920.0f);
            g_state.touches[i].y      = (float)touch.report[i].y * (480.0f / 1088.0f);
        }
        for (int i = n; i < DUST_MAX_TOUCHES; i++) {
            g_state.touches[i].active = 0;
        }
        g_state.touch_count = n;
    }

    /* Rear touchpad left/right -> L2/R2 triggers for full MFi Extended Gamepad support */
    SceTouchData rtouch;
    memset(&rtouch, 0, sizeof(rtouch));
    if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &rtouch, 1) >= 0 && rtouch.reportNum > 0) {
        for (uint32_t i = 0; i < rtouch.reportNum; i++) {
            if (rtouch.report[i].x < 960) g_state.buttons |= DUST_BTN_L2;
            else                          g_state.buttons |= DUST_BTN_R2;
        }
    }
#endif

    autotest_apply();

    g_state.pressed_edge  = g_state.buttons & ~g_state.prev_buttons;
    g_state.released_edge = ~g_state.buttons & g_state.prev_buttons;

    g_state.dpad_x = ((g_state.buttons & DUST_BTN_RIGHT) ? 1.0f : 0.0f) -
                     ((g_state.buttons & DUST_BTN_LEFT)  ? 1.0f : 0.0f);
    g_state.dpad_y = ((g_state.buttons & DUST_BTN_UP)    ? 1.0f : 0.0f) -
                     ((g_state.buttons & DUST_BTN_DOWN)  ? 1.0f : 0.0f);

    /* Fire MFi pause handler on Start rising edge */
    if ((g_state.pressed_edge & DUST_BTN_START) && g_paused_handler && g_gc_controller) {
        dust_objc_block_1_t *blk = (dust_objc_block_1_t *)g_paused_handler;
        uintptr_t inv = (uintptr_t)blk->invoke;
        if (inv >= 0x81000000u) {
            blk->invoke(blk, g_gc_controller);
        }
    }
}

const dust_input_state_t *dust_input_get_state(void) {
    return &g_state;
}

/* ============================================================================
 * Exported Symbol Table
 * ============================================================================ */

static const dust_sym_t g_input_symbols[] = {
    { "_GCControllerDidConnectNotification",    (void *)&g_GCControllerDidConnectNotification },
    { "_GCControllerDidDisconnectNotification", (void *)&g_GCControllerDidDisconnectNotification },
};

const dust_sym_t *dust_get_input_symbols(size_t *count) {
    if (count) {
        *count = sizeof(g_input_symbols) / sizeof(g_input_symbols[0]);
    }
    return g_input_symbols;
}
