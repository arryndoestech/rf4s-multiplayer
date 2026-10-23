/* vitals.h - the status part of M_VITALS (DESIGN.md section 15, "Status in the player list"). Pure C,
 * shared by mp.c (send / receive), hud.cpp (drawing) and tests/vitals_test.c.
 *
 * M_VITALS is MsgVitals (24 B, proto.h) followed by a VitalsExt. A receiver reads the extension only when
 * the message is long enough for its first two bytes (ver, len) and takes at most len bytes of it; fields
 * past what arrived read as 0. So an older build that sends 24 bytes shows no conditions, an older
 * receiver (len >= 24) ignores the tail, and a later build may append fields behind food_left. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define VX_VER 1

/* Actor +0xB4 status conditions (Combat_ApplyDamageAndEffects +0xA2040 ORs a hit's in, Item_UseOnActor
 * +0xB4150 an item's; Actor_TickStatusConditionDamageAndIcon +0xA5440 ticks them and draws the icon,
 * whose frame is the bit index 0..6; the resist skills 0x1A..0x20 map onto them in this order). */
#define VX_POISON    0x01
#define VX_SEAL      0x02
#define VX_PARALYSIS 0x04
#define VX_SLEEP     0x08
#define VX_FATIGUE   0x10
#define VX_COLD      0x20
#define VX_FAINT     0x40
#define VX_AILMENTS  0x7F
#define VX_COUNT     7

#pragma pack(push, 1)
typedef struct {
    uint8_t  ver;        /* VX_VER */
    uint8_t  len;        /* bytes of this extension that were sent (sizeof(VitalsExt) for v1) */
    uint8_t  ailments;   /* actor +0xB4 & 0x7F */
    uint8_t  flags;      /* 0 (reserved) */
    uint16_t food_item;  /* the active food buff: actor +0x1F0 (u16 & 0x7FF), 0 = none */
    uint16_t reserved;
    uint32_t food_left;  /* actor +0x210: buff frames left (counted down while the clock runs) */
} VitalsExt;             /* 12 B */
#pragma pack(pop)

typedef struct { uint8_t bit; const char *tag, *name, *what; } VxCondition;

/* in bit order: the game's icon frame order */
static const VxCondition k_vxConditions[VX_COUNT] = {
    { VX_POISON,    "PSN",  "Poison",    "loses HP over time" },
    { VX_SEAL,      "SEAL", "Seal",      "cannot cast spells" },
    { VX_PARALYSIS, "PAR",  "Paralysis", "paralysed" },
    { VX_SLEEP,     "SLP",  "Sleep",     "asleep on the ground" },
    { VX_FATIGUE,   "FTG",  "Fatigue",   "RP is used up faster" },
    { VX_COLD,      "COLD", "Cold",      "loses RP over time" },
    { VX_FAINT,     "FNT",  "Faint",     "knocked out" },
};

static __inline void vx_fill(VitalsExt *x, unsigned ailments, unsigned foodItem, uint32_t foodLeft)
{
    memset(x, 0, sizeof *x);
    x->ver = VX_VER;
    x->len = (uint8_t)sizeof *x;
    x->ailments = (uint8_t)(ailments & VX_AILMENTS);
    if (foodLeft && (foodItem & 0x7FF)) { x->food_item = (uint16_t)(foodItem & 0x7FF); x->food_left = foodLeft; }
}

/* The extension of a received M_VITALS: msg is the whole message (len bytes), base = sizeof(MsgVitals).
 * 1 = present (missing fields 0), 0 = none (an older sender; *x all 0). */
static __inline int vx_read(const uint8_t *msg, int len, int base, VitalsExt *x)
{
    int n;
    memset(x, 0, sizeof *x);
    if (!msg || len < base + 2) return 0;
    n = msg[base + 1];
    if (msg[base] < 1 || n < 2) return 0;
    if (n > len - base) n = len - base;
    if (n > (int)sizeof *x) n = (int)sizeof *x;
    memcpy(x, msg + base, (size_t)n);
    x->ailments &= VX_AILMENTS;
    x->food_item &= 0x7FF;
    if (x->food_item >= 0x454) x->food_item = 0;   /* secgame: no item has that id (Item_GetItemIdCount +0x48CA0 = 1108); hud.cpp looks its name up */
    if (!x->food_item) x->food_left = 0;
    return 1;
}

/* the conditions as short tags, "PSN SEAL" ("" for none); returns how many */
static __inline int vx_tags(unsigned ailments, char *out, int n)
{
    int i, k = 0, o = 0;
    if (n > 0) out[0] = 0;
    for (i = 0; i < VX_COUNT; i++) {
        size_t l;
        if (!(ailments & k_vxConditions[i].bit)) continue;
        l = strlen(k_vxConditions[i].tag);
        if (o + (k ? 1 : 0) + (int)l >= n) break;
        if (k) out[o++] = ' ';
        memcpy(out + o, k_vxConditions[i].tag, l);
        o += (int)l;
        out[o] = 0;
        k++;
    }
    return k;
}

/* the buff's frames left as minutes:seconds at 60 frames a second (only while the clock runs) */
static __inline void vx_food_time(uint32_t frames, char *out, int n)
{
    uint32_t s = (frames + 59) / 60;
    if (n <= 0) return;
    if (s >= 3600) snprintf(out, (size_t)n, "%u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, (size_t)n, "%u:%02u", s / 60, s % 60);
}
