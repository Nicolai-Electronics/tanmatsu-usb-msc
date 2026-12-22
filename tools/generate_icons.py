#!/usr/bin/env python3
# Generates the storage icons (sd64.png, chip64.png) in the pixel art style of icon64.png:
# 1 px dark outline, 2 px light bevel on the top/left, 2 px dark bevel on the bottom/right,
# inset panels with an inverted bevel and a 2 px translucent drop shadow offset by (2, 2).
#
# Usage: python3 tools/generate_icons.py [output directory, default: main/resources]

import os
import sys

from PIL import Image

SIZE = 64

OUTLINE = (20, 20, 20, 255)
SHADOW = (0, 0, 0, 70)

# Palettes: (base, highlight, lowlight)
BLUE = ((60, 110, 195, 255), (140, 180, 235, 255), (28, 60, 140, 255))
SILVER = ((198, 198, 204, 255), (238, 238, 242, 255), (140, 140, 146, 255))
GOLD = ((226, 182, 58, 255), (250, 228, 128, 255), (156, 112, 24, 255))
LABEL = ((225, 225, 215, 255), (245, 245, 240, 255), (180, 180, 168, 255))  # Inset: highlight/lowlight swapped
DARK = ((62, 62, 70, 255), (112, 112, 124, 255), (36, 36, 42, 255))
TEXT = (120, 120, 110, 255)


def rect_mask(x0, y0, x1, y1):
    """Mask of the pixels in the rectangle (x0, y0) - (x1, y1), inclusive."""
    return {(x, y) for x in range(x0, x1 + 1) for y in range(y0, y1 + 1)}


def draw_bevelled(px, mask, palette, inset=False, bevel=2):
    """Draw a shape: outline on its edge, highlight on the top/left and lowlight on the bottom/right."""
    base, light, dark = palette
    if inset:
        light, dark = dark, light
    outline = {(x, y) for (x, y) in mask if any(n not in mask for n in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)))}
    for (x, y) in mask:
        if (x, y) in outline:
            color = OUTLINE
        elif any((x + d, y) in outline or (x, y + d) in outline for d in range(1, bevel + 1)):
            color = dark  # Bottom/right edge, wins over the highlight in the corners
        elif any((x - d, y) in outline or (x, y - d) in outline for d in range(1, bevel + 1)):
            color = light
        else:
            color = base
        px[x, y] = color


def draw_shadow(px, mask):
    """Drop shadow: the shape moved by (2, 2), where it isn't covered by the shape itself."""
    for (x, y) in mask:
        s = (x + 2, y + 2)
        if s not in mask and 0 <= s[0] < SIZE and 0 <= s[1] < SIZE:
            px[s] = SHADOW


def fill(px, mask, color):
    for p in mask:
        px[p] = color


# 3x5 pixel font for the "SD" logo
GLYPHS = {
    "S": ["###", "#..", "###", "..#", "###"],
    "D": ["##.", "#.#", "#.#", "#.#", "##."],
}


def draw_text(px, x, y, text, color, scale=2):
    for glyph in text:
        for row, line in enumerate(GLYPHS[glyph]):
            for col, c in enumerate(line):
                if c == "#":
                    fill(px, rect_mask(x + col * scale, y + row * scale, x + col * scale + scale - 1, y + row * scale + scale - 1), color)
        x += 4 * scale


def sd_card():
    img = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    px = img.load()

    # Card body: portrait rectangle with the top right corner cut off diagonally
    x0, y0, x1, y1, notch = 13, 5, 49, 57, 10
    body = {(x, y) for (x, y) in rect_mask(x0, y0, x1, y1) if not (x - (x1 - notch)) > (y - y0)}
    draw_shadow(px, body)
    draw_bevelled(px, body, BLUE)

    # Gold contacts below the top edge
    for i in range(5):
        cx = x0 + 5 + i * 5
        contact = rect_mask(cx, y0 + 5, cx + 3, y0 + 15)
        if i == 4:
            contact = {(x, y) for (x, y) in contact if y >= y0 + 9}  # Shorter contact below the notch
        draw_bevelled(px, contact, GOLD, bevel=1)

    # Label with the "SD" logo and some lines of text
    label = rect_mask(x0 + 4, y0 + 22, x1 - 4, y1 - 5)
    draw_bevelled(px, label, LABEL, inset=True, bevel=1)
    draw_text(px, x0 + 8, y0 + 26, "SD", BLUE[2])
    for i, length in enumerate((20, 14)):
        fill(px, rect_mask(x0 + 8, y0 + 40 + i * 4, x0 + 8 + length, y0 + 41 + i * 4), TEXT)
    return img


def chip():
    img = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    px = img.load()

    # Quad flat package: square body with five pins on every side
    b0, b1 = 15, 48
    body = rect_mask(b0, b0, b1, b1)
    pins = []
    for i in range(5):
        p = b0 + 4 + i * 6
        pins.append(rect_mask(p, b0 - 7, p + 3, b0))  # Top
        pins.append(rect_mask(p, b1, p + 3, b1 + 7))  # Bottom
        pins.append(rect_mask(b0 - 7, p, b0, p + 3))  # Left
        pins.append(rect_mask(b1, p, b1 + 7, p + 3))  # Right

    draw_shadow(px, body.union(*pins))
    for pin in pins:
        draw_bevelled(px, pin, SILVER, bevel=1)
    draw_bevelled(px, body, DARK)

    # Pin 1 marker: recessed dot in the top left corner
    dot = {(x, y) for (x, y) in rect_mask(b0 + 5, b0 + 5, b0 + 10, b0 + 10)
           if not ((x in (b0 + 5, b0 + 10)) and (y in (b0 + 5, b0 + 10)))}
    draw_bevelled(px, dot, DARK, inset=True, bevel=1)

    # Engraved markings
    for i, length in enumerate((18, 12)):
        fill(px, rect_mask(b0 + 8, b0 + 18 + i * 5, b0 + 8 + length, b0 + 19 + i * 5), DARK[2])
    return img


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "main", "resources")
    os.makedirs(out, exist_ok=True)
    sd_card().save(os.path.join(out, "sd64.png"), optimize=True)
    chip().save(os.path.join(out, "chip64.png"), optimize=True)


if __name__ == "__main__":
    main()
