/* stats.c - session stats per player; see stats.h, stats_logic.h and DESIGN.md section 15 ("Session stats").
 *
 * What is counted, and where (RVAs read in the RF4S.exe IDB 2026-10-23; every site byte-checked first):
 *   - defeats, bosses, damage dealt: monsters.c, which knows the killer / last attacker of every shared
 *     monster (stats_on_defeat, stats_on_damage_dealt);
 *   - tamed: MonsterFarm_OnTameSuccessQueueEvent (+0x1F1450) calls MonsterFarm_RegisterTamedMonster
 *     (+0x1E3080) at +0x1F145D; 2 = registered (barn or party). It runs on the tamer's PC only (monsters.c:
 *     a mirror's tame is rolled on the authority, the success reaction runs on the giver's PC);
 *   - cooked / crafted: CraftStationMenuTask_Init stores Crafting_AwardCraftXP (+0x3ED90; skill, full
 *     success, six ingredient records, recipe) into g_craftStationMenu_descriptor (lea at +0x6F918);
 *     CraftStationMenu_scriptfn_9 (+0x75540) calls it once per item made (+0x75629 the first, +0x75CCC each
 *     further one of a batch). The lea is pointed at a thunk; skill 17 = Cooking, 18..20 = Forging,
 *     Chemistry, Crafting (the game's skill names); only full successes count;
 *   - fish: Player_TickFishingActive_StateMachine_LureBiteCatchEscape calls Fishing_FinalizeCatch
 *     (+0x181970) at +0x1747C5 and +0x174CA2; afterwards g_fishing_pendingCatchSlot (+0xE95D30) holds the
 *     catch; item ids 985..1019 are the fish (the function's own size-record test);
 *   - crops: Tile_ResolvePickupAndAwardItem_FishingAndGeneric's player branch calls
 *     Crop_BumpStatsAndRollHarvestDropAndNpcEvent(map, tile, 0) (+0x186100) at +0x189DA1 once per crop
 *     picked by hand;
 *   - requests: script op 525 CompleteQuest = Quest_OnComplete (+0x218060, slot +0x4DC7F8 of
 *     g_sceneActionHandlerTable); it pays only with a reward record (ctx +0x88: kept, or taken while the
 *     request is accepted) and a current request (Npc_GetCurrentQuestId +0x1EC4C0, a pure getter);
 *   - shipped: the bin (page 9 of g_itemDatabase) before and after each screen during which this PC held
 *     the bin (locks_held, a shared bin) or had it to itself (own bins); plus items thrown at the bin
 *     (locks.c's deposit hook, stats_on_ship_item). Gold = Item_ComputeStackGoldValue (+0x454A0) per unit,
 *     the price ShippingBin_ProcessOvernight pays (Inventory_SumPageGoldValue +0x45B70 for a page);
 *   - damage taken: drops of the player's HP (stats +0) while its HP max (+8) stays (hud_capture_vitals);
 *   - faints: the player task's tick becomes Player_DeathTickCallback (+0x17A440);
 *   - time: seconds while the network is up.
 * Nothing is counted while the network is down: without a session the hooks only call the game. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "stats.h"
#include "stats_logic.h"
#include "hud.h"
#include "locks.h"
#include "options.h"
#include "fault.h"

int  mp_player_index(void);
int  mp_player_row(int i, char *buf, int n);
void mp_stats_send(const void *msg, int len);   /* mp.c: reliable to the host (guest) / every synced guest (host) */

