/* pad_logic.h - the pure decisions behind controller support (pad.cpp, DESIGN.md section 14
 * "Controller"): button-combo names, the chord detector that keeps a combo's buttons from the game,
 * and the emote wheel's pick from the stick angle. Buttons are SDL_GameControllerButton indices
 * (bit i = button i). No game memory is touched here, so tests/pad_test.c runs it offline.
 *
 * The chord detector. A combo (two to four buttons, e.g. Back+Start) must never also do what its
 * buttons do in the game. pad.cpp sits in the game's own SDL controller reads and reports the buttons
 * of pad_chord_block() as up, so a button of a combo that can still form is not shown to the game when it
 * goes down: a "hold" starts. It ends one of three ways: every button of an enabled combo is down, none
 * of which the game had seen before (the combo fires; every button down then stays hidden until all are
 * up); every combo button that rose in the hold is up again (a tap: those are in c->tap, which pad.cpp
 * reports down for one read so the game sees the press and the release); or PAD_HOLD_FRAMES went by
 * (what is still held is shown, so the game sees the press that much later). A button the game already
 * sees (held from before) never completes a combo, and a button in no enabled combo is never held back. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <math.h>

enum { PB_A, PB_B, PB_X, PB_Y, PB_BACK, PB_GUIDE, PB_START, PB_LS, PB_RS, PB_LB, PB_RB,
       PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT, PB_COUNT };

#define PAD_HOLD_FRAMES  8      /* frames a combo button is kept from the game while the combo may still form */
#define PAD_COMBO_MAX    4      /* buttons in one combo */

static const struct { const char *name; int b; } pad_k_names[] = {
    { "a", PB_A }, { "b", PB_B }, { "x", PB_X }, { "y", PB_Y },
    { "back", PB_BACK }, { "select", PB_BACK }, { "view", PB_BACK }, { "guide", PB_GUIDE },
    { "start", PB_START }, { "menu", PB_START },
    { "ls", PB_LS }, { "l3", PB_LS }, { "rs", PB_RS }, { "r3", PB_RS },
    { "lb", PB_LB }, { "l1", PB_LB }, { "rb", PB_RB }, { "r1", PB_RB },
    { "up", PB_UP }, { "down", PB_DOWN }, { "left", PB_LEFT }, { "right", PB_RIGHT },
};
static const char *const pad_k_label[PB_COUNT] = {
    "A", "B", "X", "Y", "Back", "Guide", "Start", "L3", "R3", "LB", "RB", "Up", "Down", "Left", "Right" };

/* "back+start" (case and spaces ignored) -> button mask; 0 = "off", empty, an unknown name, one button only
 * or more than PAD_COMBO_MAX */
static __inline uint32_t pad_combo_parse(const char *s)
{
    uint32_t m = 0;
    int n = 0;
    if (!s) return 0;
    for (;;) {
        char w[16];
        int k = 0, i, b = -1;
        while (*s == ' ' || *s == '\t') s++;
        while (*s && *s != '+' && *s != ' ' && *s != '\t') { if (k < (int)sizeof w - 1) w[k++] = (char)tolower((unsigned char)*s); else return 0; s++; }
        w[k] = 0;
        while (*s == ' ' || *s == '\t') s++;
        if (!k) return 0;
        for (i = 0; i < (int)(sizeof pad_k_names / sizeof pad_k_names[0]); i++) if (!strcmp(w, pad_k_names[i].name)) b = pad_k_names[i].b;
        if (b < 0 || (m & (1u << b))) return 0;
        m |= 1u << b;
        n++;
        if (!*s) break;
        if (*s != '+') return 0;
        s++;
    }
    return n >= 2 && n <= PAD_COMBO_MAX ? m : 0;
}

/* "Back+Start" */
static __inline void pad_combo_label(uint32_t m, char *buf, int n)
{
    static const int order[PB_COUNT] = { PB_BACK, PB_START, PB_GUIDE, PB_LB, PB_RB, PB_LS, PB_RS, PB_A, PB_B, PB_X, PB_Y,
                                         PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT };
    int i, len = 0;
    if (n <= 0) return;
    buf[0] = 0;
    for (i = 0; i < PB_COUNT; i++) {
        int b = order[i], k;
        if (!(m & (1u << b))) continue;
        k = (int)strlen(pad_k_label[b]);
        if (len + (len ? 1 : 0) + k >= n) break;
        if (len) buf[len++] = '+';
        memcpy(buf + len, pad_k_label[b], (size_t)k + 1);
        len += k;
    }
}

