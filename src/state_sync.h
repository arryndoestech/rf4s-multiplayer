/* Shared-world state replication: snapshot / delta / apply engine.
 *
 * Game-agnostic. The only game knowledge is the region table (state_regions.h): every
 * region is a run of bytes reached from the module image base, optionally through one or
 * two pointer hops. The engine compares each region with a per-peer snapshot, encodes the
 * changed runs, and applies received runs to live memory and to the snapshot, so nothing is
 * echoed back.
 *
 * Topology: the host is the single ordering point. A guest talks only to the host (peer 0
 * on the guest). The host keeps one snapshot per guest ("what this guest is known to
 * have"), so a change from guest A reaches guest B through the host's next collect for B,
 * and host-local changes go to everyone. Up to SS_MAX_PEERS guests.
 *
 * Contract with the transport: every non-empty message produced by a collect or a full
 * snapshot MUST be delivered, reliably and in order (the guest's "ack" counter relies on
 * it). All calls are made from the game thread.
 *
 * Wire format (little-endian, SS_WIRE_VERSION = 1):
 *   u8  version
 *   u8  kind          0 = delta, 1 = full snapshot, 2 = repair (host -> guest only: absolute values of the
 *                     ranges a desync check found different, see ssx_repair_for_peer; counted like a delta)
 *   u32 ack           guest->host: number of host messages the guest had applied when it
 *                     collected (lets the host detect crossing messages); host->guest: 0 in a
 *                     delta, in a full snapshot the host's message count for that guest
 *                     including the full (the guest's count restarts there)
 *   runs until the end of the message:
 *     u16    region index (into the table both sides were built with)
 *     varint logical offset inside the region
 *     varint length in bytes
 *     payload: delta SS_BITS: length mask bytes, then length value bytes
 *              delta SS_SUM: length bytes of per-element deltas (two's complement, width w)
 *              everything else (and every run of a full snapshot or a repair): length value bytes
 *
 * Multi-bit fields in an SS_BITS region (ss_region_t.fields: the game flags' REG_ numbers): a delta
 * run always covers every byte of a field it touches, and its value bytes hold all of the sender's
 * bits (mask = sender's live ^ snapshot), so a receiver reads the sender's old value (value ^ mask)
 * and new value of each field it carries and merges the field as one number by the field's rule,
 * never bit by bit into a value nobody wrote.
 */
#pragma once
#include <stdint.h>

#define SS_WIRE_VERSION 1
#define SS_MAX_PEERS    3
#define SS_HDR_BYTES    6

/* merge rules */
enum {
    SS_HOST_WINS = 0,  /* bytes; a guest change is accepted unless the host (or another guest)
                          changed the same byte since this guest last saw it. With width 2 or 4
                          the unit is the element (a number): it is taken or refused whole, so two
                          changes of one number never mix bytes (a carry from 0x00FF) */
    SS_BITS      = 1,  /* bit-level 3-way merge: only the bits the sender changed are applied;
                          host wins per bit on a conflict. Handles set AND clear. */
    SS_SUM       = 2,  /* counters: the sender's signed delta per element (width 1/2/4) is added */
    SS_MAX       = 3,  /* monotonic: element-wise unsigned max (width 1/2/4) */
    SS_MAX_LEX   = 4   /* one element = a multi-word u32 number, least significant word first
                          (e.g. minute, hour, day, season, year); the larger element wins whole */
};

/* rules of a multi-bit field inside an SS_BITS region (ss_field_t.rule) */
enum {
    SS_FIELD_VALUE = 0, /* one number taken or refused whole: the host takes a guest's value when the host's
                           current value is the guest's old one (nobody else changed it), else keeps its own;
                           a guest takes the host's value */
    SS_FIELD_MAX   = 1, /* the larger value wins on every PC (story progress) */
    SS_FIELD_SUM   = 2  /* a counter: the sender's new - old is added, clamped to 0 .. 2^width - 1 */
};
/* A field: game-flags layout (GameFlags_ReadField +0x1D74B0 / PackedFlags_ReadField_MSBFirst +0x241210):
 * bit n of the region is byte n >> 3, bit n & 7; the field's bit `bit` is its most significant bit,
 * bit + width - 1 its least significant. Fields are sorted, do not overlap and hold no own bit. */
typedef struct ss_field {
    uint16_t bit;
    uint8_t  width;      /* 2..32 */
    uint8_t  rule;       /* SS_FIELD_* */
} ss_field_t;