#define ST_RVA_Crafting_AwardCraftXP          0x3ED90
#define ST_RVA_CraftXpLea                     0x6F918    /* lea rax, Crafting_AwardCraftXP in CraftStationMenuTask_Init */
#define ST_RVA_Fishing_FinalizeCatch          0x181970
#define ST_RVA_FishSite1                      0x1747C5
#define ST_RVA_FishSite2                      0x174CA2
#define ST_RVA_g_fishing_pendingCatchSlot     0xE95D30   /* 28-byte item record */
#define ST_RVA_MonsterFarm_RegisterTamed      0x1E3080
#define ST_RVA_TameSite                       0x1F145D   /* in MonsterFarm_OnTameSuccessQueueEvent */
#define ST_RVA_Crop_BumpStats                 0x186100
#define ST_RVA_HarvestSite                    0x189DA1   /* Tile_ResolvePickupAndAwardItem_FishingAndGeneric, player branch */
#define ST_RVA_SceneActionTable               0x4DB790
#define ST_OP_COMPLETE_QUEST                  525
#define ST_RVA_Quest_OnComplete               0x218060
#define ST_RVA_Npc_GetCurrentQuestId          0x1EC4C0
#define ST_RVA_Inventory_SumPageGoldValue     0x45B70
#define ST_RVA_Item_ComputeStackGoldValue     0x454A0
#define ST_RVA_Player_DeathTickCallback       0x17A440
#define ST_RVA_g_itemDatabase                 0xE6EED0   /* -> pages: +8 * index; 9 = the shipping bin */

#define ST_CTX_REWARD_RECORD  0x88    /* scene context +0x88: the request's reward record (Quest_OnComplete) */
#define ST_A_TASK             0x000   /* actor -> Task_t */
#define ST_T_TICK             0x38    /* Task_t +0x38: the state tick */
#define ST_GSF_SCREEN         0x800u  /* g_globalGameStateFlags: a menu / box screen is up (World_FireTrigger) */
#define ST_BIN_PAGE           9
#define ST_PAGE_HDR           24      /* page header, then 48-byte slots (mp.c's payload code) */
#define ST_SLOT               48
#define ST_BIN_SLOTS          300
#define ST_SEND_MIN_FRAMES    120     /* a changed summary goes out at most every 2 s */
#define ST_SEND_EVERY_FRAMES  600     /* and every 10 s anyway (a player who joined later learns it) */

typedef void     (__fastcall *CraftXpFn)(uint64_t skill, uint64_t full, void *s1, void *s2, void *s3, void *s4, void *s5, void *s6, void *recipe);
typedef uint64_t (__fastcall *VoidFn)(void);
typedef uint8_t  (__fastcall *TameFn)(void *actor, uint16_t affinity);
typedef uint64_t (__fastcall *BumpFn)(void *map, void *tile, uint64_t merge);
typedef char     (__fastcall *OpFn)(void *ctx, void *vm);
typedef uint16_t (__fastcall *QuestIdFn)(uint16_t npc);
typedef uint64_t (__fastcall *PageGoldFn)(void *page);
typedef uint64_t (__fastcall *StackGoldFn)(const void *rec, uint8_t unit, uint8_t alt);

static const struct { uint32_t rva; uint8_t b[10]; const char *name; } k_sig[] = {
    { ST_RVA_Crafting_AwardCraftXP,      {0x48,0x89,0x74,0x24,0x18,0x57,0x48,0x83,0xEC,0x20}, "Crafting_AwardCraftXP" },
    { ST_RVA_Fishing_FinalizeCatch,      {0x48,0x81,0xEC,0x98,0x00,0x00,0x00,0x48,0x8B,0x05}, "Fishing_FinalizeCatch" },
    { ST_RVA_MonsterFarm_RegisterTamed,  {0x40,0x56,0x41,0x57,0x48,0x81,0xEC,0xA8,0x00,0x00}, "MonsterFarm_RegisterTamedMonster" },
    { ST_RVA_Crop_BumpStats,             {0x40,0x53,0x57,0x41,0x56,0x41,0x57,0x48,0x83,0xEC}, "Crop_BumpStatsAndRollHarvestDropAndNpcEvent" },
    { ST_RVA_Quest_OnComplete,           {0x40,0x53,0x56,0x57,0x48,0x83,0xEC,0x30,0x48,0x8B}, "Quest_OnComplete" },
    { ST_RVA_Npc_GetCurrentQuestId,      {0x40,0x53,0x48,0x83,0xEC,0x30,0x44,0x0F,0xB7,0xC9}, "Npc_GetCurrentQuestId" },
    { ST_RVA_Inventory_SumPageGoldValue, {0x40,0x53,0x57,0x41,0x57,0x48,0x83,0xEC,0x30,0x48}, "Inventory_SumPageGoldValue" },
    { ST_RVA_Item_ComputeStackGoldValue, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10}, "Item_ComputeStackGoldValue" },
};
enum { SG_CRAFT, SG_FISH, SG_TAME, SG_BUMP, SG_QUEST, SG_QID, SG_PAGEGOLD, SG_STACKGOLD, SG_N };

