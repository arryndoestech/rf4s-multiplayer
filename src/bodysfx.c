/* bodysfx.c: the other players' body sounds and fishing lure (bodysfx.h, DESIGN.md section 7 "Body sounds" and
 * "Fishing lure").
 *
 * Sender. The player's own state code plays its sounds with Sfx_PlayById (non-positional: the player hears
 * itself at full volume) or Sfx_PlayAtWorldPos. The call sites below are redirected (hook_call); each hook notes
 * the sound for this PC's player, then plays it as before:
 *   - k_bodySites: Sfx_PlayById in Player_* code (footsteps in Player_FireImpactEvent, dash, tool draw / put
 *     away, lift / set down, eating, tool charge, brushing, throws, the trip) and the one Sfx_PlayById of
 *     Player_PlayVoiceLine_VariantRemapped (+0x16C6B0, a tail jump at +0x16C74F): every voice line of a player
 *     actor (char 0, status bit 1) after its Lest/Frey remap. Only g_playerActor[0] runs player code here (a
 *     puppet's task hooks are inert, puppet.c), so these are this player's;
 *   - k_lureSites: the fishing's Sfx_PlayById (bite, reel, miss, the splash of Fishing_PlayCaughtFlashEffect):
 *     played at the position the flash was given (flash_hook) or at this player's lure;
 *   - k_posSites: Sfx_PlayAtWorldPos of the tools and throws at the position given (a struck tile);
 *   - k_mineSites: Sfx_PlayAtWorldPos of shared actor code, kept only when it plays at this player's spot;
 *   - companions.c's op 45 entry (attack timelines: swings, weapon and tool cues) calls bodysfx_note_timeline.
 * Nothing is noted while this PC runs a scene (mp_local_scene(0)) or outside a world. The newest BSX_SND_MAX
 * sounds of the last BSX_KEEP_TICKS ticks go with every M_PLAYER (a lost message loses nothing), each with
 * the PuppetState seq of the capture before it was played.
 *
 * Receiver. New sounds (by number) are queued and played once with Sfx_PlayAtWorldPos when the player's
 * puppet reaches their seq (puppet_fx_clock, as the spell replay), at the puppet or at the sent spot, at most
 * BSX_PLAYS_PER_TICK a tick. A splash of the fishing (16777395 / 16786052) also gets the flash the game draws
 * with it (action 30 / 118, Fishing_PlayCaughtFlashEffect). Option "Hear the other players" (this PC) mutes it.
 *
 * Lure. The player inner +0x760 holds the lure actor while it is in the water (Fishing_SpawnLureActor +0x181E40:
 * Actor_AllocTask, char 584 + rod tier, control 0x21B, sprite file 2364 mode 2, tick
 * Fishing_TickBobberSineAndNibbleAnim +0x182DE0: +576 timer, +578 nibble, height +0x50 = 2 sin units).
 * The receiver keeps the lure states of the last BSX_RING player states and shows the newest one the puppet
 * has reached: a copy made the way the game makes the lure, minus the hit volume (no AttackInfo), the kill
 * aggregate and the fishing manager's lure slot (so this PC's fish never chase it), as a child of the puppet's
 * task (it dies with the body). Its tick is the game's bob (timer kept within 8 of the sender's) and nibble
 * ripples (action 31 / 119); its post-tick only syncs the node. */
#include <windows.h>
#include <string.h>
#include <math.h>
#include "rf4s.h"
#include "patch.h"
#include "puppet.h"
#include "options.h"
#include "bodysfx.h"

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

/* ---------------------------------------------------------------- RF4S.exe */
#define BSX_RVA_Sfx_PlayById            0x19B6F0  /* (id, voice) -> voice: non-positional */
#define BSX_RVA_Sfx_PlayAtWorldPos      0xA4770   /* (id, x_q12, y_q12, volume): falloff past 320 units, silent past 447, pan */
#define BSX_RVA_Fishing_PlayCaughtFlash 0x1837F0  /* (x_q12, y_q12, float scale): Sfx_PlayById(16777395 / 16786052), action 30 / 118 */
#define BSX_RVA_Map_IsNonWaterTileAt    0x1839C0  /* (x units, y units) -> bool: the big splash / ripple */
#define BSX_RVA_Action_TriggerAttacker  0xB55B0   /* (parent task, action id, payload[112]) */
#define BSX_RVA_Actor_AllocTask         0x9EBD0   /* (parent task, 64) -> task; work +0xB0 = actor */
#define BSX_RVA_Resource_AttachToTask   0x9F100   /* (actor, file, mode) */
#define BSX_RVA_BobberTick              0x182DE0  /* Fishing_TickBobberSineAndNibbleAnim: the lure's task tick */
#define BSX_RVA_g_gameMainTask          0xE12878  /* Task_t* */
#define BSX_RVA_g_playerActor           0xE15078  /* Actor_t*[3] */
#define BSX_RVA_g_currentMapTask        0xE15188
#define BSX_RVA_g_globalGameStateFlags  0xE94F6C

