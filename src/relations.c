/* relations.c: dating, confessions, proposals, marriage and children are the host's. See relations.h and
 * DESIGN.md section 10c ("Romance and family").
 *
 * The world has one set of relationship state, all of it synced (DESIGN.md section 5): the dating bit
 * (villager record +52 0x400000, region npc_daily), the date state (record +52 bits 24..26), the spouse
 * (GameFlags REG_WIFE_ID, region game_flags), the confession flags, the date appointment, the pregnancy
 * and the child (REG_WIFE_STATUS / _DAYS, REG_CHILD_ID / _NUM), the marriage bits of rf4_sys.sav
 * (g_saveConfigFlags bits 2/3, region sys_flags) and the presence bits (sys +0x20). Giving a guest its
 * own copy (per-player relationships) is not safe: the spouse moves into the castle, the child is a
 * villager record and the newlywed town events run on everyone's world, so a guest's own marriage could
 * not stay its own. So a guest in the host's world cannot start any of it (the host plays as in single
 * player), in three layers, each hook byte-checked and passing everything through on the host, in solo
 * play and on a guest of its own world:
 *   1. The game's own "not now": the romance and family talks (type-45 entries keyed by em.bin entries:
 *      dates, the spouse's morning event, the conception and birth events, anniversaries) are not
 *      chosen for a guest (the call of CondScript_EvalNamedConditionA +0x23B6A0 in
 *      NpcAi_ResolveActionEntryType45 +0x221BB0, at +0x221C9C), and the scripts' own checks of the same
 *      entries (op 371 EvalCondScriptA +0x1FACA0, call at +0x1FACFA) answer "not now"; the ring check
 *      EV_PROPOSE_DISABLE answers "disabled", so the gift reaction refuses the ring before it is used.
 *   2. The invite menu (type 46) shows a guest only "Let's go on an adventure!" and "It's nothing.":
 *      op 612 SetChoiceVisibleBit (+0x21C5C0) is wrapped; inside the menu's own frame it hides the
 *      festival date, date and confession rows.
 *   3. Nothing a guest's scene runs changes it anyway: ops 275 (dating), 281 (date state and the date's
 *      friendship) and 292 (marriage / child commit) do nothing on a guest, and script writes of the
 *      romance fields (relations_rules.h k_relVars, through SceneState_WriteGameFlagField's call of
 *      GameFlags_WritePackedBits at +0x1F4363) are dropped, except in the town-event and story banks
 *      (primary 48..224), whose scenes events.c gives to one PC and whose flags must all arrive.
 * The wedding, married-life and newlywed town events (banks 107..143, relations_rules.h) are the host's:
 * events.c asks relations_hosts_town_event and refuses them on a guest (as its type-62 morning scenes).
 * Travellers (chars 24..47; the IDB's "Child_" / "Children_" names for them are a misnomer, the children
 * are chars 22 / 23): a guest's map entry does not run their daily friendship bump
 * (Child_DailyRolloverBumpFriendshipIfSeen +0x23B420, called at +0x1EE96E): the host's does it once,
 * counting the "seen today" bits the guests' talks set (synced in guest_roster). Nor does a guest roll the
 * day's travellers (Town_BuildDailyGuestNpcRoster +0x23ACD0, at its map entry +0x1EE97F and in the schedule
 * manager's tick +0x230CF4): the list is the host's, and the guest's own traveller records are made to
 * match it at its map entries, the game's own way (relations_rules.h rel_roster_plan).
 * Per-player talks: a guest is never asked out on a festival eve (its villager scenes read FLG_DATE_DISABLE
 * as set, SceneState_ReadGameFlagField's call at +0x1F4340), and the player's birthday talk and greeting
 * are the host's (FLG_PLAYER_BIRTH_TALK_* read as clear at +0x1D6818 and +0x22F67A). The friendship-
 * milestone talks' counters (REG_LOVE_TALK_*) are each PC's own bits of region game_flags. */
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "hud.h"
#include "relations.h"
#include "relations_rules.h"

