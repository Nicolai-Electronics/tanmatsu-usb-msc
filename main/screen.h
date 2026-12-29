#pragma once

#include <stdbool.h>
#include "pax_types.h"

#define SCREEN_MAX_DRIVES 2

typedef enum {
    SCREEN_TONE_NORMAL = 0,
    SCREEN_TONE_GOOD,
    SCREEN_TONE_WARNING,
} screen_tone_t;

typedef struct {
    bool             visible;
    bool             crossed;
    pax_buf_t const* icon;  // May be NULL
    char const*      name;
    char const*      status;  // Shown to the right of the name
    char             size[48];
} screen_drive_t;

typedef struct {
    screen_drive_t drives[SCREEN_MAX_DRIVES];
    char           connection[48];
    char           total[64];
    screen_tone_t  tone;  // Color of the advice
    char           advice[2][48];
    char const*    keys;
} screen_t;

// Draw the complete screen, without BSP calls so that it can also run on a PC
void screen_draw(pax_buf_t* fb, screen_t const* screen);