static CRITICAL_SECTION s_cs;         /* the book: sessrep reads it from any thread */
static int      s_ready, s_off;
static StBook   s_book;
static int      s_live;               /* the network is up: count */
static int      s_had;                /* a session ran since the game started */
static int      s_popup;              /* overlay: show the window once */
static DWORD    s_start;              /* GetTickCount at the session's start */
static DWORD    s_secT;               /* the last whole second counted */
static uint32_t s_frame, s_sentAt, s_sentHash;
static int      s_okSig[SG_N], s_okCraft, s_okFish, s_okTame, s_okHarvest, s_okQuest;
static CraftXpFn s_origCraft;
static OpFn     s_origQuest;
/* polls */
static int      s_hpValid, s_hp, s_hpMax, s_wasFaint;
static int      s_binOpen, s_binMine;
static uint32_t s_binU0;
static uint64_t s_binG0;

static void add(int k, uint32_t n)
{
    if (!s_live || !n) return;
    EnterCriticalSection(&s_cs);
    st_add(&s_book, k, n);
    LeaveCriticalSection(&s_cs);
}

/* ------------------------------------------------------------------ hooks */

static void __fastcall craft_hook(uint64_t skill, uint64_t full, void *s1, void *s2, void *s3, void *s4, void *s5, void *s6, void *recipe)
{
    s_origCraft(skill, full, s1, s2, s3, s4, s5, s6, recipe);
    if ((uint8_t)full) {
        uint16_t sk = (uint16_t)skill;
        if (sk == 17) add(ST_COOKED, 1);
        else if (sk >= 18 && sk <= 20) add(ST_CRAFTED, 1);
    }
}

static uint64_t __fastcall fish_hook(void)
{
    uint64_t r = ((VoidFn)RF4(ST_RVA_Fishing_FinalizeCatch))();
    uint16_t id = RF4V(uint16_t, ST_RVA_g_fishing_pendingCatchSlot);
    if (id >= 0x800) {
        id &= 0x7FF;
        if (id >= 985 && id <= 1019) add(ST_FISH, 1);
    }
    return r;
}

static uint8_t __fastcall tame_hook(void *actor, uint16_t affinity)
{
    uint8_t r = ((TameFn)RF4(ST_RVA_MonsterFarm_RegisterTamed))(actor, affinity);
    if (r == 2) add(ST_TAMED, 1);
    return r;
}

static uint64_t __fastcall harvest_hook(void *map, void *tile, uint64_t merge)
{
    uint64_t r = ((BumpFn)RF4(ST_RVA_Crop_BumpStats))(map, tile, merge);
    add(ST_HARVESTS, 1);
    return r;
}