int mp_guest_in_host_world(void);   /* mp.c: a guest playing the host's world (its redirected save folder) */

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define REL_RVA_SceneActionTable          0x4DB790  /* g_sceneActionHandlerTable: 702 x handler(ctx, vm) */
#define REL_RVA_g_currentSceneContext     0xE3CB10  /* scene context block: +0x08 the scene VM, +244 choice mask[4] */
#define REL_RVA_CondScript_EvalNamedCondA 0x23B6A0  /* (EmfEntryId, EmfContext_t *) -> bool: em.bin entry condition A */
#define REL_SITE_T45Cond                  0x221C9C  /* NpcAi_ResolveActionEntryType45: call CondScript_EvalNamedConditionA(entry_id, &g_emfContext) */
#define REL_SITE_Op371Cond                0x1FACFA  /* Script_VMOp_EvalCondScriptA (op 371): the same call */
#define REL_RVA_GameFlags_WritePackedBits 0x241290  /* (flags buf, bit offset, width, value): MSB first from the offset */
#define REL_SITE_SceneFlagWrite           0x1F4363  /* SceneState_WriteGameFlagField (+0x1F4350, the scene host's write_game_flag) */
#define REL_RVA_Child_DailyBump           0x23B420  /* Child_DailyRolloverBumpFriendshipIfSeen (void) */
#define REL_SITE_ChildDailyBump           0x1EE96E  /* Map_OnEnter_QueueMapEvents (+0x1EE7C0): the call, under word +0xE9E3B2 bit 4 */
/* the daily travellers (relations_rules.h, "the daily travellers") */
#define REL_RVA_Town_BuildRoster          0x23ACD0  /* Town_BuildDailyGuestNpcRoster(a1, a2, a3): flags 1 make records, 2 built, else roll */
#define REL_SITE_RosterMapEnter           0x1EE97F  /* Map_OnEnter_QueueMapEvents: right after +0x1EE973 cleared flags 2 and 4 */
#define REL_SITE_RosterTick               0x230CF4  /* the rf4ScheduleMng task's tick (+0x230CF0): every frame, then Children_TickSpawnPendingChildNpcsIfAny */
#define REL_RVA_Roster                    0xE9E3B0  /* g_currentEventParticipantNpcList_8u16 (region guest_roster) */
#define REL_RVA_SpawnQueue                0xE9C480  /* g_NpcChildIdLookup: u16[8] ids whose record the schedule manager makes */
#define REL_RVA_NpcRecords                0xE9C490  /* g_gameGlobalsSlotTable.entries: -> NpcRecord*[48] */
#define REC_FLAGS20                       20        /* u16; |= 4: the schedule task removes itself (NpcSchedule_TickActorSpawnAndPlace) */
#define REC_ACTOR                         64        /* Actor_t* on this map */
#define ACT_STATUS                        16        /* 0x200 = in a party */
/* per-player talks */
#define REL_RVA_PackedFlags_ReadField     0x241210  /* (flags buf, bit offset, width) -> value, MSB first */
#define REL_SITE_SceneFlagRead            0x1F4340  /* SceneState_ReadGameFlagField (+0x1F4330, the scene host's read_game_flag) */
#define REL_RVA_GameFlags_ReadField       0x1D74B0  /* (int *out, char buf_sel, bit, width) -> ok */
#define REL_SITE_BirthTalkQuery           0x1D6818  /* Script_QueryGameState (+0x1D64D0) case 72 EMQ_CURRENT_BIRTH_TALK_IS_ENABLE: FLG_PLAYER_BIRTH_TALK_<char> */
#define REL_SITE_BirthGreeting            0x22F67A  /* Npc_PickGreetingVoiceSfx (+0x22F430): the same flag picks the birthday greeting (sfx category 9) */
static const struct { uint16_t op; uint32_t rva; const char *what; } k_ops[] = {
    { 275, 0x205590, "dating (op 275)" },        /* ScriptVMOp275_SetNpcPresenceStateAndFlag768: record +52 0x400000, sys +0x20, flag 768 */
    { 281, 0x205810, "date state (op 281)" },    /* NpcSchedule_ApplyStateAndAwardFriendship: record +52 bits 24..26, +55 FP at 4 */
    { 292, 0x201810, "marriage (op 292)" },      /* ScriptVMOp_CommitMarriageToSpouseAndFireAchievements: sys bits 2/3, met bit, family text */
};
#define REL_OP_CHOICE_BIT 612
#define REL_RVA_Op612     0x21C5C0              /* Script_VMOp_ToggleSceneChoiceVisibleBit: ctx +244 mask, vm reg0 = any bit set */