typedef struct {
    uint32_t prev;      /* buttons down last frame */
    uint32_t visible;   /* held, and the game has seen them */
    uint32_t pend;      /* rose during the running hold */
    uint32_t swallow;   /* a combo fired: kept from the game until every button is up */
    uint32_t tap;       /* this frame: held-back buttons let go before the hold ended (replay them) */
    int      age;       /* frames of the running hold; 0 = none */
} PadChord;

/* the enabled combos' buttons that can still form a combo (none of its buttons seen by the game) */
static __inline uint32_t pad_chord_members(const PadChord *c, const uint32_t *combos, int n)
{
    uint32_t m = 0;
    int i;
    for (i = 0; i < n; i++) if (!(combos[i] & c->visible)) m |= combos[i];
    return m;
}

/* One frame. down = buttons down now; combos[i] = an enabled combo's mask (0 = not now).
 * Returns the combo that fired this frame, or -1. *hold = 1 while a hold runs, *swallowed = 1 while a
 * fired combo's buttons are still down. */
static __inline int pad_chord_step(PadChord *c, uint32_t down, const uint32_t *combos, int n, int *hold, int *swallowed)
{
    uint32_t rose = down & ~c->prev, members;
    int i;
    c->prev = down;
    c->visible &= down;
    c->tap = 0;
    *hold = 0;
    if (c->swallow) {
        if (!down) c->swallow = 0;
        else { c->age = 0; c->pend = 0; *swallowed = 1; return -1; }
    }
    *swallowed = 0;
    members = pad_chord_members(c, combos, n);
    if (!c->age) {
        if (!(rose & members)) { c->visible |= rose; return -1; }
        c->age = 1;
        c->pend = rose & members;
        c->visible |= rose & ~members;   /* the others were never held back */
    } else {
        c->age++;
        c->pend |= rose & members;
        c->visible |= rose & ~members;
    }
    for (i = 0; i < n; i++) {
        uint32_t m = combos[i];
        if (m && (down & m) == m && !(m & c->visible)) {
            c->age = 0;
            c->pend = 0;
            c->swallow = down;
            c->visible = 0;
            *swallowed = 1;
            return i;
        }
    }
    if (!(down & c->pend) || !(c->pend & members) || c->age > PAD_HOLD_FRAMES) {   /* a tap, no combo left, or too slow */
        c->tap = c->pend & ~down;
        c->visible |= down;
        c->age = 0;
        c->pend = 0;
        return -1;
    }
    *hold = 1;
    return -1;
}

/* After a step: the buttons the game is to read as up. A combo button not seen by the game is held back
 * already before it goes down (the SDL read that sees it go down comes before the frame's step). */
static __inline uint32_t pad_chord_block(const PadChord *c, const uint32_t *combos, int n)
{
    return c->swallow | (pad_chord_members(c, combos, n) & ~c->visible);
}

/* The game sees nothing of the controller (a window has it): what it sees as held is nothing. */
static __inline void pad_chord_hidden(PadChord *c)
{
    c->visible = 0;
    c->pend = 0;
    c->age = 0;
}

/* Buttons held when a window opened are not its input until they are let go. */
static __inline uint32_t pad_feed(uint32_t *ignore, uint32_t down)
{
    *ignore &= down;
    return down & ~*ignore;
}

/* The wheel's slot under the stick: x right +, y up + (both -1..1); slot 0 at the top, then clockwise,
 * each slot 360/n degrees wide and centred on its direction. -1 = the stick is inside the dead zone. */
static __inline int pad_wheel_pick(float x, float y, int n, float dead)
{
    float deg, w;
    int k;
    if (n <= 0 || x * x + y * y < dead * dead) return -1;
    deg = atan2f(x, y) * 57.29578f;   /* 0 = up, 90 = right */
    if (deg < 0) deg += 360.0f;
    w = 360.0f / (float)n;
    k = (int)floorf((deg + w * 0.5f) / w);
    return k % n;
}

/* D-pad on the wheel: dir +1 = clockwise, -1 = counter-clockwise; from no slot, +1 starts at the top
 * and -1 at the last slot */
static __inline int pad_wheel_step(int cur, int dir, int n)
{
    if (n <= 0) return -1;
    if (cur < 0 || cur >= n) return dir < 0 ? n - 1 : 0;
    return ((cur + dir) % n + n) % n;
}