#define T_FLAGS        0x20       /* Task_t: 0x100 kill */
#define T_TICK         0x38
#define T_POST_TICK    0x40
#define T_DESTROY      0x50
#define T_WORK         0xB0
#define TF_KILL        0x100u
#define A_TASK         0x000
#define A_CHAR         0x008      /* u32 */
#define A_STATUS       0x010
#define A_NODE         0x018
#define A_SPRITE       0x028      /* MCSprite_t* (+920 draw mode; the lure sets 4) */
#define A_Z            0x050      /* height_off_z, Q12 (the bob) */
#define A_X            0x058
#define A_Y            0x05C
#define A_RADIUS       0x0B0      /* +176: the lure sets 2048 */
#define A_INNER        0x1A8
#define A_CONTROL      0x238      /* +568 */
#define A_MISC         0x23C      /* 0x4 culled this frame */
#define I_LURE         0x760      /* player inner +1888: the lure in the water (Player_TickFishingCast_WaitRecoveryThenSpawnLure) */
#define L_TIMER        576        /* u16 bob timer */
#define L_NIBBLE       578        /* u8: a fish nibbles */
#define N_FLAGS        0x008      /* node bit 0 = hidden */
#define GSF_ARRIVING_  0x800000u
#define GSF_NOT_GAME   0x401000u

#define LURE_CHAR_MIN  584
#define LURE_CHAR_MAX  588
#define LURE_FILE      2364
#define LURE_CONTROL   0x21Bu
#define LURE_STATUS    256u
#define LURE_RADIUS    2048
#define LURE_DRAWMODE  4

#define SFX_SPLASH     16777395u  /* STRM_FISH_SPLASH: Fishing_PlayCaughtFlashEffect, shallow (action 30) */
#define SFX_SPLASH_BIG 16786052u  /* the deep-water splash (action 118) */

#define BSX_PLAYS_PER_TICK 4      /* receiver: sounds started per tick, all players together */
#define BSX_LATE        20        /* receiver: a sound this many sender ticks past its moment is dropped */
#define BSX_WAIT_MAX    120       /* receiver: a sound still waiting for its moment after this many ticks is dropped */
#define BSX_QUEUE       24
#define BSX_RING        32        /* receiver: lure states kept per player (one per M_PLAYER) */

typedef void   *(__fastcall *ByIdFn)(uint32_t id, void *voice);
typedef void   *(__fastcall *AtPosFn)(uint32_t id, int32_t x, int32_t y, float vol);
typedef int64_t (__fastcall *FlashFn)(int32_t x, int32_t y, float scale);
typedef char    (__fastcall *TileFn)(int32_t x, int32_t y);
typedef int64_t (__fastcall *TriggerFn)(void *task, uint16_t id, void *payload);
typedef void   *(__fastcall *AllocFn)(void *parent, int prio);
typedef void    (__fastcall *AttachFn)(void *actor, int file, int mode);
typedef void    (__fastcall *DestroyFn)(void *actor, void *arg);

static const struct { uint32_t rva; uint8_t n; uint8_t b[12]; const char *name; } s_sig[] = {
    { BSX_RVA_Sfx_PlayById,            10, {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x30}, "Sfx_PlayById" },
    { BSX_RVA_Sfx_PlayAtWorldPos,      10, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Sfx_PlayAtWorldPos" },
    { BSX_RVA_Fishing_PlayCaughtFlash, 12, {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57,0x48}, "Fishing_PlayCaughtFlashEffect" },
};
/* the lure copy and the splash flashes; a mismatch only turns those off */
static const struct { uint32_t rva; uint8_t n; uint8_t b[12]; const char *name; } s_sigLure[] = {
    { BSX_RVA_Map_IsNonWaterTileAt,    10, {0x48,0x8B,0x05,0xC1,0x17,0xC9,0x00,0x44,0x8B,0xCA}, "Map_IsNonWaterTileAt" },
    { BSX_RVA_Action_TriggerAttacker,  10, {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x20}, "Action_TriggerAttacker" },
    { BSX_RVA_Actor_AllocTask,         12, {0x40,0x53,0x48,0x83,0xEC,0x20,0x84,0xD2,0x0F,0xB6,0xC2,0x41}, "Actor_AllocTask" },
    { BSX_RVA_Resource_AttachToTask,   12, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48}, "Resource_AttachToTask" },
    { BSX_RVA_BobberTick,              12, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48}, "Fishing_TickBobberSineAndNibbleAnim" },
};

