/* pvp_grab.inc - glove grab between players, included by pvp.c (DESIGN.md section 11, "Glove grab").
 *
 * In the game a glove grab is not a hit effect: a hit stuns (the hurt-stagger timer, already carried
 * by every PvpHit), and the player then grabs the stunned monster with the interact button while
 * wearing gloves (Player_TickFieldInteraction +0x166770, item category 0x1A). A puppet has no
 * interaction volume and the game refuses players there, so:
 * - attacker: interact (ActorInner +1832 & 5) with gloves and empty hands next to a puppet whose
 *   stream says stunned (PST_STUNNED) sends a PvpHit with PVPF_GRAB; interact again throws
 *   (PVPF_THROW); 8 seconds or the puppet going away throws by itself.
 * - victim, the PC that owns the real player: if its player really is stunned it is attached to the
 *   attacker's puppet the way Marionetta's carry attaches it (Actor_OnGrabbedByMount +0xAA020: carrier
 *   +272, hits rejected, Actor_TickWhileCarriedByMount +0xAA1C0 follows the carrier's +592 hand slot
 *   while the carrier's action state +460 is 17/18). The puppet's +460 comes from the attacker's
 *   stream, so it is held at 17 here; the throw sets 18 with the model's anim time (+392) at 36, and
 *   the carried tick throws the player along the attacker's facing (Actor_BeginThrownByCarrier). The
 *   attacker sees all of it through the victim's own stream.
 * - the attacker's own pose: once the victim says it is held, this PC's player shows the game's carry
 *   clips (lift, then hold / carry walk / carry run, the throw clip at the throw) over its normal states,
 *   without the game's hold state (puppet_set_hold_pose, puppet.c); its stream carries them, so the
 *   victim's PC and a third PC see the attacker's puppet holding. The victim's puppet is drawn in the
 *   carrier's R hand everywhere (PuppetState.carrier, puppet.c follow_carrier). */

#define RVA_Npc_IsBusyOrInaccessible     0xA6AB0    /* (actor) -> char: stunned, knocked about, KO, carried */
#define RVA_Actor_OnGrabbedByMount       0xAA020    /* (victim, carrier) -> char ok */
#define RVA_Actor_TickWhileCarriedByMount 0xAA1C0
#define RVA_g_itemDatabase_pvp           0xE6EED0   /* +0x60 -> item metadata, 40 B per id, +4 u8 category */
#define CAT_GLOVES       0x1A
#define A_INNER          0x1A8
#define INNER_INPUT      1832       /* & 5: interact pressed (WorldObject_OnBreakDropLoot reads it) */
#define S_WEAPON_ID      180        /* stats: equipped weapon item id */
#define S_HELD_ID        178        /* stats: carried item id (0 = hands free) */
#define A_ACT_STATE      0x1CC      /* +460 action state */
#define A_CARRIER_PVP    0x110      /* +272: the actor carrying this one */
#define M_ANIM_TIME      392        /* model: float, current clip time */
#define GRAB_RANGE       40         /* units */
#define GRAB_MAX_TICKS   480        /* attacker: throw by itself after 8 s */
#define HELD_MAX_TICKS   600        /* victim: let go after 10 s without a throw */

static int      s_holdSlot;         /* attacker: the puppet slot it holds (0 none) */
static uint32_t s_holdAt, s_grabSerial;
static int      s_prevInteract;
static int      s_holdPose;         /* attacker: the victim confirmed the grab; the carry pose is on */
static int      s_heldBy;           /* victim: the attacker's puppet slot holding my player (0 none) */
static uint8_t *s_heldActor;        /* victim: that puppet (compared, and cleared from my +272 when it goes) */
static uint32_t s_heldAt;
static int      s_throwing;

typedef char (__fastcall *ActorPredFn)(void *a);
typedef char (__fastcall *GrabFn)(void *victim, void *carrier);
static void *tick_of_pvp(const uint8_t *a) { uint8_t *t = AT(uint8_t *, a, A_TASK); return t ? AT(void *, t, 0x38) : NULL; }

static int wears_gloves(uint8_t *me)
{
    uint8_t *st = AT(uint8_t *, me, A_STATS), *db = RF4V(uint8_t *, RVA_g_itemDatabase_pvp), *meta;
    uint16_t id;
    if (!st || !db || !(meta = AT(uint8_t *, db, 0x60))) return 0;
    id = AT(uint16_t, st, S_WEAPON_ID);
    return id && id < 0x454 && meta[40u * id + 4] == CAT_GLOVES;
}

static void send_grab(int slot, uint16_t flag)
{
    uint8_t *me = local_actor();
    PvpHit h;
    memset(&h, 0, sizeof h);
    h.victim = (uint8_t)slot;
    h.version = PVP_VER;
    h.room = RF4V(uint16_t, PVP_RVA_g_currentRoomId);
    h.flags = flag;
    h.att_x = AT(int32_t, me, A_X);
    h.att_y = AT(int32_t, me, A_Y);
    h.serial = ++s_serial;
    if (flag == PVPF_GRAB) s_grabSerial = h.serial;
    push_out(&h);
}

/* attacker: the hold ends; thrown = a throw was sent (the throw clip), else the pose just ends */
static void hold_end(int thrown)
{
    if (s_holdPose) puppet_set_hold_pose(thrown ? PUPPET_HOLD_THROW : PUPPET_HOLD_OFF);
    s_holdPose = 0;
    s_holdSlot = 0;
}

/* friendly fire turned off: the carry pose goes. The victim's PC lets go at once: its grab_tick no
 * longer holds the puppet's +460 at 17, so the carried tick sees the streamed state and releases. */
static void grab_off(void)
{
    if (s_holdSlot) mp_log("pvp: friendly fire off while holding player %d", s_holdSlot);
    hold_end(0);
}

