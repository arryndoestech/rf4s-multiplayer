/* fz_rewardbox - rewardbox_logic.h, the shared reward box: the 120-byte record (g_lastRewardPopupRecord,
 * inside the synced region `requests`, so another PC writes it) read by rb_key_of_record / rb_slot_*,
 * and the per-frame state machine fed with it (rb_observe, rb_box_new, rb_box_action, rb_may_spawn,
 * rb_open_mode, rb_done_add / _has, rb_opened_is_mine). Input: frames of [u8 op][u8 dt][record 120 B]. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/rewardbox_logic.h"

const char *fuzz_name(void) { return "rewardbox"; }

void fuzz_init(void)
{
    static uint8_t b[(2 + RB_REC_SIZE) * 3];
    int k;
    memset(b, 0, sizeof b);
    for (k = 0; k < 3; k++) {
        uint8_t *r = b + (2 + RB_REC_SIZE) * k + 2;
        uint16_t w = (uint16_t)(0x123 | 3 << 11), room = 7, x = 100, y = 200;
        b[(2 + RB_REC_SIZE) * k] = (uint8_t)k;
        b[(2 + RB_REC_SIZE) * k + 1] = 20;
        memcpy(r, &w, 2); r[4] = 5;
        memcpy(r + RB_REC_ROOM, &room, 2); memcpy(r + RB_REC_X, &x, 2); memcpy(r + RB_REC_Y, &y, 2);
    }
    fuzz_seed(b, sizeof b);
    fuzz_set_max(4096);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static RbState s;
    FuzzIn in = { data, n, 0 };
    uint32_t now = 5000;
    memset(&s, 0, sizeof s);
    while (fz_left(&in) >= 2 + RB_REC_SIZE) {
        int op = (int)fz_u8(&in), valid, changed, i, a;
        uint8_t rec[RB_REC_SIZE];
        size_t got;
        RbKey k, own;
        now += fz_u8(&in) * 100;
        memcpy(rec, fz_take(&in, RB_REC_SIZE, &got), RB_REC_SIZE);
        valid = rb_key_of_record(rec, &k);
        for (i = 0; i < RB_SLOTS; i++) {
            if (rb_slot_item(rec, i) > 0x7FF) fuzz_fail("slot item past 11 bits");
            rb_slot_byte(rec, i);
        }
        changed = rb_observe(&s, valid, &k);
        own = k; own.room = (uint16_t)(op >> 2);
        if (op & 1) rb_box_new(&s, op & 2, changed, valid, &k, (uint16_t)(op * 37), &own);
        a = rb_box_action(&s, valid, &k);
        if (a < RBA_NONE || a > RBA_REFRESH) fuzz_fail("action %d", a);
        if (a == RBA_REMOVE || a == RBA_DROP) rb_box_gone(&s);
        rb_may_spawn(&s, valid, &k, k.room, op & 4, op & 8, now);
        if (rb_open_mode(&s, valid, &k) == RBO_SHARED && (op & 16)) { rb_done_add(&s, &k, now); rb_box_gone(&s); }
        rb_opened_is_mine(&s, &own);
        rb_done_has(&s, &k, now);
        if (s.kind < RB_NONE || s.kind > RB_WORLD) fuzz_fail("kind %d", s.kind);
    }
}