/* E8 / E9 Sfx_PlayById in the player's own state code: at this player's body */
static const uint32_t k_bodySites[] = {
    0x171912,   /* Player_FireImpactEvent: footsteps, jumps, landings (by ground and gait) */
    0x171D57,   /* Player_TickDash: SE_DASH */
    0x171FED,   /* Player_OnNewToolEquippedPlayDrawAnim: SE_TAKE */
    0x173164,   /* Player_OnToolUnequippedPlaySheathAnim: SE_PUT */
    0x17214A,   /* Player_PickUpOrCarry: SE_HOLD / SE_SET */
    0x172A65,   /* Player_TickThrowAction_BranchOnHeldFlagsAndScene: SE_SET */
    0x1733E8, 0x173411, 0x17343A,   /* Player_TickConsumeHeldItemAndApplyEffect: SE_EAT */
    0x16EDAF, 0x16EE86,             /* Player_ProcessInput: SE_EAT */
    0x16CBFC,   /* Player_TickChargedToolAreaTask: 0x10000D0, the tool charge */
    0x173F39,   /* Player_TickActionBranchHoldOrCancelOnFlagBit17: 0x10000D0 */
    0x174101,   /* Player_TickActionAdvanceStateAndBindReleaseAnim: 0x10000D0 */
    0x174E96, 0x174EAA,             /* Player_TickBrushOrShearPet: STRM_SCISSOR / STRM_BRUSH */
    0x178893,   /* Player_TickThrowReleaseOnFrame28: 0x100229A */
    0x178B4C,   /* Player_TickSpinThrowChargeAndRelease: 0x10022A2 */
    0x178E18, 0x178FA3,             /* Player_TickCarryLiftThrow: 0x100229A, SE_HIT (the slam) */
    0x1719A0,   /* Player_TickTripFallAndRecover: 0x1002290 */
    0x176C7D, 0x176CEF, 0x176D5F,   /* QuickSlot_BeginSpellWindup: 0x100228A */
    0x16C74F,   /* Player_PlayVoiceLine_VariantRemapped (E9): every player voice line, after the Lest/Frey remap */
};
/* E8 Sfx_PlayById of the fishing: at the flash's position (flash_hook) or at this player's lure */
static const uint32_t k_lureSites[] = {
    0x1822ED, 0x1824B1,   /* FishActor_OnAttackHitDuringSwim: STRM_FISH_BEND (bite), 0x1002275 */
    0x182F91, 0x182FA3,   /* Fishing_TryReelOrCheckCatchState: STRM_FISH_MISS, 0x10022A9 */
    0x18385C,             /* Fishing_PlayCaughtFlashEffect: the splash */
};
/* E8 / E9 Sfx_PlayAtWorldPos of the tools and throws: at the position given */
static const uint32_t k_posSites[] = {
    0xB5C1A, 0xB5C39,     /* ToolHit_PlayKindSfx (E9): g_toolKindSfxIdTable at the struck tile, SE_SKILL_SPLASH */
    0x18A027,             /* Tool_TillGroundAndSpawnSoilTile88: 0x10000D1 */
    0x18A523,             /* Crop_ApplyFertilizerToTile: 0x10000CF */
    0x18C44A,             /* FarmTile_HoeSmashBumpSoilStatsAndDebrisVfx: 0x1002297 */
    0x18BDFD,             /* TileObject_ApplyToolHit: SE_HOLD */
    0x172D86,             /* Player_TickThrowItem: SE_THROW */
    0x17963A,             /* Player_TickThrowingItemLifted: 0x1002290 */
    0x176E83,             /* QuickSlot_BeginSpellWindup */
};
/* E8 Sfx_PlayAtWorldPos of shared actor code: only when it plays at this player's spot */
static const uint32_t k_mineSites[] = {
    0x160B04,             /* Actor_TickReleaseHeldItem_ThrowApplyThenAdvance: SE_THROW */
    0x161B6F,             /* Actor_BeginSkillEffectAnim */
};
/* E8 Fishing_PlayCaughtFlashEffect: its (x, y) is where its splash plays */
static const uint32_t k_flashSites[] = {
    0x182023,   /* Fishing_SpawnLureActor: the lure lands */
    0x182303,   /* FishActor_OnAttackHitDuringSwim: a bite */
    0x182A7E,   /* FishActor_Tick (state 5) */
    0x182ED8,   /* Fishing_TickBobberSineAndNibbleAnim: every 8 ticks of a nibble */
    0x183031,   /* Fishing_TryReelOrCheckCatchState */
};
#define NSITES(a) ((int)(sizeof (a) / sizeof (a)[0]))