/* ScriptVMContext_t / MycfBankSlot_t / SceneState_t (IDB types) */
#define VM_BANK        0x20     /* MycfBankSlot_t* */
#define VM_STACK       0x28     /* int* */
#define VM_STACK_CAP   0x30
#define VM_PC          0x3C     /* the next statement while an action op runs */
#define VM_REG0        0x40
#define VM_FRAME       0x6C     /* frame base: stack[frame - 1] = the CALL's return pc */
#define SLOT_SCENE     0x00     /* SceneState_t* */
#define SLOT_KIND      0x08     /* 0 global, 1 primary, 2 map */
#define SLOT_INDEX     0x0C
#define SLOT_BUF       0x10
#define SLOT_SIZE      0x18
#define SLOT_LOADED    0x1C
#define SCENE_TYPE_SLOTS 0xB8   /* entry types in the type table */
#define CTX_VM         0x08
#define CTX_CHOICE_MASK 244     /* u32[4] */

typedef char (__fastcall *CondFn)(int id, void *emf);
typedef void (__fastcall *WriteBitsFn)(void *buf, uint32_t off, int width, int value);
typedef void (__fastcall *VoidFn)(void);
typedef void (__fastcall *RosterFn)(void *a1, void *a2, void *a3);
typedef uint32_t (__fastcall *PackedReadFn)(void *buf, uint32_t off, int width);
typedef char (__fastcall *FlagReadFn)(int *out, char sel, int bit, int width);
typedef char (__fastcall *OpFn)(void *ctx, uint8_t *vm);

static OpFn     s_opOrig[sizeof k_ops / sizeof k_ops[0]];
static OpFn     s_op612;
static uint32_t s_toastAt, s_logAt, s_menuAt, s_childLogAt;
static uint32_t s_nSkipT45, s_nOp371, s_nWrites, s_nOps, s_nRows, s_nChild;
static uint32_t s_rosterStash;       /* 0x10000 | the roster flags a guest's map entry was about to clear */
static RelRosterSig s_built;         /* the list this guest's traveller records were last made from */
static int      s_builtOk;
static uint32_t s_rosterLogAt, s_birthLogAt, s_dateLogAt, s_nRoster, s_nBirth, s_nDate;

static int guest(void) { return mp_guest_in_host_world(); }

static void refused(const char *what)
{
    uint32_t now = GetTickCount();
    if (now - s_logAt > 1000) { s_logAt = now; mp_log("relations: %s refused (a guest plays the host's world)", what); }
    if (now - s_toastAt > 4000) { s_toastAt = now; hud_toast("Dating, confessing and marrying are the host's in the host's world."); }
}

/* the bank the scene VM runs (NULL when none) */
static uint8_t *vm_slot(uint8_t *vm) { return vm ? AT(uint8_t *, vm, VM_BANK) : NULL; }
static uint8_t *scene_vm(void) { return AT(uint8_t *, RF4(REL_RVA_g_currentSceneContext), CTX_VM); }

/* ---------------------------------------------------------------- 1. em.bin conditions */
static char __fastcall t45_cond(int id, void *emf)
{
    char r = ((CondFn)RF4(REL_RVA_CondScript_EvalNamedCondA))(id, emf);
    int v;
    if (guest() && rel_em_guest(id, REL_AT_T45, &v) && r != (char)v) {
        uint32_t now = GetTickCount();
        s_nSkipT45++;
        if (now - s_logAt > 1000) { s_logAt = now; mp_log("relations: talk of em entry %d not chosen (the host's)", id); }
        return (char)v;
    }
    return r;
}
static char __fastcall op371_cond(int id, void *emf)
{
    char r = ((CondFn)RF4(REL_RVA_CondScript_EvalNamedCondA))(id, emf);
    int v;
    if (guest() && rel_em_guest(id, REL_AT_OP371, &v) && r != (char)v) {
        s_nOp371++;
        if (id == 49) refused("the ring (EV_PROPOSE_DISABLE)");
        else mp_log("relations: script check of em entry %d answered %d for a guest", id, v);
        return (char)v;
    }
    return r;
}

