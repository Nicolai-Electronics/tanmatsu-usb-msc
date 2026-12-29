#include "screen.h"
#include <math.h>
#include "pax_gfx.h"
#include "pax_text.h"
#include "sdkconfig.h"
#include "unscii16.h"

#if defined(CONFIG_BSP_TARGET_KAMI)
#define BLACK 0
#define WHITE 1
#define RED   2
#define GREY  0
#define GREEN 0
#else
#define BLACK 0xFF000000
#define WHITE 0xFFFFFFFF
#define RED   0xFFC00000
#define GREY  0xFF606060
#define GREEN 0xFF006B2D
#endif

// pax_draw_thick_line() in pax-gfx 2.2.2 ignores the buffer orientation, so draw the line as two
// triangles: pax_simple_tri() does apply the orientation.
static void draw_thick_line(pax_buf_t* fb, pax_col_t color, float x0, float y0, float x1, float y1, float thickness) {
    float dx     = x1 - x0;
    float dy     = y1 - y0;
    float length = sqrtf(dx * dx + dy * dy);
    if (length <= 0) {
        return;
    }
    float tx = -dy / length * thickness * 0.5f;
    float ty = dx / length * thickness * 0.5f;
    pax_simple_tri(fb, color, x0 + tx, y0 + ty, x1 + tx, y1 + ty, x1 - tx, y1 - ty);
    pax_simple_tri(fb, color, x0 + tx, y0 + ty, x1 - tx, y1 - ty, x0 - tx, y0 - ty);
}

static float draw_text(pax_buf_t* fb, pax_col_t color, float font_size, float x, float y, char const* text) {
    pax_draw_text(fb, color, &unscii16, font_size, x, y, text);
    return y + font_size;
}

static float draw_drive(pax_buf_t* fb, screen_drive_t const* drive, float font_size, float margin, float y) {
    float icon_size = 2 * font_size;  // Next to the two lines of text
    float text_x    = margin + icon_size + font_size / 2;
    if (drive->icon != NULL) {
        pax_draw_image_sized(fb, drive->icon, margin, y, icon_size, icon_size);
    }
    if (drive->crossed) {
        draw_thick_line(fb, RED, margin, y + icon_size, margin + icon_size, y, icon_size / 10);
    }
    draw_text(fb, BLACK, font_size, text_x, y, drive->name);
    pax_right_text(fb, drive->crossed ? RED : BLACK, &unscii16, font_size, pax_buf_get_width(fb) - margin, y,
                   drive->status);
    draw_text(fb, GREY, font_size, text_x, y + font_size, drive->size);
    return y + icon_size;
}

void screen_draw(pax_buf_t* fb, screen_t const* screen) {
    float width     = pax_buf_get_width(fb);
    float height    = pax_buf_get_height(fb);
    bool  large     = height >= 400;
    float font_size = large ? 32 : 16;  // Whole multiples of the 16 pixels of the font
    float gap       = large ? 20 : 4;
    float margin    = large ? 24 : 8;
    float y         = gap;

    pax_background(fb, WHITE);

    if (large) {
        y = draw_text(fb, BLACK, font_size, margin, y, "USB disk drive") + gap / 2;
        pax_simple_rect(fb, GREY, margin, y, width - 2 * margin, 2);
        y += gap;
    }

    for (int i = 0; i < SCREEN_MAX_DRIVES; i++) {
        if (screen->drives[i].visible) {
            y = draw_drive(fb, &screen->drives[i], font_size, margin, y) + gap;
        }
    }

    if (large) {
        pax_simple_rect(fb, GREY, margin, y, width - 2 * margin, 2);
        y += gap;
    }

    y = draw_text(fb, BLACK, font_size, margin, y, screen->connection);
    y = draw_text(fb, GREY, font_size, margin, y, screen->total) + gap;

    pax_col_t const tones[] = {BLACK, GREEN, RED};
    y                       = draw_text(fb, tones[screen->tone], font_size, margin, y, screen->advice[0]);
    draw_text(fb, tones[screen->tone], font_size, margin, y, screen->advice[1]);

    draw_text(fb, GREY, font_size, margin, height - font_size - gap / 2, screen->keys);
}
