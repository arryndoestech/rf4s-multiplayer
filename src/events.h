/* events.c: one PC at a time per story / one-shot event (see DESIGN.md).
 *
 * Every scene the script VM starts goes through one of two funnels in RF4S.exe:
 *   - a "kick-off" call NpcAi_StepScriptActionStateMachine(vm, 0) right after the caller set
 *     vm->state = 4 (9 call sites), or
 *   - NpcAi_StartEventScriptAtPc(ctx, bank_slot, pc, step_now = 0): the scene is started but its
 *     first step runs in the next NpcAi_PerFrameTick (handled by wrapping all 28 call sites).
 * At that moment no statement of the scene has run yet. events.c names the scene
 * (bank slot kind, bank index, pc), classifies it, and for a gated scene makes sure this PC holds
 * the event token from the host (the arbiter, like locks.c):
 *   - token held (or granted at once on the host): the scene runs;
 *   - guest, answer pending: the scene is parked (vm state 2 with a long wait) until the reply;
 *   - refused: the scene ends before its first statement (vm replay flag -> the VM runs END),
 *     and a toast says who has the event. Map-entry setup scenes (map bank types 6 / 15) are
 *     restarted later through game event 14 once the token is free and this PC is still on the map.
 *     A one-shot trigger is never thrown away (DESIGN.md section 13, "One-shot triggers"): a game event
 *     (18 story prompt, 26 area cleared, 27 defeat, 28 warp arrival) whose scene was refused is kept and
 *     queued again once this PC holds the token; a scene whose trigger used something up (a hand-in, a
 *     gift, the ring) waits parked until the token is free.
 * Tokens: one global STORY token (story banks 211..224, the engagement-ring reaction), one per
 * town-event / quest bank (48..210), one per gated map-bank scene. The host frees a token when its
 * holder's scene has been over for RELEASE_DELAY frames, and every token of a player who leaves.
 * A running town event (REG_SUBEV_NOW, from op 536 to op 549) belongs to the player that started it:
 * the host refuses the others' scenes of that bank until it ends, its owner leaves or gives it up.
 * All entry points run on the game thread (mp.c's tick hook / the game's own tick). */
#pragma once
#include <stdint.h>

/* Message types. Clear of proto.h (1..10) and locks.h (16..19). Move them into proto.h if you like. */
enum { M_EVENT = 20, M_EVENTREPLY, M_EVENTNOTE };

/* MsgEvent.op. Festival lobby (DESIGN.md section 13, "Festival contests together"): key = EVK_FESTIVAL;
 * FES_JOIN: this player's Volkanon scene reached op 559, id = room | festival (REG_FESTA) << 16;
 * FES_LEAVE: it went away before the start; FES_DONE: its contest is over (or a start came too late). */
enum { EV_RELEASE = 0, EV_ACQUIRE = 1, EV_FES_JOIN = 2, EV_FES_LEAVE = 3, EV_FES_DONE = 4,
       EV_ACQUIRE_ONESHOT = 5,   /* ACQUIRE for a scene whose trigger already used something up (a hand-in, a
                                    gift, the ring): only a running scene refuses it, not the town-event owner */
       EV_CHAIN_RELEASE = 6,     /* the town-event owner gives its event up (panel); key = EVK_SUBEV(bank) */
       EV_PAYONCE = 7 };         /* may this PC's copy of an every-PC scene run op `id & 0xFFFF` (640 / 642)?
                                    key = scene id, id = seq << 16 | op; answered with EVN_PAYONCE */
/* MsgEventNote.op. Festival lobby notes go to every other player (key = EVK_FESTIVAL):
 * FES_LOBBY: player = the first joiner, id = joined mask | waited-for mask << 4 | room << 8 | seconds left << 24;
 * FES_GO: id = the mask of players whose contest starts now; FES_REFUSED: player = a contestant, id = the
 * refused player (the contest already runs). */
enum { EVN_FREE = 0, EVN_BUSY = 1, EVN_FES_LOBBY = 2, EVN_FES_GO = 3, EVN_FES_REFUSED = 4,
       EVN_CHAIN = 5,     /* the running town event's owner: player (0xFF none), key = EVK_SUBEV(bank), bank 0 = none */
       EVN_PAYONCE = 6 }; /* the answer to EV_PAYONCE: player = 1 run it / 0 skip it, key and id echoed */