/* ---------------------------------------------------------------- 2. the invite menu */
static int in_invite_menu(uint8_t *vm)
{
    uint8_t *slot = vm_slot(vm), *scene;
    int32_t *stack;
    uint32_t fb, cap, idx;
    if (!slot || !slot[SLOT_LOADED] || AT(int32_t, slot, SLOT_KIND) != 1) return 0;
    idx = AT(uint32_t, slot, SLOT_INDEX);
    if (idx < 1 || idx > 47 || !(scene = AT(uint8_t *, slot, SLOT_SCENE))) return 0;
    stack = AT(int32_t *, vm, VM_STACK);
    fb = AT(uint32_t, vm, VM_FRAME);
    cap = AT(uint32_t, vm, VM_STACK_CAP);
    if (!stack || fb < 1 || fb > cap) return 0;
    return rel_is_invite_menu(AT(uint8_t *, slot, SLOT_BUF), AT(uint32_t, slot, SLOT_SIZE), AT(uint32_t, scene, SCENE_TYPE_SLOTS),
                              AT(uint32_t, vm, VM_PC) & 0xFFFF, (uint32_t)stack[fb - 1]);
}
/* arg k (1-based) of the running op, as the handlers read it (vm +40 stack, +52 top; top-1 = argc) */
static int vm_arg(const uint8_t *vm, int k, int *out)
{
    uint32_t n, cnt;
    const uint32_t *arr;
    if (!vm || !(n = AT(uint32_t, vm, 0x34))) return 0;
    if (!(arr = AT(const uint32_t *, vm, VM_STACK))) return 0;
    cnt = arr[n - 1];
    if (cnt < (uint32_t)k || n < 2 * cnt + 1) return 0;
    *out = (int)arr[n - 1 - 2 * k];
    return 1;
}
static char __fastcall op_612(void *ctx, uint8_t *vm)
{
    char r = s_op612(ctx, vm);
    int row, vis;
    uint32_t *mask;
    if (!guest() || !ctx || !vm_arg(vm, 1, &row) || !vm_arg(vm, 2, &vis)) return r;
    if (!vis || row < 0 || row >= 32 || !((REL_INVITE_HIDE >> row) & 1) || !in_invite_menu(vm)) return r;
    mask = (uint32_t *)((uint8_t *)ctx + CTX_CHOICE_MASK);
    mask[0] &= ~(1u << row);
    AT(int32_t, vm, VM_REG0) = (mask[0] | mask[1] | mask[2] | mask[3]) != 0;
    s_nRows++;
    {
        uint32_t now = GetTickCount();
        if (now - s_menuAt > 30000) {
            s_menuAt = now;
            mp_log("relations: invite menu of bank %u: date, festival date and confession rows hidden (a guest)", AT(uint32_t, vm_slot(vm), SLOT_INDEX));
            hud_toast("Dating, confessing and marrying are the host's in the host's world.");
            s_toastAt = now;
        }
    }
    return r;
}

