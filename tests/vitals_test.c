/* vitals.h test (DESIGN.md section 15, "Status in the player list"): the status extension of M_VITALS,
 * old and new senders and receivers, and the tags.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "proto.h"
#include "vitals.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { MsgVitals b; VitalsExt x; } Msg2;   /* what mp.c's hud_frame sends */

int main(void)
{
    Msg2 m;
    VitalsExt x;
    uint8_t buf[64];
    char t[64];

    /* 1. layout: the old 24 bytes unchanged, the extension right behind them */
    CHECK(sizeof(MsgVitals) == 24, "MsgVitals is %d bytes", (int)sizeof(MsgVitals));
    CHECK(sizeof(VitalsExt) == 12, "VitalsExt is %d bytes", (int)sizeof(VitalsExt));
    CHECK(sizeof(Msg2) == 36 && offsetof(Msg2, x) == 24, "M_VITALS with extension is %d bytes", (int)sizeof(Msg2));
    CHECK(offsetof(VitalsExt, ailments) == 2 && offsetof(VitalsExt, food_item) == 4 && offsetof(VitalsExt, food_left) == 8,
          "VitalsExt fields moved");

    /* 2. fill: conditions masked to 0x7F, a buff only with both an id and time left */
    vx_fill(&m.x, 0xFF, 0x1234, 5000);
    CHECK(m.x.ver == VX_VER && m.x.len == 12, "ver %d len %d", m.x.ver, m.x.len);
    CHECK(m.x.ailments == 0x7F, "ailments %02X", m.x.ailments);
    CHECK(m.x.food_item == (0x1234 & 0x7FF) && m.x.food_left == 5000, "food %d %u", m.x.food_item, m.x.food_left);
    vx_fill(&m.x, VX_POISON, 300, 0);
    CHECK(m.x.food_item == 0 && m.x.food_left == 0, "no time left = no buff");
    vx_fill(&m.x, VX_POISON, 0, 999);
    CHECK(m.x.food_item == 0 && m.x.food_left == 0, "no item = no buff");

    /* 3. round trip through the bytes a new sender puts on the wire */
    memset(&m, 0, sizeof m);
    m.b.type = M_VITALS; m.b.hp = 50;
    vx_fill(&m.x, VX_SEAL | VX_COLD, 512, 10800);
    memcpy(buf, &m, sizeof m);
    CHECK(vx_read(buf, (int)sizeof m, (int)sizeof(MsgVitals), &x) == 1, "new message has the extension");
    CHECK(x.ailments == (VX_SEAL | VX_COLD) && x.food_item == 512 && x.food_left == 10800, "round trip %02X %d %u",
          x.ailments, x.food_item, x.food_left);

    /* 4. an older sender (24 bytes, reserved zero): nothing */
    memset(&x, 0xAA, sizeof x);
    CHECK(vx_read(buf, 24, 24, &x) == 0 && x.ailments == 0 && x.food_item == 0 && x.food_left == 0, "old sender");
    CHECK(vx_read(buf, 25, 24, &x) == 0, "one byte of tail is not an extension");
    CHECK(vx_read(NULL, 36, 24, &x) == 0, "no message");

    /* 5. a shorter extension (a future build that sends less, or a cut message): missing fields read 0 */
    memcpy(buf, &m, sizeof m);
    buf[24 + 1] = 4;                                       /* len = ver, len, ailments, flags */
    CHECK(vx_read(buf, (int)sizeof m, 24, &x) == 1 && x.ailments == (VX_SEAL | VX_COLD) && x.food_item == 0 && x.food_left == 0,
          "short extension");
    buf[24 + 1] = 12;
    CHECK(vx_read(buf, 30, 24, &x) == 1 && x.food_item == 512 && x.food_left == 0, "message cut inside food_left");

    /* 6. a longer extension (a later build appends fields): the known part is read, the rest ignored */
    memcpy(buf, &m, sizeof m);
    buf[24 + 1] = 20;
    memset(buf + 36, 0x55, 8);
    CHECK(vx_read(buf, 44, 24, &x) == 1 && x.ailments == (VX_SEAL | VX_COLD) && x.food_left == 10800, "longer extension");

    /* 7. junk: version 0, len < 2, bits outside the mask, a food id over 0x7FF, time without an id */
    memcpy(buf, &m, sizeof m);
    buf[24] = 0;
    CHECK(vx_read(buf, (int)sizeof m, 24, &x) == 0, "version 0");
    buf[24] = 1; buf[25] = 1;
    CHECK(vx_read(buf, (int)sizeof m, 24, &x) == 0, "len 1");
    buf[25] = 12; buf[26] = 0xFF; buf[28] = 0x00; buf[29] = 0x08;   /* food id 0x800 -> 0 after the mask */
    CHECK(vx_read(buf, (int)sizeof m, 24, &x) == 1 && x.ailments == 0x7F && x.food_item == 0 && x.food_left == 0, "masked");

    /* 8. tags, in the game's icon order */
    CHECK(vx_tags(0, t, sizeof t) == 0 && t[0] == 0, "none");
    CHECK(vx_tags(VX_COLD | VX_POISON, t, sizeof t) == 2 && !strcmp(t, "PSN COLD"), "two: '%s'", t);
    CHECK(vx_tags(VX_AILMENTS, t, sizeof t) == 7 && !strcmp(t, "PSN SEAL PAR SLP FTG COLD FNT"), "all: '%s'", t);
    CHECK(vx_tags(VX_AILMENTS, t, 9) == 2 && !strcmp(t, "PSN SEAL"), "cut: '%s'", t);
    CHECK(k_vxConditions[0].bit == 0x01 && k_vxConditions[6].bit == 0x40, "bit order");

    /* 9. buff time as m:ss */
    vx_food_time(10800, t, sizeof t);
    CHECK(!strcmp(t, "3:00"), "10800 frames: '%s'", t);
    vx_food_time(61, t, sizeof t);
    CHECK(!strcmp(t, "0:02"), "61 frames round up: '%s'", t);
    vx_food_time(60u * 3725u, t, sizeof t);
    CHECK(!strcmp(t, "1:02:05"), "hours: '%s'", t);

    if (g_fail) { printf("vitals_test: %d FAILED\n", g_fail); return 1; }
    printf("vitals_test: all passed\n");
    return 0;
}
