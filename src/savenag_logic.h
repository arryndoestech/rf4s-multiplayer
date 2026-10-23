/* savenag_logic.h - netsave: the host's save reminder (DESIGN.md section 14, Save reminder). Pure
 * logic: tests/savenag_test.c. savenag.c feeds it the game day, the saves and the real time.
 *
 * Only the host's save keeps the shared world and every guest's character (sidecar, DESIGN.md
 * section 3 Saving). After `days` game days without a save of this world, the host gets a toast;
 * again once on every further day, until it saves.
 *   game day   sn_day_key: ((year * 4 + season) * 30 + day - 1), a day starts at 6:00 (Day_OnAdvance
 *              runs at 6:00; events.c fes_day_key is the same rule)
 *   reference  the day of the last save, or the day the world was loaded (a fresh load is as good as
 *              a save: nothing is lost yet); a day before it (an older save loaded) moves it back
 *   toast      only while in the world, with a guest connected now or earlier in this world, and only
 *              once the condition held SN_SETTLE_MS of real time (not under the night's fade-out:
 *              the day changes at 6:00, while the bed scene still runs) */
#pragma once
#include <stdint.h>

#define SN_DAYS_MIN     1
#define SN_DAYS_MAX     7
#define SN_DAYS_DEF     3
#define SN_SETTLE_MS    8000

typedef struct {
    int inWorld;            /* a world was seen (the reference below is valid) */
    int32_t refDay;         /* day of the last save / the load */
    int saved;              /* refDay is a save (1) or the load (0) */
    int hadGuest;           /* a guest was connected while in this world */
    int32_t toastDay;       /* the day the last toast was shown (INT32_MIN none) */
    uint32_t pendingSince;  /* real ms the toast condition started to hold, 0 = not holding */
} SnState;

static __inline int sn_days_clamp(int d) { return d < SN_DAYS_MIN ? SN_DAYS_MIN : d > SN_DAYS_MAX ? SN_DAYS_MAX : d; }

static __inline int32_t sn_day_key(uint32_t day, uint32_t season, uint32_t year, uint32_t hour)
{
    int32_t k = ((int32_t)year * 4 + (int32_t)season) * 30 + (int32_t)day - 1;
    return hour < 6 ? k - 1 : k;
}

static __inline void sn_reset(SnState *s)
{
    s->inWorld = 0;
    s->refDay = 0;
    s->saved = 0;
    s->hadGuest = 0;
    s->toastDay = INT32_MIN;
    s->pendingSince = 0;
}

/* the host saved this world on day `day` */
static __inline void sn_saved(SnState *s, int32_t day)
{
    if (!s->inWorld) return;
    s->refDay = day;
    s->saved = 1;
    s->toastDay = INT32_MIN;
    s->pendingSince = 0;
}

/* game days since the reference, -1 = no world */
static __inline int sn_days_since(const SnState *s, int32_t day)
{
    return s->inWorld ? (day > s->refDay ? (int)(day - s->refDay) : 0) : -1;
}

/* One frame. inWorld: hosting and standing in a loaded world; day: sn_day_key of the clock (ignored
 * when !inWorld); guest: a guest is connected now; on / days: the setting; nowMs: real time (any
 * wrapping millisecond clock). Returns 1 when the toast is to be shown now (once). */
static __inline int sn_frame(SnState *s, int inWorld, int32_t day, int guest, int on, int days, uint32_t nowMs)
{
    if (!inWorld) { if (s->inWorld) sn_reset(s); return 0; }
    if (!s->inWorld) {   /* the world just loaded: as good as a save */
        sn_reset(s);
        s->inWorld = 1;
        s->refDay = day;
    }
    if (day < s->refDay) { s->refDay = day; s->toastDay = INT32_MIN; }
    if (guest) s->hadGuest = 1;
    if (!on || !s->hadGuest || sn_days_since(s, day) < sn_days_clamp(days) || day == s->toastDay) {
        s->pendingSince = 0;
        return 0;
    }
    if (!s->pendingSince) { s->pendingSince = nowMs ? nowMs : 1; return 0; }
    if (nowMs - s->pendingSince < SN_SETTLE_MS) return 0;
    s->toastDay = day;
    s->pendingSince = 0;
    return 1;
}
