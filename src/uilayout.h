/* uilayout.h - where the movable HUD pieces sit (DESIGN.md section 15, "Moving the HUD"). Pure
 * arithmetic, shared by options.c (rf4mp.ini [ui] *_pos), hud.cpp (placing and dragging) and
 * tests/uilayout_test.c.
 *
 * A position is an anchor point kept as fractions (0..1) of the game image, so it survives a new window
 * size. Each piece has a pivot: the point of its own box that sits on the anchor (the status line: its
 * lower-left corner; the player list: its upper-left; the chat: the chat box's upper-left, the log grows
 * up from there; the messages: their top centre). A piece is kept wholly on the image. */
#pragma once
#include <stdlib.h>

/* "x,y" with both in 0..1 -> 1; anything else (empty, one number, out of range, junk) -> 0 */
static __inline int ui_pos_parse(const char *s, float *fx, float *fy)
{
    char *end;
    double x, y;
    if (!s || !*s) return 0;
    x = strtod(s, &end);
    if (end == s || *end != ',') return 0;
    s = end + 1;
    y = strtod(s, &end);
    if (end == s) return 0;
    while (*end == ' ') end++;
    if (*end) return 0;
    if (!(x >= 0.0 && x <= 1.0 && y >= 0.0 && y <= 1.0)) return 0;   /* also NaN */
    *fx = (float)x; *fy = (float)y;
    return 1;
}

/* a pixel coordinate -> its fraction of the image along one axis, clamped to 0..1 */
static __inline float ui_frac(float v, float origin, float size)
{
    float f;
    if (!(size > 0.0f)) return 0.0f;
    f = (v - origin) / size;
    return f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
}

/* The box of a w x h piece whose pivot (px, py: fractions of the box) sits on the anchor (ax, ay),
 * moved back onto the image (rx, ry, rw, rh) where it sticks out. A piece larger than the image keeps
 * its top-left corner on the image. Returns the top-left corner. */
static __inline void ui_place(float ax, float ay, float w, float h, float px, float py,
                              float rx, float ry, float rw, float rh, float *x0, float *y0)
{
    float x = ax - px * w, y = ay - py * h;
    if (x + w > rx + rw) x = rx + rw - w;
    if (y + h > ry + rh) y = ry + rh - h;
    if (x < rx) x = rx;
    if (y < ry) y = ry;
    *x0 = x; *y0 = y;
}
