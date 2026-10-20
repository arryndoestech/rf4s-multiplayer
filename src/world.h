/* world.c - live refresh of the shared world (DESIGN.md section 5).
 *
 * The state sync writes received bytes straight into memory. world.c makes the game's live objects
 * on the current map follow those bytes (crop and debris sprites, map objects, placed furniture,
 * the record copy a loaded villager or monster carries), keeps the guest's PC from running the
 * daily world processing on its own, and repairs the shared "town event started" bit. */
#pragma once
#include <stdint.h>

/* Once, after ss_init (it looks up its regions by name) and before the first frame. Installs the
 * Day_OnAdvance call-site hooks and the calendar-callback dispatch patch. */
void world_install(void);

/* Chain after clock_write_hook (only called for SSF_CUSTOM regions). Notes what changed in its
 * regions and returns 0: the engine still does the write. Returns 0 for every other region. */
int  world_write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len);

/* Every frame on the game thread, after the network messages were applied (after pump_network)
 * and before the deltas are collected. Refreshes at most a few objects per frame. */
void world_tick(void);

/* The world was unloaded or reloaded (call wherever mp.c calls ss_reset). Drops pending work. */
void world_reset(void);

/* Guest: call right after ss_apply_full applied a host snapshot (the morning, a day advance, a
 * resync). Runs the guest's local part of a day change that waited for the host's world. */
void world_on_full_applied(void);

/* ---- host-arbitrated allocation (DESIGN.md section 5, "Allocation") ----
 *
 * Shared lists whose free entries every PC hands out on its own ("first free slot") collide when
 * two PCs allocate in the same sync window. Two of them are arbitrated by the host:
 *   pool 0..8  crop field f: the 76 farm tiles (tilling; the host's daily debris);
 *   pool 9     the 64-slot furniture registry (script op TryGiveTileObject, the wedding bed).
 * A guest keeps a small pool of entry indexes the host reserved for it (4 tiles of the field it
 * stands on, 2 registry slots), so tilling and furniture deliveries stay instant; the host never
 * hands a reserved entry to anyone else and skips them in its own allocations. A reservation ends
 * when the host sees the entry filled, when the guest gives it back, or after its lease.
 * field_objects records are not arbitrated: each room allocates from a room-hashed start, so two
 * PCs entering the same new room pick the same records and different rooms pick different ones. */
#define M_WALLOC  24        /* message type; keep clear of proto.h (1..14), locks.h (16..19), events.h (20..22) */
#define WA_MAX    12        /* indexes per message */
enum { WA_REQ = 1,          /* guest -> host: want = pool size wanted (0 = give everything back), idx = what it holds */
       WA_GRANT = 2 };      /* host -> guest: idx = the guest's whole pool now (renewed + new) */
enum { WP_FIELD0 = 0, WP_REGISTRY = 9, WP_COUNT = 10 };

#pragma pack(push, 1)
typedef struct {
    uint8_t type;           /* M_WALLOC */
    uint8_t op;             /* WA_* */
    uint8_t seq;            /* guest's request number, echoed in the grant */
    uint8_t pool;           /* WP_*: 0..8 crop field, 9 registry */
    uint8_t want;           /* WA_REQ: pool size wanted; 0 = release */
    uint8_t n;              /* entries in idx */
    uint8_t idx[WA_MAX];    /* tile index 0..75 / registry slot 4..63 */
} MsgWorldAlloc;            /* 18 bytes, reliable */
#pragma pack(pop)
typedef char world_alloc_size_check[(sizeof(MsgWorldAlloc) == 18) ? 1 : -1];

/* mp.c handle_msg: feed every message here first; returns 1 if it was an M_WALLOC (consumed). The
 * host passes the guest's peer index (1..3), a guest passes 0. */
int  world_on_message(int peer, const uint8_t *msg, int len);
/* Host: a guest disconnected or sent M_LOADED (call where locks_player_left is called). Frees its
 * reservations. */
void world_player_left(int peer);
/* Implemented in mp.c: queue a reliable, ordered message (guest: peer 0 = host). */
void mp_world_send(int peer, const void *msg, int len);

/* Implemented in mp.c (new): the host's own day changed during play (the clock passed 6:00
 * outside a bed: staying up, a scripted time skip, the clock sync). world.c calls it about half a
 * second after Day_OnAdvance returned, so the 6:00 calendar callbacks have run too. Expected:
 * like host_morning without the night bookkeeping: ss_rebaseline(), then send_full() to every
 * synced guest; do nothing while a night or a pending morning is in progress. */
void mp_host_day_advanced(void);
