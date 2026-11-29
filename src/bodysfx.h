/* bodysfx.c: the other players' body sounds and fishing lure on this PC (DESIGN.md section 7, "Body sounds"
 * and "Fishing lure").
 *
 * Sounds. A puppet (puppet.c) plays no clip sound: the game plays the player's footsteps, voice, swings, dash,
 * tool, throw, eating and fishing sounds from the player's own state code, which a puppet does not run. The
 * sender notes what this PC's player plays (hooked call sites, below) and sends the newest ones with its
 * player state (M_PLAYER, after the MsgPlayer: BodySfxBlock). The receiver plays each one once with the
 * game's Sfx_PlayAtWorldPos (distance falloff and pan to this PC's player, as for any villager or monster
 * sound) when that player's puppet reaches the moment it was played (the same clock as the spell replay).
 *
 * Lure. The sender's fishing lure (Fishing_SpawnLureActor: a sprite actor, char 584..588 by rod, kept at
 * player inner +0x760) goes with the same block while it is in the water: position, bob timer, nibble. The
 * receiver shows a visual-only copy next to the puppet: the game's lure sprite with the game's bob and ripple,
 * no hit volume, not registered with this PC's fishing manager (its fish never chase it).
 *
 * Old builds ignore the extra bytes (the M_PLAYER handler takes len >= sizeof(MsgPlayer)), and send none. */
#pragma once
#include <stdint.h>

#define BSX_VER         1
#define BSX_SND_MAX     8       /* sounds per message: the newest, played in the last BSX_KEEP_TICKS */
#define BSX_KEEP_TICKS  30      /* sender: a sound rides in every message for this many ticks (redundancy) */
#define BSX_AT_BODY     ((int16_t)-32768)   /* BsxSound.x: at the sender's body (the puppet here), not at x/y */

/* BodySfxBlock.lure */
#define BSXL_OUT        0x01    /* a lure is in the water */
#define BSXL_NIBBLE     0x02    /* lure +578: a fish is nibbling (faster bob) */

#pragma pack(push, 1)
typedef struct {
    uint16_t id;            /* the sound id's low 16 bits (every playable sound is 0x0100xxxx) */
    uint16_t pseq;          /* PuppetState.seq of the sender's last capture before the sound: when the puppet plays it */
    int16_t  x, y;          /* where, in whole map units; x = BSX_AT_BODY: at the puppet */
} BsxSound;                 /* 8 bytes */
typedef struct {
    uint8_t  ver;           /* BSX_VER */
    uint8_t  snd_seq;       /* number of the newest sound (+1 per sound, mod 256); snd[i] has number snd_seq - i */
    uint8_t  snd_n;         /* sounds that follow (0..BSX_SND_MAX) */
    uint8_t  lure;          /* BSXL_* */
    uint16_t lure_char;     /* lure actor +0x08: 584 + rod tier */
    uint16_t lure_timer;    /* lure +576: the bob timer */
    int32_t  lure_x, lure_y;/* lure +0x58 / +0x5C, Q12 */
    BsxSound snd[BSX_SND_MAX];
} BodySfxBlock;             /* 16 + 8 * snd_n bytes on the wire */
#pragma pack(pop)
#define BSX_HDR         16
#define BSX_LEN(n)      (BSX_HDR + 8 * (n))
typedef char bsx_size_check[(sizeof(BsxSound) == 8 && sizeof(BodySfxBlock) == BSX_LEN(BSX_SND_MAX)) ? 1 : -1];

/* Once, after puppet_install() / companions_install(): checks code bytes, hooks the sound call sites. 0 = off. */
int  bodysfx_install(void);
/* Sender, right after puppet_capture() for M_PLAYER: fills *out; returns the bytes to append (0 = nothing:
 * no lure and no sound in the last BSX_KEEP_TICKS ticks). */
int  bodysfx_capture(BodySfxBlock *out);
/* Receiver: every M_PLAYER of puppet slot `peer` (1..3) whose state was taken (puppet_update), with what followed
 * the MsgPlayer (NULL / 0 = nothing: no lure, no new sound). `seq` = that message's PuppetState.seq. */
void bodysfx_receive(int peer, uint16_t seq, const void *block, int len);
/* Every frame on the game thread, after puppet_tick() (also in mode=local). */
void bodysfx_tick(void);
/* Wherever puppet_world_unloading() is called: forget everything, touch nothing. */
void bodysfx_world_unloading(void);
/* companions.c's op 45 entry: a sound of an actor's attack timeline (only this PC's player is kept). */
void bodysfx_note_timeline(const void *actor, uint32_t id);
/* mode=local: this PC's own block goes to puppet 1 (the echo, x shifted by dx_q12). Call after puppet_local_echo. */
void bodysfx_local_echo(int on, int32_t dx_q12);