/* every tick (pvp_tick, after puppet_tick): the attacker's button, the victim's hold */
static void grab_tick(uint8_t *me)
{
    uint8_t *inner, *st;
    int press, i;
    if (!me || !field_ok()) { s_prevInteract = 0; return; }
    inner = AT(uint8_t *, me, A_INNER);
    st = AT(uint8_t *, me, A_STATS);
    /* victim: keep the attacker's puppet in the carry state (its stream would say otherwise) */
    if (s_heldBy) {
        uint8_t *p = (uint8_t *)puppet_actor(s_heldBy), *model;
        if (!p || p != s_heldActor || task_dying(p)) {
            /* compared with the puppet that took me, not with p: puppet_actor() is NULL from the despawn on,
             * and +272 would keep pointing at the dying (then freed) body */
            if (s_heldActor && AT(uint8_t *, me, A_CARRIER_PVP) == s_heldActor) AT(uint8_t *, me, A_CARRIER_PVP) = NULL;   /* the carried tick lets go */
            mp_log("pvp: the player holding me is gone; released");
            s_heldBy = 0;
            s_heldActor = NULL;
        } else if (tick_of_pvp(me) != RF4(RVA_Actor_TickWhileCarriedByMount) || AT(uint8_t *, me, A_CARRIER_PVP) != p) {
            mp_log("pvp: %s", s_throwing ? "thrown" : "no longer held");
            s_heldBy = 0;
            s_heldActor = NULL;
        } else {
            if (!s_throwing && mp_tick() - s_heldAt > HELD_MAX_TICKS) { s_throwing = 1; mp_log("pvp: held too long; thrown"); }
            AT(uint32_t, p, A_ACT_STATE) = s_throwing ? 18 : 17;
            model = AT(uint8_t *, p, 0x20);
            if (model) AT(float, model, M_ANIM_TIME) = s_throwing ? 36.0f : 0.0f;
        }
    }
    /* attacker: interact presses */
    press = inner && (AT(uint8_t, inner, INNER_INPUT) & 5) != 0;
    if (press && !s_prevInteract) {
        if (s_holdSlot) {
            send_grab(s_holdSlot, PVPF_THROW);
            mp_log("pvp: throw player %d", s_holdSlot);
            hold_end(1);
        } else if (wears_gloves(me) && st && !AT(uint16_t, st, S_HELD_ID) && !actor_paused(me)) {
            int best = 0;
            int64_t bestD = (int64_t)GRAB_RANGE * GRAB_RANGE;
            for (i = 1; i <= 3; i++) {
                uint8_t *p = (uint8_t *)puppet_actor(i);
                int f = puppet_flags(i);
                int64_t dx, dy;
                if (!p || f < 0 || !(f & PST_STUNNED)) continue;
                dx = (AT(int32_t, p, A_X) - AT(int32_t, me, A_X)) >> 12;
                dy = (AT(int32_t, p, A_Y) - AT(int32_t, me, A_Y)) >> 12;
                if (dx * dx + dy * dy < bestD) { bestD = dx * dx + dy * dy; best = i; }
            }
            if (best) {
                send_grab(best, PVPF_GRAB);
                s_holdSlot = best;
                s_holdAt = mp_tick();
                mp_log("pvp: grab player %d (serial %X)", best, s_grabSerial);
            }
        }
    }
    s_prevInteract = press;
    if (s_holdSlot && (!puppet_actor(s_holdSlot) || mp_tick() - s_holdAt > GRAB_MAX_TICKS)) {
        int thrown = puppet_actor(s_holdSlot) != NULL;
        if (thrown) send_grab(s_holdSlot, PVPF_THROW);
        hold_end(thrown);
    }
}

/* victim: a grab or a throw from the player whose puppet is p (slot e->attacker) */
static int grab_incoming(const InHit *e, uint8_t *me, uint8_t *p)
{
    const PvpHit *h = &e->h;
    if (h->flags & PVPF_GRAB) {
        int ok = 0;
        if (!s_heldBy && s_okBusy && is_busy(me) && !(AT(uint32_t, me, A_FLAGS) & 0x4000)
            && tick_of_pvp(me) != RF4(RVA_Actor_TickWhileCarriedByMount)) {
            AT(uint32_t, p, A_ACT_STATE) = 17;                        /* the carried tick needs 17/18 at once */
            ok = ((GrabFn)RF4(RVA_Actor_OnGrabbedByMount))(me, p) && AT(uint8_t *, me, A_CARRIER_PVP) == p;
        }
        if (ok) { s_heldBy = e->attacker; s_heldActor = p; s_heldAt = mp_tick(); s_throwing = 0; }
        push_result(e->attacker, ok ? (PVPR_APPLIED | PVPR_GRABBED) : PVPR_DROPPED, 0, h->serial);
        mp_log("pvp: player %d grabs me: %s", e->attacker, ok ? "held" : "not stunned (refused)");
        return 1;
    }
    if (s_heldBy == e->attacker) s_throwing = 1;                      /* grab_tick sets 18 / 36 */
    push_result(e->attacker, PVPR_APPLIED, 0, h->serial);
    return 1;
}

/* attacker: the victim's answer to a grab */
static void grab_result(int slot, const PvpResult *r)
{
    if (!s_holdSlot || slot != s_holdSlot || r->serial != s_grabSerial) return;
    if (r->flags & PVPR_GRABBED) {
        mp_log("pvp: holding player %d (interact to throw)", slot);
        s_holdPose = 1;
        puppet_set_hold_pose(PUPPET_HOLD_ON);
    } else { mp_log("pvp: grab of player %d refused (not stunned there)", slot); s_holdSlot = 0; }
}
