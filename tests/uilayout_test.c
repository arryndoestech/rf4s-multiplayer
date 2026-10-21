/* uilayout.h test (DESIGN.md section 15, "Moving the HUD"): the [ui] *_pos values, the fraction a dragged
 * anchor is saved as, and how a piece is kept on the game image.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <math.h>
#include "uilayout.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)
#define NEAR(a, b) (fabsf((a) - (b)) < 1e-4f)

int main(void)
{
    float x = -1, y = -1;

    /* 1. parsing: two numbers in 0..1 separated by a comma */
    CHECK(ui_pos_parse("0.25,0.75", &x, &y) && NEAR(x, 0.25f) && NEAR(y, 0.75f), "plain %f %f", x, y);
    CHECK(ui_pos_parse("0,1", &x, &y) && x == 0.0f && y == 1.0f, "edges");
    CHECK(ui_pos_parse("0.5, 0.5 ", &x, &y) && NEAR(y, 0.5f), "spaces around the second number");
    x = y = -1;
    CHECK(!ui_pos_parse("", &x, &y) && !ui_pos_parse(NULL, &x, &y), "empty / missing");
    CHECK(!ui_pos_parse("0.5", &x, &y), "one number");
    CHECK(!ui_pos_parse("0.5;0.5", &x, &y), "wrong separator");
    CHECK(!ui_pos_parse("1.5,0.5", &x, &y) && !ui_pos_parse("0.5,-0.1", &x, &y), "out of range");
    CHECK(!ui_pos_parse("0.5,0.5x", &x, &y) && !ui_pos_parse("a,b", &x, &y), "junk");
    CHECK(!ui_pos_parse("nan,0.5", &x, &y), "NaN");
    CHECK(x == -1 && y == -1, "a refused value leaves the outputs alone");

    /* 2. a pixel -> its fraction of the image, clamped */
    CHECK(NEAR(ui_frac(500, 100, 800), 0.5f), "middle");
    CHECK(ui_frac(50, 100, 800) == 0.0f && ui_frac(1000, 100, 800) == 1.0f, "clamped");
    CHECK(ui_frac(10, 0, 0) == 0.0f, "no image");
    /* the same fraction lands on the same relative spot of another window size */
    {
        float f = ui_frac(320, 0, 1280);
        CHECK(NEAR(f * 1920, 480), "1280 -> 1920 wide: %f", f * 1920);
    }

    /* 3. placing: the pivot sits on the anchor */
    ui_place(100, 600, 200, 30, 0.0f, 1.0f, 0, 0, 1280, 720, &x, &y);   /* lower-left pivot (status line) */
    CHECK(x == 100 && y == 570, "lower-left pivot %f %f", x, y);
    ui_place(640, 100, 300, 50, 0.5f, 0.0f, 0, 0, 1280, 720, &x, &y);   /* top-centre pivot (messages) */
    CHECK(x == 490 && y == 100, "top-centre pivot %f %f", x, y);

    /* 4. kept on the image */
    ui_place(1270, 710, 200, 100, 0.0f, 0.0f, 0, 0, 1280, 720, &x, &y);
    CHECK(x == 1080 && y == 620, "pushed back from the lower right %f %f", x, y);
    ui_place(5, 10, 200, 100, 0.0f, 1.0f, 0, 0, 1280, 720, &x, &y);
    CHECK(x == 5 && y == 0, "pushed down from the top %f %f", x, y);
    ui_place(0, 0, 200, 100, 0.5f, 0.5f, 0, 0, 1280, 720, &x, &y);
    CHECK(x == 0 && y == 0, "pushed in from the upper left %f %f", x, y);
    ui_place(100, 100, 2000, 1000, 0.0f, 0.0f, 0, 0, 1280, 720, &x, &y);
    CHECK(x == 0 && y == 0, "larger than the image: top-left on it %f %f", x, y);
    ui_place(300, 200, 100, 50, 0.0f, 0.0f, 160, 0, 960, 720, &x, &y);    /* a letterboxed image (hud_fit=fit) */
    CHECK(x == 300 && y == 200, "inside an offset image %f %f", x, y);
    ui_place(100, 200, 100, 50, 0.0f, 0.0f, 160, 0, 960, 720, &x, &y);
    CHECK(x == 160, "left of an offset image %f", x);

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("all passed\n");
    return 0;
}