/* ---------------------------------------------------------------- 3. what a guest's scene writes */
static uint32_t read_field(const uint8_t *buf, uint32_t off, int width)
{
    const uint32_t *bits = buf ? AT(const uint32_t *, buf, 8) : NULL;
    uint32_t v = 0;
    int i;
    if (!bits) return 0;
    for (i = 0; i < width; i++, off++) v = (v << 1) | ((bits[off >> 5] >> (off & 31)) & 1);
    return v;
}
/* 1 when a write from the running scene is a guest's to drop: not in the town-event / story banks */
static int guarded_scene(void)
{
    uint8_t *slot = vm_slot(scene_vm());
    if (slot && AT(int32_t, slot, SLOT_KIND) == 1) {
        uint32_t idx = AT(uint32_t, slot, SLOT_INDEX);
        if (idx >= 48 && idx <= 224) return 0;
    }
    return 1;
}
static void __fastcall flag_write(void *buf, uint32_t off, int width, int value)
{
    if (guest() && width > 0 && width <= 32 && rel_var_guarded(off, (uint32_t)width) && guarded_scene()) {
        uint32_t want = width == 32 ? (uint32_t)value : ((uint32_t)value & ((1u << width) - 1));
        if (read_field((const uint8_t *)buf, off, width) != want) {
            s_nWrites++;
            mp_log("relations: a guest's scene write of game flag %u/%d = %u dropped", off, width, want);
            refused("a romance flag");
        }
        return;
    }
    ((WriteBitsFn)RF4(REL_RVA_GameFlags_WritePackedBits))(buf, off, width, value);
}
static char op_guard(int i, void *ctx, uint8_t *vm)
{
    if (guest()) { s_nOps++; refused(k_ops[i].what); return 0; }   /* done, nothing changed */
    return s_opOrig[i](ctx, vm);
}
static char __fastcall op_275(void *c, uint8_t *v) { return op_guard(0, c, v); }
static char __fastcall op_281(void *c, uint8_t *v) { return op_guard(1, c, v); }
static char __fastcall op_292(void *c, uint8_t *v) { return op_guard(2, c, v); }

/* ---------------------------------------------------------------- the travellers' daily friendship (the IDB's "child" names) */
static uint16_t *roster_flags(void) { return (uint16_t *)((uint8_t *)RF4(REL_RVA_Roster) + REL_ROSTER_FLAGS); }

static void __fastcall child_bump(void)
{
    if (guest()) {
        uint32_t now = GetTickCount();
        /* the map entry clears flags 2 and 4 right after this call (+0x1EE973), which on a guest would roll
         * its own travellers and reach the host (guest_roster) before the host's own map entry rolled:
         * roster_enter puts them back */
        s_rosterStash = 0x10000u | *roster_flags();
        s_nChild++;
        if (now - s_childLogAt > 60000) { s_childLogAt = now; mp_log("relations: the travellers' daily friendship bump is the host's (skipped here)"); }
        return;
    }
    ((VoidFn)RF4(REL_RVA_Child_DailyBump))();
}

/* ---------------------------------------------------------------- the daily travellers
 * The host rolls them (its map entry after a new day, or op 474 clearing flag 2); a guest never does: its
 * calls of Town_BuildDailyGuestNpcRoster run only to make records from the list (flag 1) or to return
 * (flag 2). At each of its map entries the guest's traveller records are made to match the synced list:
 * the ones the list does not keep are destroyed and the listed ids queued for the schedule manager, as
 * the game's own build does at that moment. Before, a guest's map entry after a new day rolled its own
 * list with its own RNG, and the host took it (guest_roster, HW) when its own map entry came later (the
 * guest's clear of flag 4 also stopped the host's roll), while the host's records stayed its own. */
