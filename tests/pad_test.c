/* pad_logic.h test (DESIGN.md section 14, "Controller"): combo names, the chord detector that keeps a
 * combo's buttons from the game, and the emote wheel's pick from the stick.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include "pad_logic.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)
#define B(x) (1u << PB_##x)

/* one frame; returns the fired combo, *h hold, *s swallowed */
static int step(PadChord *c, uint32_t down, const uint32_t *combos, int *h, int *s)
{
    return pad_chord_step(c, down, combos, 2, h, s);
}

int main(void)
{
    char buf[64];
    uint32_t combos[2];
    PadChord c;
    int h, s, i, r;

    /* 1. names */
    CHECK(pad_combo_parse("back+start") == (B(BACK) | B(START)), "back+start");
    CHECK(pad_combo_parse(" Back + START ") == (B(BACK) | B(START)), "case and spaces");
    CHECK(pad_combo_parse("l3+r3") == (B(LS) | B(RS)) && pad_combo_parse("ls+rs") == (B(LS) | B(RS)), "stick clicks");
    CHECK(pad_combo_parse("select+menu") == (B(BACK) | B(START)), "aliases");
    CHECK(pad_combo_parse("lb+rb+y") == (B(LB) | B(RB) | B(Y)), "three buttons");
    CHECK(!pad_combo_parse("off") && !pad_combo_parse("") && !pad_combo_parse(NULL), "off / empty");
    CHECK(!pad_combo_parse("start"), "one button is no combo");
    CHECK(!pad_combo_parse("back+back"), "the same button twice");
    CHECK(!pad_combo_parse("back+trigger"), "unknown name");
    CHECK(!pad_combo_parse("back+") && !pad_combo_parse("+start") && !pad_combo_parse("back start"), "malformed");
    CHECK(!pad_combo_parse("a+b+x+y+lb"), "five buttons");
    CHECK(!pad_combo_parse("averyveryverylongname+b"), "long word");
    pad_combo_label(B(START) | B(BACK), buf, sizeof buf);
    CHECK(!strcmp(buf, "Back+Start"), "label %s", buf);
    pad_combo_label(B(LS) | B(RS), buf, sizeof buf);
    CHECK(!strcmp(buf, "L3+R3"), "label %s", buf);
    pad_combo_label(0, buf, sizeof buf);
    CHECK(!buf[0], "empty label");
    pad_combo_label(B(BACK) | B(START), buf, 6);
    CHECK(!strcmp(buf, "Back"), "a short buffer keeps whole names: %s", buf);

    combos[0] = B(BACK) | B(START);
    combos[1] = B(LS) | B(RS);

    /* 2. both buttons in the same frame: fires at once, swallowed until everything is up */
    memset(&c, 0, sizeof c);
    r = step(&c, B(BACK) | B(START), combos, &h, &s);
    CHECK(r == 0 && s && !h, "same frame: %d %d %d", r, s, h);
    r = step(&c, B(BACK) | B(START), combos, &h, &s);
    CHECK(r == -1 && s, "still held: swallowed");
    r = step(&c, B(START), combos, &h, &s);
    CHECK(r == -1 && s, "one let go: still swallowed");
    r = step(&c, 0, combos, &h, &s);
    CHECK(r == -1 && !s && !h, "all up: free");

    /* 3. Back first, Start four frames later: held from the game, then fires */
    memset(&c, 0, sizeof c);
    r = step(&c, B(BACK), combos, &h, &s);
    CHECK(r == -1 && h && !s, "Back down: a hold");
    for (i = 0; i < 3; i++) { r = step(&c, B(BACK), combos, &h, &s); CHECK(r == -1 && h, "waiting %d", i); }
    r = step(&c, B(BACK) | B(START), combos, &h, &s);
    CHECK(r == 0 && s, "Start joins: fires");
    step(&c, 0, combos, &h, &s);

    /* 4. a tap of Back: the hold ends when it is let go (pad.cpp replays it) */
    memset(&c, 0, sizeof c);
    step(&c, B(BACK), combos, &h, &s);
    step(&c, B(BACK), combos, &h, &s);
    CHECK(h, "held");
    r = step(&c, 0, combos, &h, &s);
    CHECK(r == -1 && !h && !s, "let go: hold over");
    CHECK(c.tap == B(BACK), "the tap is to be replayed: %X", c.tap);
    step(&c, 0, combos, &h, &s);
    CHECK(!c.tap, "replayed once");

    /* 5. Back held too long: shown to the game; Start then is no combo and is not held back */
    memset(&c, 0, sizeof c);
    for (i = 0; i < PAD_HOLD_FRAMES; i++) { step(&c, B(BACK), combos, &h, &s); CHECK(h, "hold frame %d", i); }
    step(&c, B(BACK), combos, &h, &s);
    CHECK(!h && (c.visible & B(BACK)), "past the window: Back is the game's");
    r = step(&c, B(BACK) | B(START), combos, &h, &s);
    CHECK(r == -1 && !h, "Start with a visible Back: no combo, no hold (%d %d)", r, h);
    step(&c, 0, combos, &h, &s);

    /* 6. a button outside every combo never holds; a combo button pressed while it is held still can */
    memset(&c, 0, sizeof c);
    r = step(&c, B(A), combos, &h, &s);
    CHECK(r == -1 && !h, "A alone: passes");
    r = step(&c, B(A) | B(LS), combos, &h, &s);
    CHECK(r == -1 && h, "L3 with A held: a hold");
    r = step(&c, B(A) | B(LS) | B(RS), combos, &h, &s);
    CHECK(r == 1 && s, "R3: the emote combo");
    step(&c, 0, combos, &h, &s);

    /* 7. a disabled combo (0) neither holds nor fires */
    {
        uint32_t off[2] = { 0, B(LS) | B(RS) };
        memset(&c, 0, sizeof c);
        r = step(&c, B(BACK) | B(START), off, &h, &s);
        CHECK(r == -1 && !h && !s, "menu off: Back+Start pass");
        step(&c, 0, off, &h, &s);
    }

    /* 8. combos switched off while a hold runs (the panel opened by F9): the hold ends */
    memset(&c, 0, sizeof c);
    step(&c, B(BACK), combos, &h, &s);
    {
        uint32_t none[2] = { 0, 0 };
        r = step(&c, B(BACK), none, &h, &s);
        CHECK(r == -1 && !h, "no combos: hold over");
    }
    step(&c, 0, combos, &h, &s);

    /* 9. Start then Back (the other order) fires too */
    memset(&c, 0, sizeof c);
    step(&c, B(START), combos, &h, &s);
    r = step(&c, B(START) | B(BACK), combos, &h, &s);
    CHECK(r == 0, "Start first");

    /* 9b. what the game reads as up (pad_chord_block) */
    memset(&c, 0, sizeof c);
    CHECK(pad_chord_block(&c, combos, 2) == (B(BACK) | B(START) | B(LS) | B(RS)), "idle: every combo button is held back before it goes down");
    step(&c, B(BACK), combos, &h, &s);
    CHECK(pad_chord_block(&c, combos, 2) & B(BACK), "in the hold: Back held back");
    step(&c, B(BACK) | B(A), combos, &h, &s);
    CHECK(h && !(pad_chord_block(&c, combos, 2) & B(A)) && (c.visible & B(A)), "A in the hold: not held back");
    for (i = 0; i < PAD_HOLD_FRAMES; i++) step(&c, B(BACK) | B(A), combos, &h, &s);
    CHECK(!h && !c.tap, "timed out, nothing to replay (still held)");
    CHECK(pad_chord_block(&c, combos, 2) == (B(LS) | B(RS)), "Back shown: Back+Start can no longer form, Start passes: %X", pad_chord_block(&c, combos, 2));
    step(&c, 0, combos, &h, &s);
    CHECK(pad_chord_block(&c, combos, 2) == (B(BACK) | B(START) | B(LS) | B(RS)), "all up: held back again");
    step(&c, B(LS) | B(RS), combos, &h, &s);
    CHECK(pad_chord_block(&c, combos, 2) & (B(LS) | B(RS)), "fired: swallowed");
    step(&c, B(LS) | B(RS) | B(A), combos, &h, &s);
    CHECK(!(pad_chord_block(&c, combos, 2) & B(A)), "a press after the fire is not the combo's (pad.cpp hides all while the window is up)");
    step(&c, 0, combos, &h, &s);
    pad_chord_hidden(&c);
    CHECK(!c.visible && !c.age, "hidden: nothing seen");
    {
        uint32_t none[2] = { 0, 0 };
        CHECK(pad_chord_block(&c, none, 2) == 0, "no combos enabled: nothing held back");
    }

    /* 10. held-at-open buttons are no input until let go */
    {
        uint32_t ign = B(BACK) | B(START);
        CHECK(pad_feed(&ign, B(BACK) | B(START)) == 0, "both held");
        CHECK(pad_feed(&ign, B(START) | B(A)) == B(A), "A is input, Start still ignored");
        CHECK(pad_feed(&ign, B(A)) == B(A), "Start let go");
        CHECK(pad_feed(&ign, B(START) | B(A)) == (B(START) | B(A)), "Start pressed again: input");
    }

    /* 11. the wheel: 9 slots, slot 0 at the top, clockwise */
    CHECK(pad_wheel_pick(0, 1, 9, 0.5f) == 0, "up");
    CHECK(pad_wheel_pick(1, 0, 9, 0.5f) == 2, "right (90 deg / 40 = 2.25)");
    CHECK(pad_wheel_pick(0, -1, 9, 0.5f) == 5 || pad_wheel_pick(0, -1, 9, 0.5f) == 4, "down (180 deg / 40 = 4.5)");
    CHECK(pad_wheel_pick(-1, 0, 9, 0.5f) == 7, "left (270 / 40 = 6.75)");
    CHECK(pad_wheel_pick(-0.2f, 0.98f, 9, 0.5f) == 0, "a little left of up wraps to 0");
    CHECK(pad_wheel_pick(-0.5f, 0.86f, 9, 0.5f) == 8, "330 deg: the last slot");
    CHECK(pad_wheel_pick(0.1f, 0.1f, 9, 0.5f) == -1, "dead zone");
    CHECK(pad_wheel_pick(0, 1, 0, 0.5f) == -1, "no slots");
    CHECK(pad_wheel_pick(1, 0, 4, 0.5f) == 1 && pad_wheel_pick(0, -1, 4, 0.5f) == 2 && pad_wheel_pick(-1, 0, 4, 0.5f) == 3, "4 slots");
    CHECK(pad_wheel_step(-1, 1, 9) == 0 && pad_wheel_step(-1, -1, 9) == 8, "D-pad from nothing");
    CHECK(pad_wheel_step(8, 1, 9) == 0 && pad_wheel_step(0, -1, 9) == 8 && pad_wheel_step(3, 1, 9) == 4, "D-pad wraps");

    if (g_fail) { printf("pad_test: %d FAILED\n", g_fail); return 1; }
    printf("pad_test: all passed\n");
    return 0;
}