static char __fastcall quest_hook(void *ctx, void *vm)
{
    uint16_t qid = 0;
    char r;
    if (s_live && ctx && s_okSig[SG_QID]) {
        __try {
            const uint8_t *rec = *(const uint8_t **)((const uint8_t *)ctx + ST_CTX_REWARD_RECORD);
            qid = ((QuestIdFn)RF4(ST_RVA_Npc_GetCurrentQuestId))(rec ? *(const uint16_t *)(rec + 10) : 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) { qid = 0; }
    }
    r = s_origQuest(ctx, vm);
    if (qid && ctx && *(void **)((uint8_t *)ctx + ST_CTX_REWARD_RECORD)) add(ST_REQUESTS, 1);
    return r;
}

static uint32_t rec_gold(const uint8_t *rec)
{
    uint32_t g = 0;
    int u, n = *(const uint16_t *)rec >> 11;
    if (!s_okSig[SG_STACKGOLD]) return 0;
    for (u = 0; u < n && u < 31; u++) g += (uint32_t)((StackGoldFn)RF4(ST_RVA_Item_ComputeStackGoldValue))(rec, (uint8_t)u, 0);
    return g;
}

void stats_on_ship_item(const uint8_t *rec, int sign)
{
    uint32_t u, g;
    if (!s_ready || !s_live || !rec) return;
    __try {
        u = *(const uint16_t *)rec >= 0x800 && (*(const uint16_t *)rec & 0x7FF) ? *(const uint16_t *)rec >> 11 : 0;
        g = u ? rec_gold(rec) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (!u) return;
    EnterCriticalSection(&s_cs);
    if (sign >= 0) { st_add(&s_book, ST_SHIP_ITEMS, u); st_add(&s_book, ST_SHIP_GOLD, g); }
    else if (s_book.me >= 0) {   /* given back (the host refused it): take it off again */
        uint32_t *v = s_book.p[s_book.me].v;
        v[ST_SHIP_ITEMS] = v[ST_SHIP_ITEMS] > u ? v[ST_SHIP_ITEMS] - u : 0;
        v[ST_SHIP_GOLD] = v[ST_SHIP_GOLD] > g ? v[ST_SHIP_GOLD] - g : 0;
    }
    LeaveCriticalSection(&s_cs);
}

void stats_on_defeat(int boss)
{
    if (!s_ready) return;
    add(ST_DEFEATS, 1);
    if (boss) add(ST_BOSSES, 1);
}

void stats_on_damage_dealt(int32_t hp)
{
    if (s_ready && hp > 0) add(ST_DMG_DEALT, (uint32_t)hp);
}

/* ------------------------------------------------------------------ install */

static int thunk_to(void *dest, uint8_t **out)
{
    uint8_t *t = exec_alloc(16);
    if (!t) return 0;
    t[0] = 0xFF; t[1] = 0x25; *(uint32_t *)(t + 2) = 0;   /* jmp [rip+0] */
    *(uint64_t *)(t + 6) = (uint64_t)(uintptr_t)dest;
    *out = t;
    return 1;
}

void stats_install(void)
{
    int i;
    if (s_ready) return;
    InitializeCriticalSection(&s_cs);
    st_reset(&s_book, -1);
    s_ready = 1;
    for (i = 0; i < SG_N; i++) {
        s_okSig[i] = !memcmp(RF4(k_sig[i].rva), k_sig[i].b, sizeof k_sig[i].b);
        if (!s_okSig[i]) mp_log("stats: %s at +%X has unexpected bytes; its count stays 0", k_sig[i].name, k_sig[i].rva);
    }
    if (s_okSig[SG_CRAFT]) {   /* the descriptor's pointer: lea rax, [rip+X] -> the thunk (rel32 reach: exec_alloc) */
        static const uint8_t old[7] = { 0x48, 0x8D, 0x05, 0x71, 0xF4, 0xFC, 0xFF };
        uint8_t with[7], *t;
        if (thunk_to((void *)craft_hook, &t)) {
            int32_t rel = (int32_t)(t - ((uint8_t *)RF4(ST_RVA_CraftXpLea) + 7));
            memcpy(with, old, 3);
            memcpy(with + 3, &rel, 4);
            s_origCraft = (CraftXpFn)RF4(ST_RVA_Crafting_AwardCraftXP);
            s_okCraft = patch_bytes(ST_RVA_CraftXpLea, old, with, 7, "craft XP pointer (stats)");
        }
    }
    if (s_okSig[SG_FISH])
        s_okFish = hook_call(ST_RVA_FishSite1, ST_RVA_Fishing_FinalizeCatch, (void *)fish_hook)
                 + hook_call(ST_RVA_FishSite2, ST_RVA_Fishing_FinalizeCatch, (void *)fish_hook);
    if (s_okSig[SG_TAME]) s_okTame = hook_call(ST_RVA_TameSite, ST_RVA_MonsterFarm_RegisterTamed, (void *)tame_hook);
    if (s_okSig[SG_BUMP]) s_okHarvest = hook_call(ST_RVA_HarvestSite, ST_RVA_Crop_BumpStats, (void *)harvest_hook);
    if (s_okSig[SG_QUEST]) {
        uint64_t expect = (uint64_t)(uintptr_t)RF4(ST_RVA_Quest_OnComplete), with = (uint64_t)(uintptr_t)quest_hook;
        s_origQuest = (OpFn)RF4(ST_RVA_Quest_OnComplete);
        s_okQuest = patch_bytes(ST_RVA_SceneActionTable + 8u * ST_OP_COMPLETE_QUEST, (const uint8_t *)&expect,
                                (const uint8_t *)&with, 8, "script op 525 handler (stats)");
    }
    mp_log("stats: installed (crafting %d, fishing %d/2, taming %d, harvest %d, requests %d)", s_okCraft, s_okFish, s_okTame,
           s_okHarvest, s_okQuest);
}

/* ------------------------------------------------------------------ polls */

static uint8_t *bin_page(void)
{
    uint8_t *db = RF4V(uint8_t *, ST_RVA_g_itemDatabase);
    return db ? *(uint8_t **)(db + 8 * ST_BIN_PAGE) : NULL;
}

static void bin_read(uint32_t *units, uint64_t *gold)
{
    uint8_t *page = bin_page();
    *units = 0; *gold = 0;
    if (!page) return;
    *units = st_units(page + ST_PAGE_HDR, ST_BIN_SLOTS, ST_SLOT);
    if (s_okSig[SG_PAGEGOLD]) *gold = ((PageGoldFn)RF4(ST_RVA_Inventory_SumPageGoldValue))(page);
}

static void poll_body(void)
{
    uint32_t gsf = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    uint8_t *me = RF4V(uint8_t *, RVA_g_playerActor);
    HudVitals v;
    /* damage taken: HP drops while HP max stays (an unequip that lowers the max is no damage) */
    if (hud_capture_vitals(&v) && v.hp_max > 0) {
        if (s_hpValid && v.hp_max == s_hpMax && v.hp < s_hp) add(ST_DMG_TAKEN, (uint32_t)(s_hp - (v.hp > 0 ? v.hp : 0)));
        s_hp = v.hp; s_hpMax = v.hp_max; s_hpValid = 1;
    } else s_hpValid = 0;
    /* faints: the player's state tick becomes Player_DeathTickCallback */
    {
        uint8_t *task = me ? *(uint8_t **)(me + ST_A_TASK) : NULL;
        int faint = task && *(void **)(task + ST_T_TICK) == RF4(ST_RVA_Player_DeathTickCallback);
        if (faint && !s_wasFaint) { add(ST_FAINTS, 1); mp_log("stats: this player fainted"); }
        s_wasFaint = faint;
    }
    /* the shipping bin around one screen */
    if ((gsf & ST_GSF_SCREEN) && !s_binOpen) {
        s_binOpen = 1;
        s_binMine = 0;
        bin_read(&s_binU0, &s_binG0);
    }
    if (s_binOpen && (!options_get(OPT_SHARED_BIN) || (locks_held() & LK_BIT(LK_SHIPPING)))) s_binMine = 1;
    if (!(gsf & ST_GSF_SCREEN) && s_binOpen) {
        uint32_t u1, du, dg;
        uint64_t g1;
        s_binOpen = 0;
        if (s_binMine) {
            bin_read(&u1, &g1);
            st_bin_diff(s_binU0, s_binG0, u1, g1, &du, &dg);
            if (du) { add(ST_SHIP_ITEMS, du); add(ST_SHIP_GOLD, dg); mp_log("stats: %u item(s) into the shipping bin (%u G)", du, dg); }
        }
    }
}

static uint32_t own_hash(void)
{
    uint32_t h = 2166136261u;
    int k;
    if (s_book.me < 0) return 0;
    for (k = 0; k < ST_N; k++) { h ^= s_book.p[s_book.me].v[k]; h *= 16777619u; }
    return h;
}

static void send_now(void)
{
    MsgStats m;
    int len;
    EnterCriticalSection(&s_cs);
    len = st_pack(&s_book, M_STATS, &m);
    s_sentHash = own_hash();
    LeaveCriticalSection(&s_cs);
    if (m.from < ST_PLAYERS) mp_stats_send(&m, len);
    s_sentAt = s_frame;
}

static void frame_body(int netUp)
{
    int i, me;
    s_frame++;
    if (netUp && !s_live) {   /* a session starts: a fresh book */
        EnterCriticalSection(&s_cs);
        st_reset(&s_book, mp_player_index());
        LeaveCriticalSection(&s_cs);
        s_live = 1;
        s_had = 1;
        s_start = s_secT = GetTickCount();
        s_hpValid = 0; s_binOpen = 0; s_wasFaint = 0;
        s_sentAt = s_frame - ST_SEND_EVERY_FRAMES;
        mp_log("stats: session started (player %d)", mp_player_index() + 1);
    } else if (!netUp && s_live) {   /* it ended here: keep the numbers, maybe show them */
        EnterCriticalSection(&s_cs);
        st_end(&s_book);
        LeaveCriticalSection(&s_cs);
        s_live = 0;
        if (options_get(OPT_SHOW_SESSION_STATS)) s_popup = 1;
        mp_log("stats: session ended");
    }
    if (!s_live) return;
    me = mp_player_index();
    {
        DWORD now = GetTickCount();
        uint32_t secs = (now - s_secT) / 1000;
        if (secs) { add(ST_SECONDS, secs); s_secT += secs * 1000; }
    }
    if (s_frame % 30 == 0) {
        char row[160];
        EnterCriticalSection(&s_cs);
        st_set_me(&s_book, me);
        for (i = 0; i < ST_PLAYERS; i++) {
            int present = i == me || mp_player_row(i, row, sizeof row);
            st_player(&s_book, i, present, i == me ? hud_local_name() : hud_player_name(i));
        }
        LeaveCriticalSection(&s_cs);
    }
    poll_body();
    if (s_frame - s_sentAt >= ST_SEND_EVERY_FRAMES || (s_frame - s_sentAt >= ST_SEND_MIN_FRAMES && own_hash() != s_sentHash))
        send_now();
}

void stats_frame(int netUp)
{
    if (!s_ready || s_off) return;
    __try { frame_body(netUp); }
    __except (mp_fault_filter(GetExceptionInformation(), "stats", "the session stats", "no more counting this run")) { s_off = 1; s_live = 0; }
}

void stats_on_message(int from, const uint8_t *msg, int len)
{
    int who;
    if (!s_ready || !s_live) return;
    EnterCriticalSection(&s_cs);
    who = st_unpack(&s_book, msg, len, from);
    LeaveCriticalSection(&s_cs);
    (void)who;
}

/* ------------------------------------------------------------------ the window, sessrep */

int stats_have(void)      { return s_ready && s_had; }
int stats_running(void)   { return s_live; }
int stats_rows(void)      { return ST_N; }
const char *stats_label(int k) { return k >= 0 && k < ST_N ? k_stLabel[k] : ""; }

int stats_take_popup(void)
{
    if (!s_popup) return 0;
    s_popup = 0;
    return 1;
}

int stats_columns(int *idx)
{
    int n;
    if (!s_ready) return 0;
    EnterCriticalSection(&s_cs);
    n = st_columns(&s_book, idx);
    LeaveCriticalSection(&s_cs);
    return n;
}

void stats_header(int player, char *buf, int n)
{
    if (!s_ready) { if (n > 0) buf[0] = 0; return; }
    EnterCriticalSection(&s_cs);
    st_header(&s_book, player, buf, n);
    LeaveCriticalSection(&s_cs);
}

void stats_cell(int player, int k, char *buf, int n)
{
    if (!s_ready) { if (n > 0) buf[0] = 0; return; }
    EnterCriticalSection(&s_cs);
    st_cell(&s_book, player, k, buf, n);
    LeaveCriticalSection(&s_cs);
}

int stats_format_lines(char *buf, int n, uint32_t since_tick)
{
    int len;
    if (n > 0) buf[0] = 0;
    /* the record opens in the same frame as the session (sessrep_frame runs right after stats_frame) or
     * earlier (a failed join that later connected); a session that started well before it is an older one */
    if (!s_ready || !s_had || (int32_t)(s_start + 2000u - since_tick) < 0) return 0;
    EnterCriticalSection(&s_cs);
    len = st_format_lines(&s_book, buf, n);
    LeaveCriticalSection(&s_cs);
    return len;
}