static void roster_reconcile(void)
{
    uint8_t **tbl = RF4V(uint8_t **, REL_RVA_NpcRecords);
    uint8_t have[REL_TRAV_N], keep[REL_TRAV_N], drop[REL_TRAV_N];
    uint16_t *queue = (uint16_t *)RF4(REL_RVA_SpawnQueue);
    RelRosterSig cur;
    int i, n = 0;
    if (!tbl) return;
    for (i = 0; i < REL_TRAV_N; i++) {
        int c = REL_TRAV_FIRST + i;
        uint8_t *r = tbl[c], *a = r ? AT(uint8_t *, r, REC_ACTOR) : NULL;
        have[i] = r != NULL;
        keep[i] = (uint8_t)((a && (AT(uint32_t, a, ACT_STATUS) & 0x200)) || (r && npcs_traveller_busy(c)));
    }
    rel_roster_sig((const uint8_t *)RF4(REL_RVA_Roster), &cur);
    if (!rel_roster_plan(&cur, s_builtOk ? &s_built : NULL, have, keep, drop)) { s_built = cur; s_builtOk = 1; return; }
    for (i = 0; i < REL_TRAV_N; i++) {
        uint8_t *r;
        if (!drop[i] || !(r = tbl[REL_TRAV_FIRST + i])) continue;
        AT(uint16_t, r, REC_FLAGS20) |= 4;
        tbl[REL_TRAV_FIRST + i] = NULL;
        npcs_traveller_gone(REL_TRAV_FIRST + i);
        n++;
    }
    for (i = 0; i < cur.count; i++) queue[i] = cur.ids[i];
    s_built = cur;
    s_builtOk = 1;
    s_nRoster++;
    mp_log("relations: travellers made to match the host's list (%u: %u %u %u %u %u %u %u %u); %d record(s) removed",
           cur.count, cur.ids[0], cur.ids[1], cur.ids[2], cur.ids[3], cur.ids[4], cur.ids[5], cur.ids[6], cur.ids[7], n);
}
static int roster_would_roll(void) { return (*roster_flags() & 3) == 0; }
static void roster_skip_log(const char *where)
{
    uint32_t now = GetTickCount();
    if (now - s_rosterLogAt > 60000) { s_rosterLogAt = now; mp_log("relations: the day's travellers are the host's roll (%s skipped here)", where); }
}
static void __fastcall roster_enter(void *a1, void *a2, void *a3)
{
    if (!guest()) {
        s_builtOk = 0;
        s_rosterStash = 0;
        ((RosterFn)RF4(REL_RVA_Town_BuildRoster))(a1, a2, a3);
        return;
    }
    if (s_rosterStash & 0x10000u) {
        uint16_t *f = roster_flags();
        *f = (uint16_t)((*f & ~6u) | (s_rosterStash & 6u));   /* nothing changed: the host clears them */
        s_rosterStash = 0;
    }
    if (roster_would_roll()) roster_skip_log("map entry");
    else ((RosterFn)RF4(REL_RVA_Town_BuildRoster))(a1, a2, a3);
    roster_reconcile();
}
static void __fastcall roster_tick(void *a1, void *a2, void *a3)
{
    if (guest() && roster_would_roll()) { roster_skip_log("schedule manager"); return; }
    ((RosterFn)RF4(REL_RVA_Town_BuildRoster))(a1, a2, a3);
}

/* ---------------------------------------------------------------- per-player and host-only talks */
static int villager_scene(void)
{
    uint8_t *slot = vm_slot(scene_vm());
    uint32_t idx;
    if (!slot || AT(int32_t, slot, SLOT_KIND) != 1) return 0;
    idx = AT(uint32_t, slot, SLOT_INDEX);
    return idx >= 1 && idx <= 47;
}
/* The festival-eve invite (type 26) and the other date offers ask "can we date today" (dating partner or
 * spouse, no appointment, FLG_DATE_DISABLE clear, date state 0); a guest's villager scenes read the flag as
 * set, so the partner just talks. Before, the invite played and "Sure." set nothing (the writes are
 * dropped, layer 3) but still sent the partner home from the guest's party. */
static uint32_t __fastcall scene_flag_read(void *buf, uint32_t off, int width)
{
    uint32_t v = ((PackedReadFn)RF4(REL_RVA_PackedFlags_ReadField))(buf, off, width);
    if (!v && off == REL_GF_DATE_DISABLE && width == 1 && guest() && villager_scene()) {
        uint32_t now = GetTickCount();
        s_nDate++;
        if (now - s_dateLogAt > 10000) {
            s_dateLogAt = now;
            mp_log("relations: bank %u reads FLG_DATE_DISABLE as set (dates are the host's)", AT(uint32_t, vm_slot(scene_vm()), SLOT_INDEX));
        }
        v = 1;
    }
    return v;
}
/* The player's birthday (REG_PLAYER_BIRTH_*, the host's player) arms FLG_PLAYER_BIRTH_TALK_<char>; the
 * query that picks the birthday talk clears it when it answers yes, so a guest's talk took the host's
 * talk and present. On a guest the flag reads as clear: no birthday talk or greeting voice (the guest's
 * own birthday is not in the host's world), the host's stays. */
