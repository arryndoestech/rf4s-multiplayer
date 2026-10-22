/* desync.h - desync detector with automatic repair (syncguard 2026-10-22; DESIGN.md section 5, "Desync checks").
 *
 * Every desync_every seconds (default 45; right after a full snapshot or a morning too) a synced guest hashes
 * the state_sync engine's agreed copy of every comparable region, in 512-byte chunks, and sends the hashes to
 * the host (M_SYNCCHK report), right after its collect so the report follows its last delta. The host hashes
 * its own snapshot for that guest (what it believes the guest has) for each region that has no message in
 * flight (ssx_region_comparable), and answers which chunks differ (M_SYNCCHK result, with its bytes for small
 * ranges, so the guest logs both values). It then repairs: the differing ranges go out as a state-sync repair
 * message (kind 2, as an M_DELTA), or, when that is not possible (too big, too many regions), the guest is told
 * to fetch the whole world (send_resync). Repairs are rate-limited; a region that keeps diverging is logged
 * loudly once. The report also carries cheap non-region facts (monster role on the place, villager scene
 * owners, the ground-item list of the place); mismatches that persist over two reports are logged.
 *
 * desync.c's core (dsx_*) is game-agnostic (tests/state_sync_test.c drives two engines with it); the game glue
 * (desync_*) is left out when DESYNC_OFFLINE is defined. */
#pragma once
#include <stdint.h>
#include "state_sync.h"

#define M_SYNCCHK 61         /* both, reliable: u8 type, u8 kind (DSK_*), then the body (DESIGN.md section 4) */
enum { DSK_REPORT = 1,       /* g->h: DsReportHead + DsExtras + n x { u16 region, u16 chunks, u32 hash[chunks] } */
       DSK_RESULT = 2 };     /* h->g: DsResultHead + ndiff x { u16 region, u32 off, u32 len, u16 nbytes, bytes } */
#define DS_WIRE   1
#define DS_CHUNK  512        /* bytes per hashed chunk (a multiple of every unit but SS_MAX_LEX's; those regions are one chunk) */

/* result status bits */
#define DSR_BUSY      0x01   /* the host could not compare now (night, held messages, not synced): try again soon */
#define DSR_REPAIRED  0x02   /* the differing ranges follow as a repair (M_DELTA) */
#define DSR_RESYNC    0x04   /* repair not possible: fetch the whole world (send_resync) */
#define DSR_LIMITED   0x08   /* differences found, repair held back by the rate limit (the next check finds them again) */
#define DSR_TABLE     0x10   /* the region tables differ: nothing compared */

#pragma pack(push, 1)
typedef struct {             /* the non-region facts of a report (both sides fill their own) */
    uint8_t  valid;          /* 0 = this PC is not in the field */
    uint8_t  role;           /* monsters_place_role: 0 off, 1 authority, 2 mirror */
    int8_t   stream_from;    /* a mirror's authority (player index), else -1 */
    uint8_t  gi_ok;          /* gi_count / gi_xor valid */
    uint16_t room;           /* g_currentRoomId (+0x9EC578) */
    uint16_t gi_count;       /* shared ground items listed on this place */
    uint32_t place;          /* monsters_place_key (maze floors) */
    uint32_t gi_xor;         /* XOR of their mixed ids */
    int8_t   owner[24];      /* villager c = 1..23: the player whose scene drives it here (npcs_scene_owner), -1 */
} DsExtras;                  /* 40 B */
typedef struct {
    uint8_t  type, kind, wire, flags;
    uint32_t id;             /* the guest's check number */
    uint32_t applied;        /* host messages the guest had applied (ssx_msgs_applied) */
    uint16_t nregions;       /* the guest's region table: count ... */
    uint16_t nlisted;        /* regions in this report */
    uint32_t table_sig;      /* ... and a hash of its names and sizes */
} DsReportHead;              /* 20 B */
typedef struct {
    uint8_t  type, kind, wire, status;
    uint32_t id;
    uint16_t compared, skipped, ndiff, reserved;
} DsResultHead;              /* 16 B */
#pragma pack(pop)

typedef struct {
    void *user;
    void (*send)(void *user, int player, const void *msg, int len);        /* reliable, ordered */
    void (*send_repair)(void *user, int player, const void *ssmsg, int len);/* a state-sync message as M_DELTA */
    void (*log)(void *user, const char *line);
    void (*toast)(void *user, const char *line);
    void (*resync)(void *user);                                             /* guest: fetch the whole world */
    void (*extras)(void *user, DsExtras *out);                              /* optional */
    /* optional, host: its ground-item list on (room, place); 0 ok, -1 not known now */
    int  (*gi_digest)(void *user, uint16_t room, uint32_t place, uint16_t *count, uint32_t *xr);
} ds_io;

typedef struct {
    uint32_t reports, results;      /* sent / received (guest), received / sent (host) */
    uint32_t compared, skipped;     /* regions */
    uint32_t mismatches;            /* differing ranges found */
    uint32_t repairs, resyncs, limited, busy;
    uint32_t extra_mismatches;      /* non-region facts that disagreed twice in a row */
} ds_stats;

typedef struct ds_ctx ds_ctx;
ds_ctx *dsx_create(ss_ctx *engine, int is_host, const ds_io *io);
void dsx_destroy(ds_ctx *d);
void dsx_set_interval(ds_ctx *d, uint32_t ms);           /* 0 = no periodic checks (a requested one still runs) */
void dsx_reset(ds_ctx *d);                               /* world unloaded / reloaded: forget checks and caches */
void dsx_tick(ds_ctx *d, uint32_t now_ms);               /* every frame: refreshes stale hashes within a budget */
void dsx_check_soon(ds_ctx *d, uint32_t now_ms, uint32_t delay_ms);   /* guest: after a full, a repair */
/* guest, right after its collect in the same frame: sends a report when one is due; can_check = synced, no
 * night, no scene here. Returns 1 if a report went out. */
int  dsx_guest_after_collect(ds_ctx *d, uint32_t now_ms, int can_check);
/* an M_SYNCCHK from player (host: the guest's player index 1..3; guest: 0); host: can_check = that guest is
 * synced and the host is not in a night */
void dsx_on_message(ds_ctx *d, int player, const uint8_t *msg, int len, uint32_t now_ms, int can_check);
void dsx_peer_left(ds_ctx *d, int player);
const ds_stats *dsx_stats(ds_ctx *d);
uint32_t dsx_table_sig(ss_ctx *engine);

#ifndef DESYNC_OFFLINE
/* ---- game glue (mp.c) ---- */
void desync_init(const char *ini, int is_guest);        /* mp_init, after ss_init: [mp] desync_every=, RF4MP_DESYNC_* */
int  desync_on_message(int peer, const uint8_t *msg, int len);   /* 1 = an M_SYNCCHK (handled) */
void desync_tick(void);                                  /* every frame of a session (session_frame) */
void desync_after_collect(void);                         /* guest: right after its collect went out */
void desync_on_full_applied(void);                       /* guest: an M_FULL was applied (join, resync, morning) */
void desync_player_left(int player);                     /* host: a guest left or reloaded */
int  desync_stats_copy(ds_stats *out);                   /* the session summary (sessrep.c): 0 = no checks here */
#endif