/* region flags */
#define SSF_HOST_ONLY 0x01  /* guests never send it and are forced back to the host's value */
#define SSF_CUSTOM    0x02  /* writes go through the write hook (if it returns 1) */
#define SSF_CLAMP0    0x04  /* SS_SUM: never below 0 in memory. A sum taken below 0 (two PCs spending
                                   at once) stays exact on the wire; every PC's memory shows 0 and keeps
                                   the deficit, which this PC's next additions pay first (ss_region_deficit) */
/* content checks on what a peer sends (DESIGN.md section 21.2): a run that would leave a refused value is
 * not taken for that record; the old bytes stay (and go back out as this PC's value) */
#define SSF_ITEMS     0x08  /* logical bytes = 28-byte Save_Item_t records (size a multiple of 28): a record
                                   holding something (count bits 11..15) needs an item id < SS_ITEM_IDS */
#define SSF_CSTR      0x10  /* a C string field: a value without a 0 byte in it is refused */
#define SS_ITEM_BYTES 28
#define SS_ITEM_IDS   0x454 /* Item_GetItemIdCount (RF4S.exe+0x48CA0) = 1108 */

/* A region: logical bytes = ptr_count blocks x count elements x size bytes.
 *   deref 0: block = image + base_rva
 *   deref 1: block = *(image + base_rva)                         (NULL = absent)
 *   deref 2: block = *( *(image + base_rva) + ptr_off + b * ptr_stride ), b < ptr_count
 *   element e of a block = block + offset + e * stride            (size bytes)
 * deref 0/1 need ptr_count 1. Elements must not overlap (stride >= size when count > 1). */
typedef struct ss_region {
    const char *name;
    uint32_t base_rva;
    uint8_t  deref;
    uint8_t  rule;
    uint8_t  width;      /* element width for SS_SUM / SS_MAX (1, 2, 4); 4 for SS_MAX_LEX; SS_HOST_WINS:
                            0/1 per byte, 2/4 per element (size a multiple of it) */
    uint8_t  flags;
    uint32_t ptr_off;
    uint32_t ptr_count;
    uint32_t ptr_stride;
    uint32_t offset;
    uint32_t size;
    uint32_t count;
    uint32_t stride;
    /* optional: bits that are this PC's own (never sent, never overwritten): in every logical byte k
     * with k % ign_period == ign_off, the bits in ign_mask (ign_mask 0 = none). With ign_pat set,
     * ign_off/ign_mask are not used: byte k's own bits are ign_pat[k % ign_period] (ign_period bytes). */
    uint16_t ign_period;
    uint16_t ign_off;
    uint8_t  ign_mask;
    const uint8_t *ign_pat;
    /* optional, SS_BITS with ptr_count 1 and count 1 only: the region's multi-bit fields (see ss_field_t) */
    const ss_field_t *fields;
    uint16_t nfields;
} ss_region_t;

typedef int (*ss_ready_fn)(void *ctx);  /* 1 = world loaded, region memory may be read */
/* return 1 if the hook performed the write; 0 = let the engine memcpy */
typedef int (*ss_write_fn)(void *ctx, int region, uint32_t logical_off, void *dst,
                           const void *src, uint32_t len);

typedef struct ss_stats {
    uint32_t msgs_out, msgs_in, bytes_out, bytes_in, runs_out, runs_in;
    uint32_t conflicts;   /* host: guest bytes/bits rejected because the host's value differed */
    uint32_t echoes;      /* host: crossing messages that forced an echo */
    uint32_t rebinds;     /* a block pointer changed */
    uint32_t restored;    /* guest: host-only bytes forced back */
    uint32_t rejected;    /* malformed messages */
    uint32_t kept;        /* guest: local changes (units / bits / fields) kept over a full snapshot */
    uint32_t deferred;    /* host: guest messages held for later (ssx_defer_from_peer) */
    uint32_t deferred_lost;  /* host: held messages dropped (a rejoin, a reset, the cap) */
    uint32_t refused;     /* records / strings of SSF_ITEMS / SSF_CSTR regions refused (an invalid item id, no terminator) */
} ss_stats;

typedef struct ss_ctx ss_ctx;

/* ---- context API (used by the tests; the global API below wraps one context) ---- */
ss_ctx *ssx_create(int is_host, uint8_t *image_base, const ss_region_t *table, int count,
                   ss_ready_fn ready, void *ready_ctx);
