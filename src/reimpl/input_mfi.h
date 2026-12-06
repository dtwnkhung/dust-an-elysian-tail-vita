#ifndef DUST_INPUT_MFI_H
#define DUST_INPUT_MFI_H

#include <stddef.h>
#include <stdint.h>
#include "dust_sym.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DUST_MAX_TOUCHES 4

/* Normalized Vita button bitmask (matches SCE_CTRL_* on Vita, portable on host) */
#define DUST_BTN_SELECT    (1u << 0)
#define DUST_BTN_START     (1u << 3)
#define DUST_BTN_UP        (1u << 4)
#define DUST_BTN_RIGHT     (1u << 5)
#define DUST_BTN_DOWN      (1u << 6)
#define DUST_BTN_LEFT      (1u << 7)
#define DUST_BTN_L         (1u << 8)
#define DUST_BTN_R         (1u << 9)
#define DUST_BTN_TRIANGLE  (1u << 12)
#define DUST_BTN_CIRCLE    (1u << 13)
#define DUST_BTN_CROSS     (1u << 14)
#define DUST_BTN_SQUARE    (1u << 15)
#define DUST_BTN_L2        (1u << 16)
#define DUST_BTN_R2        (1u << 17)

typedef struct {
    int   active;
    int   id;
    float x; /* 0..960 */
    float y; /* 0..544 */
} dust_touch_point_t;

typedef struct {
    uint32_t buttons;
    uint32_t prev_buttons;
    uint32_t pressed_edge;
    uint32_t released_edge;

    /* Normalized analog sticks in [-1.0, +1.0], Y up = +1.0 (MFi convention) */
    float lx, ly;
    float rx, ry;

    /* D-Pad as axes [-1.0, +1.0] */
    float dpad_x, dpad_y;

    /* Front touchscreen (mapped to 960x544) */
    int                touch_count;
    dust_touch_point_t touches[DUST_MAX_TOUCHES];
} dust_input_state_t;

int  dust_input_init(void);
void dust_input_poll(void);
const dust_input_state_t *dust_input_get_state(void);
const dust_sym_t *dust_get_input_symbols(size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* DUST_INPUT_MFI_H */