/* ---------------------------------------------------------------- state */
typedef struct { BsxSound s; uint32_t tick; } Noted;
typedef struct { BsxSound s; uint32_t at; } Queued;
typedef struct { uint16_t seq; uint8_t used, lure; uint16_t ch, timer; int32_t x, y; } LureState;
typedef struct {
    int       init;               /* sound numbering taken over */
    uint8_t   sndSeq;             /* BodySfxBlock.snd_seq last queued */
    int       qn;
    Queued    q[BSX_QUEUE];       /* oldest first */
    LureState ring[BSX_RING];
    int       rhead, haveNewest;
    uint16_t  newest;             /* seq of the newest state received */
    uint8_t  *lure;               /* the copy, or NULL */
    uint16_t  lureChar, ltimer, ltarget;
    uint8_t   lflags;
    int32_t   lx, ly;
    uint16_t  failChar;           /* a copy of this char could not be made: not tried again */
} Peer;

static int       s_ok, s_okLure, s_capN;
static uint32_t  s_tick;
static Noted     s_note[BSX_SND_MAX];   /* sender: newest first */
static int       s_noteN;
static uint8_t   s_noteSeq;
static int       s_atSet;               /* flash_hook: the position the splash plays at */
static int32_t   s_atX, s_atY;
static Peer      s_peer[PUPPET_MAX_PEERS + 1];
static int32_t   s_echoDx;
static DestroyFn s_destroyOrig;
static int       s_logTx, s_logRx, s_logLure;
#define BSX_LOGS 8

static uint8_t *player(void) { return (uint8_t *)((void **)RF4(BSX_RVA_g_playerActor))[0]; }
static int world_ok(void)
{
    return player() && RF4V(void *, BSX_RVA_g_currentMapTask)
        && !(RF4V(uint32_t, BSX_RVA_g_globalGameStateFlags) & (GSF_ARRIVING_ | GSF_NOT_GAME));
}
static int16_t units(int32_t q12)
{
    int32_t u = q12 >> 12;
    return (int16_t)(u < -32767 ? -32767 : u > 32767 ? 32767 : u);
}
static int seq_newer(uint16_t a, uint16_t b) { return (int16_t)(a - b) > 0; }

/* ---------------------------------------------------------------- sender */
static void note(uint32_t id, int32_t x, int32_t y, int atBody)
{
    BsxSound s;
    if (!s_ok || (id >> 16) != 0x0100u || !world_ok() || mp_local_scene(0)) return;
    s.id = (uint16_t)id;
    s.pseq = puppet_capture_seq();   /* the state captured before this tick chain: the sound's moment */
    if (atBody) { s.x = BSX_AT_BODY; s.y = 0; }
    else { s.x = units(x); s.y = units(y); }
    memmove(&s_note[1], &s_note[0], sizeof(Noted) * (BSX_SND_MAX - 1));
    s_note[0].s = s;
    s_note[0].tick = s_tick;
    s_noteSeq++;
    if (s_noteN < BSX_SND_MAX) s_noteN++;
    if (s_logTx < BSX_LOGS) { s_logTx++; mp_log("bodysfx: my sound 0x%X goes out with my state (%s)", id, atBody ? "at me" : "at a spot"); }
}

/* this player's lure in the water, or NULL */
static uint8_t *my_lure(void)
{
    uint8_t *me = player(), *in, *l, *t;
    uint32_t c;
    if (!me || !(in = AT(uint8_t *, me, A_INNER)) || !(l = AT(uint8_t *, in, I_LURE))) return NULL;
    t = AT(uint8_t *, l, A_TASK);
    if (!t || (AT(uint32_t, t, T_FLAGS) & TF_KILL) || AT(void *, t, T_TICK) != RF4(BSX_RVA_BobberTick)) return NULL;
    c = AT(uint32_t, l, A_CHAR);
    return c >= LURE_CHAR_MIN && c <= LURE_CHAR_MAX ? l : NULL;
}