void ssx_destroy(ss_ctx *c);
void ssx_set_write_hook(ss_ctx *c, ss_write_fn fn, void *ctx);
void ssx_reset(ss_ctx *c);
void ssx_peer_join(ss_ctx *c, int peer);
void ssx_peer_leave(ss_ctx *c, int peer);
int  ssx_peer_needs_full(ss_ctx *c, int peer);
int  ssx_collect_for_peer(ss_ctx *c, int peer, uint8_t *out, int cap);
int  ssx_apply_from_peer(ss_ctx *c, int peer, const uint8_t *msg, int len);
int  ssx_full_snapshot_for_peer(ss_ctx *c, int peer, uint8_t *out, int cap);
int  ssx_full_size(ss_ctx *c);
int  ssx_need_full(ss_ctx *c);
void ssx_rebaseline(ss_ctx *c);
const ss_stats *ssx_stats(ss_ctx *c);
int  ssx_region_count(ss_ctx *c);
uint32_t ssx_region_bytes(ss_ctx *c, int region);  /* logical size */
void ssx_set_region_enabled(ss_ctx *c, int region, int on);
int  ssx_region_index(ss_ctx *c, const char *name);  /* -1 if unknown */
/* per-region traffic since creation: runs sent, runs applied, host conflicts (bytes/bits rejected) */
void ssx_region_traffic(ss_ctx *c, int region, uint32_t *runs_out, uint32_t *runs_in, uint32_t *conflicts);
/* SSF_CLAMP0: how far the element at logical byte off is below 0 here (memory shows 0); 0 = none */
uint32_t ssx_region_deficit(ss_ctx *c, int region, uint32_t off);
const char *ssx_region_name(ss_ctx *c, int region);
/* Guest: apply a full snapshot without losing this PC's changes that were not sent yet. Before the
 * full, the difference of every region from its baseline (what the next collect would send) is put
 * aside; after it, each changed unit is put back on top of the full where the host did not change it
 * since this PC's baseline (HW per unit, BITS per bit, fields by their rule), SUM deltas are added,
 * MAX / MAX_LEX keep the larger value. So the next collect sends them, and every decision the full
 * carries (a value the host changed) stands. Host-only, paused and disabled regions are left to the
 * plain full. Without a baseline (the join, after a reset) it is the plain full. 0 ok, <0 malformed. */
int  ssx_apply_full_keep_local(ss_ctx *c, const uint8_t *msg, int len);
/* Take the region's current memory as agreed without sending it (snapshot = live): a change made so
 * far is never sent and a following full replaces it (mp.c: the clock after a lone night). */
void ssx_region_agree(ss_ctx *c, int region);
/* Host: hold a message of a guest to apply later (mp.c: received during the host's own night, applied
 * just before the morning's rebaseline). Copies it; 0 ok, -1 dropped (cap reached or not a delta).
 * Dropped automatically when that guest leaves, joins again or the engine resets. */
int  ssx_defer_from_peer(ss_ctx *c, int peer, const uint8_t *msg, int len);
/* Host: apply every held message in arrival order (each against its guest's snapshot, as on arrival);
 * returns how many were applied. */
int  ssx_apply_deferred(ss_ctx *c);
int  ssx_deferred_count(ss_ctx *c);

/* ---- desync checks (desync.c; syncguard 2026-10-22) ----
 * What is compared is the agreed copy, never live memory: a guest's snapshot (what it and the host agreed
 * on) against the host's snapshot for that guest (what the host believes the guest has). With no message in
 * flight the two are byte-equal under every rule (own bits read 0 in both), whatever either PC changed
 * locally since its last collect; a difference is a divergence the engine cannot see by itself (a delta
 * dropped outside the engine, memory taken as agreed on one side only, a region re-enabled on one side).
 * Messages in flight are handled per region: the host records the number of the last message to each guest
 * that carried the region (or that will echo it after a crossing guest message), and compares a region only
 * when the guest's report says it had applied that message. Guest messages are ordered ahead of its report
 * on the reliable channel, so the host has applied them all when the report arrives (not while it holds
 * deferred ones). */
uint32_t ssx_snap_version(ss_ctx *c, int peer, int region);   /* changes whenever that snapshot changes */
/* FNV-1a 32 of logical bytes [off, off + len) of the snapshot of peer (a guest: 0), own bits masked, seeded */
uint32_t ssx_snap_hash(ss_ctx *c, int peer, int region, uint32_t off, uint32_t len, uint32_t seed);
const uint8_t *ssx_snap_bytes(ss_ctx *c, int peer, int region);   /* read only, lsize bytes; NULL if out of range */
uint32_t ssx_region_unit(ss_ctx *c, int region);   /* run alignment (bytes) */
int  ssx_region_paused(ss_ctx *c, int region);
int  ssx_region_disabled(ss_ctx *c, int region);
uint32_t ssx_msgs_applied(ss_ctx *c);              /* guest: host messages applied (its ack) */
/* 1 = region may be compared now. Guest (peer 0): synced (a baseline, no full needed), not disabled or
 * paused, every block present at the last gather. Host: that guest's snapshot is valid, the region is not
 * disabled or paused here, every block present, no held message of that guest, and every message that
 * carried the region to it is among the first guest_applied ones. */