/* MsgEventReply.holder | EV_HOLDER_CHAIN: refused because the scene is a step of that player's town event */
#define EV_HOLDER_CHAIN 0x80

/* Token keys (MsgEvent.key). A per-scene key is the scene id itself: kind << 28 | bank << 16 | pc,
 * kind 0 global bank, 1 primary bank, 2 map (tail) bank. */
#define EVK_STORY         0x70000000u
#define EVK_FESTIVAL      0x71000000u   /* a scene that starts a festival contest (op 559) */
#define EVK_SUBEV(bank)   (0x60000000u | (uint32_t)(bank))
#define EV_SCENE_ID(kind, bank, pc) (((uint32_t)(kind) << 28) | (((uint32_t)(bank) & 0xFFF) << 16) | ((uint32_t)(pc) & 0xFFFF))

#pragma pack(push, 1)
/* guest -> host, reliable. RELEASE gets no reply. id = the scene that asked (for the log / notes). */
typedef struct { uint8_t type; uint8_t seq; uint8_t op; uint32_t key; uint32_t id; } MsgEvent;
/* host -> guest, reliable: the answer to one acquire (seq echoes MsgEvent.seq). holder = the player
 * index (0 host, 1..3 guests) that has the token when granted = 0. */
typedef struct { uint8_t type; uint8_t seq; uint8_t granted; uint8_t holder; uint32_t key; } MsgEventReply;
/* host -> every other player, reliable: player `player` has been in event `key` for a while (BUSY)
 * or left it (FREE). Shown as a toast; never needed for correctness. */
typedef struct { uint8_t type; uint8_t op; uint8_t player; uint32_t key; uint32_t id; } MsgEventNote;
#pragma pack(pop)

void events_install(void);      /* once, from mp_init (any mode but off); logs what it could not hook */
void events_tick(void);         /* every frame from the tick hook, after pump_network (also mode=local) */
/* Feed M_EVENT / M_EVENTREPLY / M_EVENTNOTE here. Returns 1 if it was one of them. */
int  events_on_message(int peer, const uint8_t *msg, int len);
void events_player_left(int peer);  /* host: peer disconnected or went back to the title (frees its tokens) */
void events_reset(void);            /* this PC's world unloaded, or the session ended (guest: host left) */

/* For the overlay: "Player 2 is in an event" while another player holds a token for long enough
 * to be noted; returns 0 (and buf = "") when nobody is. */
int  events_busy_text(char *buf, int n);
int  events_busy_mask(void);
int  events_save_allowed(void);   /* host: 0 = a guest is in an event, the save menu is refused (with a toast) */   /* bit p: player p is in a gated event (story, town event, map scene) */

/* For the overlay: the running town event's owner. Returns 2 when it is this player's (the panel then
 * offers events_chain_release), 1 for another player's, 0 (buf = "") when no town event is owned. */
int  events_chain_line(char *buf, int n);
void events_chain_release(void);    /* this player gives its town event up: the others may play its steps */

/* sleep.c: the scene running on vm started as a type 2 scene of the global bank or a map bank (the beds,
 * the inn's bed): a bed the player chose, which the player may leave again while it waits for the others */
int  events_bed_scene(const void *vm);

/* monsters.c (barrierkeep): the scene running on this PC now (any bank) can spawn event actors (its reachable
 * code has op 153..155 SpawnEventActor: a boss intro, a trap chest's ambush, a walk-in fight). Its PC keeps the
 * place while it runs, so the monsters it spawns are this PC's to stream (a pause handoff in the middle left the
 * later spawns on this PC only). 0 when no scene runs or its bank slot is gone. */
int  events_scene_spawns(void);

/* chat.c: this PC's player is held in the festival lobby (a Volkanon scene waiting at op 559) */
int  events_lobby_waiting(void);

/* mp.c: the room player i is in (-1 when unknown); the host's festival lobby counts who is on its map */
int  mp_player_room(int i);

/* Provided elsewhere (hud). If nothing defines it, events.c falls back to the game's instant
 * message (Toast_SpawnInstantMessage) through a linker alternate name. */
void hud_toast(const char *utf8);

/* Provided by mp.c (already there for locks.c): queue a reliable, ordered message. */
void mp_lock_send(int peer, const void *msg, int len);