static int at_me(int32_t x, int32_t y)
{
    uint8_t *me = player();
    return me && AT(int32_t, me, A_X) == x && AT(int32_t, me, A_Y) == y;
}

static void *__fastcall body_hook(uint32_t id, void *voice)
{
    __try { note(id, 0, 0, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((ByIdFn)RF4(BSX_RVA_Sfx_PlayById))(id, voice);
}

static void *__fastcall lure_hook(uint32_t id, void *voice)
{
    __try {
        uint8_t *l;
        if (s_atSet) note(id, s_atX, s_atY, 0);
        else if ((l = my_lure()) != NULL) note(id, AT(int32_t, l, A_X), AT(int32_t, l, A_Y), 0);
        else note(id, 0, 0, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((ByIdFn)RF4(BSX_RVA_Sfx_PlayById))(id, voice);
}

static void *__fastcall pos_hook(uint32_t id, int32_t x, int32_t y, float vol)
{
    __try { note(id, x, y, at_me(x, y)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((AtPosFn)RF4(BSX_RVA_Sfx_PlayAtWorldPos))(id, x, y, vol);
}

static void *__fastcall mine_hook(uint32_t id, int32_t x, int32_t y, float vol)
{
    __try { if (at_me(x, y)) note(id, x, y, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return ((AtPosFn)RF4(BSX_RVA_Sfx_PlayAtWorldPos))(id, x, y, vol);
}

static int64_t __fastcall flash_hook(int32_t x, int32_t y, float scale)
{
    int was = s_atSet;
    int32_t wx = s_atX, wy = s_atY;
    int64_t r;
    s_atSet = 1; s_atX = x; s_atY = y;
    r = ((FlashFn)RF4(BSX_RVA_Fishing_PlayCaughtFlash))(x, y, scale);
    s_atSet = was; s_atX = wx; s_atY = wy;
    return r;
}

void bodysfx_note_timeline(const void *actor, uint32_t id)
{
    __try { if (actor && actor == player()) note(id, 0, 0, 1); } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int bodysfx_capture(BodySfxBlock *b)
{
    uint8_t *l = NULL;
    int i, n = 0;
    if (!s_ok || !b) return 0;
    memset(b, 0, BSX_HDR);
    __try { if (world_ok() && !mp_local_scene(0)) l = my_lure(); } __except (EXCEPTION_EXECUTE_HANDLER) { l = NULL; }
    for (i = 0; i < s_noteN && n < BSX_SND_MAX; i++) {
        if (s_tick - s_note[i].tick > BSX_KEEP_TICKS) break;
        b->snd[n++] = s_note[i].s;
    }
    if (!n && !l) return 0;
    b->ver = BSX_VER;
    b->snd_seq = s_noteSeq;
    b->snd_n = (uint8_t)n;
    if (l) __try {
        b->lure = BSXL_OUT | (AT(uint8_t, l, L_NIBBLE) ? BSXL_NIBBLE : 0);
        b->lure_char = (uint16_t)AT(uint32_t, l, A_CHAR);
        b->lure_timer = AT(uint16_t, l, L_TIMER);
        b->lure_x = AT(int32_t, l, A_X);
        b->lure_y = AT(int32_t, l, A_Y);
    } __except (EXCEPTION_EXECUTE_HANDLER) { b->lure = 0; }
    return BSX_LEN(n);
}

/* ---------------------------------------------------------------- receiver: sounds */
void bodysfx_receive(int peer, uint16_t seq, const void *block, int len)
{
    const BodySfxBlock *b = (const BodySfxBlock *)block;
    Peer *p;
    LureState *e;
    int valid, i;
    if (!s_ok || peer < 1 || peer > PUPPET_MAX_PEERS) return;
    p = &s_peer[peer];
    valid = b && len >= BSX_HDR && b->ver == BSX_VER && b->snd_n <= BSX_SND_MAX && len >= BSX_LEN(b->snd_n);
    e = &p->ring[p->rhead];
    p->rhead = (p->rhead + 1) % BSX_RING;
    memset(e, 0, sizeof *e);
    e->used = 1;
    e->seq = seq;
    if (!p->haveNewest || seq_newer(seq, p->newest)) { p->newest = seq; p->haveNewest = 1; }
    if (valid && (b->lure & BSXL_OUT) && b->lure_char >= LURE_CHAR_MIN && b->lure_char <= LURE_CHAR_MAX) {
        e->lure = b->lure;
        e->ch = b->lure_char;
        e->timer = b->lure_timer;
        e->x = b->lure_x + s_echoDx;
        e->y = b->lure_y;
    }
    if (!valid || !b->snd_n) return;
    {
        uint8_t d = (uint8_t)(b->snd_seq - p->sndSeq);
        int n;
        if (!p->init || d >= 128) { p->init = 1; d = b->snd_n; }   /* first block, or the sender restarted: the due rule drops old ones */
        p->sndSeq = b->snd_seq;
        n = d < b->snd_n ? d : b->snd_n;
        for (i = n - 1; i >= 0; i--) {   /* oldest first */
            Queued *q;
            if (p->qn >= BSX_QUEUE) { memmove(&p->q[0], &p->q[1], sizeof p->q[0] * (BSX_QUEUE - 1)); p->qn--; }
            q = &p->q[p->qn++];
            q->s = b->snd[i];
            if (q->s.x != BSX_AT_BODY) q->s.x = units(((int32_t)q->s.x << 12) + s_echoDx);
            q->at = s_tick;
        }
    }
}

static void flash_visual(uint32_t id, int32_t x, int32_t y)
{
    int32_t pl[28];
    memset(pl, 0, sizeof pl);
    pl[0] = x;
    pl[1] = y + 81920;              /* 20 units below the lure, as Fishing_PlayCaughtFlashEffect */
    *(float *)&pl[10] = 1.0f;
    ((TriggerFn)RF4(BSX_RVA_Action_TriggerAttacker))(RF4V(void *, BSX_RVA_g_gameMainTask), id == SFX_SPLASH_BIG ? 118 : 30, pl);
}

static void play(const BsxSound *s, uint8_t *body, int sound)
{
    uint32_t id = 0x01000000u | s->id;
    int32_t x, y;
    if (s->x == BSX_AT_BODY) { x = AT(int32_t, body, A_X); y = AT(int32_t, body, A_Y); }
    else { x = (int32_t)s->x << 12; y = (int32_t)s->y << 12; }
    if (sound) ((AtPosFn)RF4(BSX_RVA_Sfx_PlayAtWorldPos))(id, x, y, 1.0f);
    if (s_okLure && s->x != BSX_AT_BODY && (id == SFX_SPLASH || id == SFX_SPLASH_BIG)) flash_visual(id, x, y);
    if (s_logRx < BSX_LOGS) { s_logRx++; mp_log("bodysfx: another player's sound 0x%X played%s", id, sound ? "" : " (muted: its flash only)"); }
}

static void sounds_run(int peer, Peer *p, int sound, int *plays)
{
    int i, j = 0;
    for (i = 0; i < p->qn; i++) {
        double past = 0;
        void *body = NULL;
        int vis = puppet_fx_clock(peer, p->q[i].s.pseq, &past, &body);
        if (!vis || past > (double)BSX_LATE) continue;                                   /* gone or long past: dropped */
        if (past < 0.0) { if (s_tick - p->q[i].at < BSX_WAIT_MAX) p->q[j++] = p->q[i]; continue; }   /* not yet */
        if (*plays >= BSX_PLAYS_PER_TICK) { p->q[j++] = p->q[i]; continue; }              /* next tick */
        (*plays)++;
        __try { play(&p->q[i].s, (uint8_t *)body, sound); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    p->qn = j;
}

/* ---------------------------------------------------------------- receiver: the lure copy */
static Peer *peer_of_lure(const void *actor)
{
    int i;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (actor && s_peer[i].lure == actor) return &s_peer[i];
    return NULL;
}

static void ripple(int32_t x, int32_t y)
{
    int32_t pl[28];
    int deep = ((TileFn)RF4(BSX_RVA_Map_IsNonWaterTileAt))(x >> 12, y >> 12) != 0;
    memset(pl, 0, sizeof pl);
    pl[0] = x;
    pl[1] = y + 0x10000;            /* 4 units below, as Fishing_PlayNibbleRippleEffect */
    *(float *)&pl[10] = deep ? 0.45f : 0.15f;   /* its scale 0.15, x3 in deep water (it adds this PC's charge level: not here) */
    ((TriggerFn)RF4(BSX_RVA_Action_TriggerAttacker))(RF4V(void *, BSX_RVA_g_gameMainTask), deep ? 119 : 31, pl);
}

/* the copy's tick: Fishing_TickBobberSineAndNibbleAnim's bob and ripples, without its flash (the sender's flashes
 * come with their sounds) and without the gameplay RNG */
static void __fastcall lure_tick(void *actor)
{
    uint8_t *a = (uint8_t *)actor;
    Peer *p = peer_of_lure(a);
    uint16_t t;
    int nib;
    float v;
    if (!p) return;
    AT(int32_t, a, A_X) = p->lx;
    AT(int32_t, a, A_Y) = p->ly;
    if ((int16_t)(p->ltarget - p->ltimer) > 8 || (int16_t)(p->ltarget - p->ltimer) < -8) p->ltimer = p->ltarget;
    t = p->ltimer;
    nib = (p->lflags & BSXL_NIBBLE) != 0;
    v = sinf((float)(uint8_t)(t << (nib + 1)) * 0.024543691f);
    AT(int32_t, a, A_Z) = (int32_t)(v + v) << 12;
    if ((t & 0xF) != 0 || !nib) { if (v == 1.0f) ripple(p->lx, p->ly); }
    else ripple(p->lx, p->ly);
    if (p->ltimer != 0xFFFF) p->ltimer++;
    if (p->ltarget != 0xFFFF) p->ltarget++;   /* the sender's timer runs on between its messages */
}

static void __fastcall lure_post(void *actor)
{
    if (AT(uint32_t, actor, A_MISC) & 4) return;   /* culled this frame */
    if (AT(void *, actor, A_NODE)) puppet_sync_node(actor, 0);
}

static void __fastcall lure_destroy(void *actor, void *arg)
{
    int i;
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) if (s_peer[i].lure == actor) s_peer[i].lure = NULL;
    puppet_shadow_forget(actor);
    if (s_destroyOrig) s_destroyOrig(actor, arg);
}

static void lure_kill(Peer *p)
{
    uint8_t *a = p->lure, *t, *node;
    if (!a) return;
    p->lure = NULL;
    __try {
        node = AT(uint8_t *, a, A_NODE);
        if (node) AT(uint32_t, node, N_FLAGS) |= 1;
        t = AT(uint8_t *, a, A_TASK);
        if (t) AT(uint32_t, t, T_FLAGS) |= TF_KILL;   /* destroyed in the next destroy phase */
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* the copy, made as Fishing_SpawnLureActor makes the lure (no AttackInfo, kill aggregate or fishing-manager slot) */
static uint8_t *lure_spawn(uint8_t *body, uint16_t ch, int32_t x, int32_t y)
{
    uint8_t *ptask = AT(uint8_t *, body, A_TASK), *task, *a, *spr;
    if (!ptask) return NULL;
    task = (uint8_t *)((AllocFn)RF4(BSX_RVA_Actor_AllocTask))(ptask, 64);
    if (!task || !(a = AT(uint8_t *, task, T_WORK))) return NULL;
    AT(uint32_t, a, A_CONTROL) |= LURE_CONTROL;
    AT(uint32_t, a, A_CHAR) = ch;
    AT(uint32_t, a, A_STATUS) = LURE_STATUS;
    AT(int32_t, a, A_X) = x;
    AT(int32_t, a, A_Y) = y;
    AT(int32_t, a, A_RADIUS) = LURE_RADIUS;
    ((AttachFn)RF4(BSX_RVA_Resource_AttachToTask))(a, LURE_FILE, 2);
    if ((spr = AT(uint8_t *, a, A_SPRITE)) != NULL) AT(uint32_t, spr, 920) = LURE_DRAWMODE;
    if (!AT(void *, a, A_NODE)) { AT(uint32_t, task, T_FLAGS) |= TF_KILL; return NULL; }
    if (!s_destroyOrig) s_destroyOrig = AT(DestroyFn, task, T_DESTROY);
    AT(void *, task, T_TICK)      = (void *)lure_tick;
    AT(void *, task, T_POST_TICK) = (void *)lure_post;
    AT(void *, task, T_DESTROY)   = (void *)lure_destroy;
    return a;
}

static void lure_run(int peer, Peer *p)
{
    int i, best = -1;
    double past;
    void *body = NULL, *b2;
    const LureState *e;
    if (!p->haveNewest || !puppet_fx_clock(peer, p->newest, &past, &body)) { lure_kill(p); return; }
    for (i = 0; i < BSX_RING; i++) {
        e = &p->ring[i];
        if (!e->used || (uint16_t)(p->newest - e->seq) >= 64) continue;   /* stale: from before a gap */
        if (!puppet_fx_clock(peer, e->seq, &past, &b2) || past < 0.0) continue;
        if (best < 0 || seq_newer(e->seq, p->ring[best].seq)) best = i;
    }
    if (best < 0) return;   /* the puppet has not reached any kept state yet: as it is */
    e = &p->ring[best];
    if (!e->lure) { lure_kill(p); return; }
    if (p->lure && p->lureChar != e->ch) lure_kill(p);
    if (!p->lure) {
        if (e->ch == p->failChar) return;
        __try { p->lure = lure_spawn((uint8_t *)body, e->ch, e->x, e->y); } __except (EXCEPTION_EXECUTE_HANDLER) { p->lure = NULL; }
        if (!p->lure) { p->failChar = e->ch; mp_log("bodysfx: player %d's lure (char %u) could not be made here", peer, e->ch); return; }
        p->lureChar = e->ch;
        p->ltimer = e->timer;
        if (s_logLure < BSX_LOGS) { s_logLure++; mp_log("bodysfx: player %d's lure (char %u) in the water here", peer, e->ch); }
    }
    p->lx = e->x;
    p->ly = e->y;
    p->ltarget = e->timer;
    p->lflags = e->lure;
}

/* ---------------------------------------------------------------- frame */
void bodysfx_tick(void)
{
    int i, plays = 0, sound;
    s_tick++;
    if (!s_ok) return;
    sound = options_get(OPT_PLAYER_SOUNDS);
    for (i = 1; i <= PUPPET_MAX_PEERS; i++) {
        Peer *p = &s_peer[i];
        sounds_run(i, p, sound, &plays);
        if (s_okLure) __try { lure_run(i, p); } __except (EXCEPTION_EXECUTE_HANDLER) { p->lure = NULL; }
    }
}

void bodysfx_world_unloading(void)
{
    memset(s_peer, 0, sizeof s_peer);   /* the copies went with their bodies; nothing is touched */
    memset(s_note, 0, sizeof s_note);
    s_noteN = 0;
    s_atSet = 0;
}

void bodysfx_local_echo(int on, int32_t dx_q12)
{
    BodySfxBlock b;
    int n;
    if (!s_ok) return;
    if (!on) { lure_kill(&s_peer[1]); s_peer[1].qn = 0; return; }
    n = bodysfx_capture(&b);
    s_echoDx = dx_q12;
    bodysfx_receive(1, puppet_capture_seq(), n ? &b : NULL, n);
    s_echoDx = 0;
}

/* ---------------------------------------------------------------- install */
static int hook_all(const uint32_t *sites, int n, uint32_t expect, void *dest, const char *what)
{
    int i, k = 0;
    for (i = 0; i < n; i++) k += hook_call(sites[i], expect, dest);
    if (k < n) mp_log("bodysfx: %d of %d %s hooked", k, n, what);
    return k;
}

int bodysfx_install(void)
{
    int i;
    s_ok = s_okLure = 0;
    for (i = 0; i < NSITES(s_sig); i++)
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("bodysfx: %s at +%X has unexpected bytes; the other players' sounds and lure are off", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    s_okLure = 1;
    for (i = 0; i < NSITES(s_sigLure); i++)
        if (memcmp(RF4(s_sigLure[i].rva), s_sigLure[i].b, s_sigLure[i].n)) {
            mp_log("bodysfx: %s at +%X has unexpected bytes; the other players' lure and splashes are off", s_sigLure[i].name, s_sigLure[i].rva);
            s_okLure = 0;
            break;
        }
    s_capN  = hook_all(k_bodySites,  NSITES(k_bodySites),  BSX_RVA_Sfx_PlayById,            (void *)body_hook,  "player sound calls");
    s_capN += hook_all(k_lureSites,  NSITES(k_lureSites),  BSX_RVA_Sfx_PlayById,            (void *)lure_hook,  "fishing sound calls");
    s_capN += hook_all(k_posSites,   NSITES(k_posSites),   BSX_RVA_Sfx_PlayAtWorldPos,      (void *)pos_hook,   "tool / throw sound calls");
    s_capN += hook_all(k_mineSites,  NSITES(k_mineSites),  BSX_RVA_Sfx_PlayAtWorldPos,      (void *)mine_hook,  "shared actor sound calls");
    hook_all(k_flashSites, NSITES(k_flashSites), BSX_RVA_Fishing_PlayCaughtFlash, (void *)flash_hook, "fishing splash calls");
    memset(s_peer, 0, sizeof s_peer);
    s_ok = 1;
    mp_log("bodysfx: installed (%d of %d sound calls hooked, block up to %u bytes after M_PLAYER; lure %s)", s_capN,
           NSITES(k_bodySites) + NSITES(k_lureSites) + NSITES(k_posSites) + NSITES(k_mineSites), (unsigned)sizeof(BodySfxBlock),
           s_okLure ? "on" : "off");
    return 1;
}