int  ssx_region_comparable(ss_ctx *c, int peer, int region, uint32_t guest_applied);
/* Host: a repair message (kind 2) for peer: the host's live values of each range (region, logical offset,
 * length: triples in ranges[3 * k], unit-aligned), which also become that guest's snapshot. A guest applies
 * it as absolute values except where it has a change of its own not sent yet (live != its snapshot): those
 * units stay (SUM: its difference is added; BITS: its changed bits; fields: its value whole; MAX: the
 * larger) and go to the host with the next collect. Returns the length, 0 = nothing to send, -1 = error
 * or too big for cap (nothing changed then). */
int  ssx_repair_for_peer(ss_ctx *c, int peer, const uint32_t *ranges, int nranges, uint8_t *out, int cap);
/* Test aid (RF4MP_DESYNC_TEST, the offline tests): flip bits of logical byte off in memory AND in every
 * snapshot of this PC, so the engine never sees a change: a silent divergence. Own bits are left alone.
 * Returns 1 if a byte was changed. */
int  ssx_debug_poke(ss_ctx *c, int region, uint32_t off, uint8_t xor_mask);

/* ---- global API (one engine per process) ---- */
/* table NULL = the built-in g_state_regions catalogue */
int  ss_init(int is_host, uint8_t *image_base, const ss_region_t *table, int count,
             ss_ready_fn ready, void *ready_ctx);
void ss_shutdown(void);
void ss_set_write_hook(ss_write_fn fn, void *ctx);
/* forget every snapshot (world unloaded / reloaded): the guest then needs a full snapshot,
 * the host must send each guest a full snapshot before deltas resume for it */
void ss_reset(void);
void ss_peer_join(int peer);      /* host: a guest joined (send it a full snapshot next) */
void ss_peer_leave(int peer);
int  ss_peer_needs_full(int peer);
/* guest: changes for the host. host: same as ss_collect_for_peer(0, ...).
 * Returns the message length, 0 = nothing to send, -1 = error. */
int  ss_collect(uint8_t *out, int cap);
int  ss_collect_for_peer(int peer, uint8_t *out, int cap);
/* guest: apply a host message (delta or full). host: apply a message from guest 0;
 * use ss_apply_from_peer for other guests. */
void ss_apply(const uint8_t *msg, int len, int from_host);
int  ss_apply_from_peer(int peer, const uint8_t *msg, int len);  /* 0 ok, <0 malformed */
/* host: every present region, absolute; resets that guest's snapshot. Returns length or
 * -needed when cap is too small (see ss_full_size). */
int  ss_full_snapshot(uint8_t *out, int cap);                      /* for peer 0 */
int  ss_full_snapshot_for_peer(int peer, uint8_t *out, int cap);
int  ss_apply_full(const uint8_t *msg, int len);                   /* guest */
int  ss_apply_full_keep_local(const uint8_t *msg, int len);        /* guest, see ssx_apply_full_keep_local */
void ss_region_agree(int region);
int  ss_defer_from_peer(int peer, const uint8_t *msg, int len);    /* host */
int  ss_apply_deferred(void);                                       /* host */
int  ss_deferred_count(void);
int  ss_full_size(void);
int  ss_need_full(void);          /* guest: dropped data or a block re-bound; ask for a full */
/* take the current memory as agreed without sending anything (host: before the full
 * snapshot that follows the day change) */
void ss_rebaseline(void);
const ss_stats *ss_get_stats(void);
/* runtime options: stop / resume syncing a region (the host then sends a full snapshot) */
void ss_set_region_enabled(int region, int on);
/* paused: not sent, not restored, not applied (a guest keeps the host's values as its baseline and
 * restores them when the pause ends); used for scene weather (mp.c) */
void ss_set_region_paused(int region, int on);
void ssx_set_region_paused(ss_ctx *c, int region, int on);
int  ss_region_index(const char *name);
int  ss_region_count(void);
const char *ss_region_name(int region);
void ss_region_traffic(int region, uint32_t *runs_out, uint32_t *runs_in, uint32_t *conflicts);
uint32_t ss_region_deficit(int region, uint32_t off);
ss_ctx *ss_context(void);         /* the global engine (desync.c uses the context API on it); NULL before ss_init */