static char __fastcall birth_read(int *out, char sel, int bit, int width)
{
    char r = ((FlagReadFn)RF4(REL_RVA_GameFlags_ReadField))(out, sel, bit, width);
    if (out && *out && !sel && rel_birth_talk_bit((uint32_t)bit, width) && guest()) {
        uint32_t now = GetTickCount();
        *out = 0;
        s_nBirth++;
        if (now - s_birthLogAt > 60000) { s_birthLogAt = now; mp_log("relations: the birthday talk is the host's (flag %d read as clear)", bit); }
    }
    return r;
}

/* ---------------------------------------------------------------- the host's town events (events.c asks) */
int relations_hosts_town_event(int bank) { return rel_hosts_town_bank(bank); }
void relations_town_event_refused(int bank)
{
    uint32_t now = GetTickCount();
    if (now - s_toastAt > 4000) {
        s_toastAt = now;
        mp_log("relations: town event of bank %d is the host's marriage / family event", bank);
        hud_toast("That event belongs to the host's marriage and family.");
    }
}

/* ---------------------------------------------------------------- install */
static int patch_op(uint16_t op, uint32_t rva, void *fn)
{
    uint64_t expect = (uint64_t)(uintptr_t)RF4(rva), with = (uint64_t)(uintptr_t)fn;
    char what[48];
    wsprintfA(what, "script op %u handler", op);
    return patch_bytes(REL_RVA_SceneActionTable + 8u * op, (const uint8_t *)&expect, (const uint8_t *)&with, 8, what);
}

void relations_install(void)
{
    static void *const opFn[] = { (void *)op_275, (void *)op_281, (void *)op_292 };
    int i, nOps = 0, t45, c371, wr, menu, child, rEnter, rTick, date, birth;
    t45 = hook_call(REL_SITE_T45Cond, REL_RVA_CondScript_EvalNamedCondA, (void *)t45_cond);
    c371 = hook_call(REL_SITE_Op371Cond, REL_RVA_CondScript_EvalNamedCondA, (void *)op371_cond);
    wr = hook_call(REL_SITE_SceneFlagWrite, REL_RVA_GameFlags_WritePackedBits, (void *)flag_write);
    child = hook_call(REL_SITE_ChildDailyBump, REL_RVA_Child_DailyBump, (void *)child_bump);
    rEnter = hook_call(REL_SITE_RosterMapEnter, REL_RVA_Town_BuildRoster, (void *)roster_enter);
    rTick = hook_call(REL_SITE_RosterTick, REL_RVA_Town_BuildRoster, (void *)roster_tick);
    date = hook_call(REL_SITE_SceneFlagRead, REL_RVA_PackedFlags_ReadField, (void *)scene_flag_read);
    birth = hook_call(REL_SITE_BirthTalkQuery, REL_RVA_GameFlags_ReadField, (void *)birth_read);
    birth += hook_call(REL_SITE_BirthGreeting, REL_RVA_GameFlags_ReadField, (void *)birth_read);
    for (i = 0; i < (int)(sizeof k_ops / sizeof k_ops[0]); i++) {
        s_opOrig[i] = (OpFn)RF4(k_ops[i].rva);
        if (patch_op(k_ops[i].op, k_ops[i].rva, opFn[i])) nOps++;
    }
    s_op612 = (OpFn)RF4(REL_RVA_Op612);
    menu = patch_op(REL_OP_CHOICE_BIT, REL_RVA_Op612, (void *)op_612);
    mp_log("relations: romance is the host's on a guest: type-45 talks %s, script checks %s, invite menu %s, "
           "flag writes %s, ops 275/281/292 %d of 3, traveller bump %s, traveller roll %s/%s, date offers %s, birthday %d of 2",
           t45 ? "on" : "OFF", c371 ? "on" : "OFF", menu ? "on" : "OFF", wr ? "on" : "OFF", nOps, child ? "on" : "OFF",
           rEnter ? "on" : "OFF", rTick ? "on" : "OFF", date ? "on" : "OFF", birth);
    (void)s_nSkipT45; (void)s_nOp371; (void)s_nRows; (void)s_nWrites; (void)s_nOps; (void)s_nChild;
    (void)s_nRoster; (void)s_nBirth; (void)s_nDate;
}
