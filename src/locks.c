/* Per-container locks against item duplication (DESIGN.md section 9).
 *
 * Every hook here runs on the game thread. RVAs were read from the RF4S.exe IDB (2026-10-20);
 * every site is byte-checked before it is written (hook_call / patch_bytes refuse otherwise). */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "locks.h"
#include "events.h"
#include "hud.h"
#include "options.h"
#include "state_sync.h"
#include "stats.h"
#include "netguard.h"

/* ------------------------------------------------------------------ RF4S.exe addresses */

/* g_sceneActionHandlerTable: 702 x ScriptVMOpFn, indexed by the full opcode. The dispatcher
 * (SceneAction_DispatchTableWithCleanup +0x1F4AC0) tail-jumps to the slot with rcx =
 * &g_currentSceneContext, rdx = vm. A handler returns 1 = "not done, run me again next frame",
 * 0 = done (the script moves on). */
#define RVA_SceneActionTable            0x4DB790
#define OP_OPEN_MENU                    375   /* Script_VMOp_TriggerWorldInteractionAction */
#define OP_CAL_MENU                     376   /* Script_VMOp_BeginCalendarContextualInteraction */
#define OP_TAKE_ANY                     428   /* Script_VMOp_TakeItemFromAnyContainer */
#define RVA_Op_OpenMenu                 0x211AF0
#define RVA_Op_CalMenu                  0x211C20
#define RVA_Op_TakeAny                  0x20FEC0
#define CTX_MENU_ID                     25    /* g_currentSceneContext +25: pending OpenMenu id (u8) */
#define CTX_OP_STATE                    56    /* +56 low 3 bits: 0 = op 375/376 not yet dispatched */
/* op 659 MyShopAction = SakuraEvent_DispatchAction (+0x21E560): the Shop Box sales of 27 villager
 * scenes. Sub-op (arg 1) 1 picks a random sellable slot of the shop box (page 10) into ctx +392 and
 * returns its item id in vm +64 (0 = nothing: the scene says it wants nothing and ends); 2 / 8 price
 * and haggle; 7 adds the price to g_playerGold, takes the quantity from that slot and clears ctx +392.
 * The child branch of sub-op 1 (char 22/23 after the arg 2 27..47 -> actor char mapping) does not
 * touch the box. The handler always returns 0. */
#define OP_MYSHOP                       659
#define RVA_Op_MyShop                   0x21E560
#define CTX_ACTOR                       32    /* +32: the talking villager's actor (char id u16 at +8) */
#define CTX_SHOP_PICK                   392   /* +392: the shop-box slot sub-op 1 picked */
#define VM_RESULT                       64    /* vm +64: the op's result (reg0) */

#define RVA_Inventory_CollectAllPages   0x48900
#define RVA_Inventory_AddItemToPage     0x46640
#define RVA_Item_PackSlotFields         0x41C10
#define RVA_Toast_SpawnInstantMessage   0x4BF20

/* every E8 call of Inventory_CollectAllPages (all 13 in the exe) */
static const uint32_t k_collectSites[] = {
    0x47521,   /* Inventory_TrySwapOrMoveSlot: bag-full fallback when unequipping */
    0x477A5,   /* Crafting_OnExit_ReturnGridSlotsToInventory */
    0x54AC3,   /* CookingMenu_TickFrame_HandleModeCycleAndDevAutoIngredients */
    0x55382,   /* Recipe_RefreshIngredientCheck */
    0x702CF,   /* craft station list builder (sub +0x6FF70) */
    0x72B36,   /* CraftStationMenu_Tick */
    0x73CC1,   /* CraftMenu_IngredientCellCursorHitTest_cb */
    0x73DCB,   /* CraftMenu_BuildIngredientGridPage (the container tabs) */
    0x757D3,   /* CraftStationMenu_scriptfn_9 */
    0x77E90,   /* rf4SynthesisPaletteBy6_Step11_AutoFillIngredientSlots */
    0x78342, 0x78835, 0x79350,   /* rf4SynthesisPaletteBy6_Step27_TickIngredientsAndRpCost */
};
/* Item_UseOrGiveToActor (+0x1F9BD0): the held item thrown at a container object */
static const uint32_t k_depositSites[] = {
    0x1F9E2D,  /* shipping bin (char 2430) */
    0x1FA06A,  /* shop box (2428) */
    0x1FA117,  /* storage chest (2429) */
    0x1FA177,  /* fridge (2414/2415) */
    0x1FA22A,  /* tool box / wardrobe / bookshelf / weapon rack (0x96D/0x955/0x94F/0x945), page in rdx */
};

typedef char     (__fastcall *OpFn)(void *ctx, void *vm);
typedef uint64_t (__fastcall *CollectFn)(void **pages);
typedef char     (__fastcall *AddItemFn)(uint8_t *slot, void *page);
typedef void     (__fastcall *PackSlotFn)(uint8_t *slot, uint32_t itemId, uint32_t level, uint32_t flags5);
typedef void    *(__fastcall *ToastFn)(void *parent, char altVtbl, float x, float y, int color,
                                       const char *msg, int p7, int numA, int numB);

/* ------------------------------------------------------------------ tuning */

#define LOCK_TIMEOUT        180   /* frames without a reply: refuse (host unreachable) */
#define RELEASE_DELAY       10    /* frames between the last write and the release (> the 6-frame delta period) */
#define GRANT_DELAY         10    /* host: frames before a grant goes out (its latest deltas go first) */
#define MENU_CLOSED_FRAMES  10    /* field-menu flag clear this long = the container screen is gone */
#define OPEN_GIVEUP         600   /* a granted open that never reached the menu */
#define REPLY_UNUSED        120   /* a grant nobody picked up (the script went away) */
#define TAKE_RETRY          30    /* op 428 re-asks this often while refused */
#define MAX_DEPOSITS        128
#define SALE_IDLE_FRAMES    10    /* no scene this long = the villager's Shop Box sale is over */

#define CRAFT_MASK  (LK_BIT(LK_FRIDGE) | LK_BIT(LK_STORAGE) | LK_BIT(LK_WEAPONS) | LK_BIT(LK_WARDROBE) | LK_BIT(LK_TOOLS))
#define TAKE_MASK   ((uint16_t)(LK_ALL & ~LK_BIT(LK_SHOPBOX)))   /* what op 428 scans */

/* ------------------------------------------------------------------ state */

enum { AQ_WAIT, AQ_GRANTED, AQ_DENIED };
enum { RQ_IDLE, RQ_WAIT, RQ_DONE };
enum { MS_NONE, MS_OPENING, MS_MENU };

static int      s_installed;
static int      s_toastOn;
static uint32_t s_lastToast;

/* this PC (host and guest) */
static uint16_t s_held;                  /* granted to this PC and not yet released */
static uint16_t s_relMask;               /* release scheduled ... */
static uint32_t s_relAt;                 /* ... at this frame */
static struct { int state; uint8_t seq; uint8_t op; uint16_t mask, granted; uint32_t t; } s_req;
static struct { int phase; int id; uint16_t mask; uint32_t t; int saw; int clear; } s_menu;
static uint32_t s_takeRetryAt;
static int      s_takeNoticed;
static uint16_t s_paused;                /* boxes whose sync region is paused for a resync (pause_tick) */
static struct { int on; int clear; } s_sale;   /* a villager's Shop Box sale holds the shop box (myshop_hook) */

/* host only */
static int8_t   s_owner[16];             /* page index -> player (0 = host, 1..3 guests), -1 free */
static struct { int peer; MsgLockReply r; uint32_t at; int used; } s_replies[8];
static struct { uint8_t c, from; uint8_t item[28]; } s_dep[MAX_DEPOSITS];
static int      s_depN;

/* test knobs (RF4MP_LOCKTEST="busy=0x10,frames=900,delay=20"), for mode=local */
static uint16_t s_testBusy;
static uint32_t s_testFrames, s_testDelay, s_testStart;
static int      s_testArmed;
static struct { uint8_t seq; uint16_t mask, granted; uint32_t at; int used; } s_selfReply;

static OpFn      s_origOpen, s_origCal, s_origTake, s_origShop;
static CollectFn s_origCollect;
static AddItemFn s_origAdd;

/* ------------------------------------------------------------------ helpers */

static uint32_t now(void) { return mp_tick(); }
static int      elapsed(uint32_t since, uint32_t n) { return (uint32_t)(now() - since) >= n; }
static int      due(uint32_t at) { return (int32_t)(now() - at) >= 0; }
/* someone else shares the world (the busy= test knob pretends so in mode=local) */
static int      others(void) { return mp_session_running() || (s_testBusy && mp_is_host()); }
static int      active(void) { return mp_is_host() || others(); }   /* the host keeps its table even alone */

int mp_world_ready(void);   /* mp.c */
int mp_local_scene(int talkToo);
int mp_guest_link_up(void);
int mp_guest_in_host_world(void);
/* Guest in the host's world, connected, not synced yet (its join or a resync): the full snapshot on
 * its way replaces every box here, so a box edited now would lose the change (an item taken out stays
 * in the bag and comes back in the box). Boxes it does not hold stay hidden and closed, deposits go to
 * the host, quest takes wait; a box it already holds stays its and keeps its edits (pause_tick). */
static int      resyncing(void) { return !mp_is_host() && !mp_session_running() && mp_guest_link_up() && mp_guest_in_host_world(); }
static uint8_t *item_db(void) { return RF4V(uint8_t *, RVA_g_itemDatabase); }
static void    *page_of(int c)
{
    uint8_t *db = item_db();
    return db ? *(void **)(db + 8 * c) : NULL;
}
static int container_of(const void *page)
{
    int c;
    if (!page) return -1;
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++) if (page_of(c) == page) return c;
    return -1;
}
static int item_count(const uint8_t *slot) { return *(const uint16_t *)slot >> 11; }

static void toast(const char *msg)
{
    void *parent;
    mp_log("locks: %s", msg);
    hud_toast(msg);   /* the overlay's toast line; the game's own pop-up below is opt-in */
    if (!s_toastOn || (s_lastToast && !elapsed(s_lastToast, 90))) return;
    if (!(parent = RF4V(void *, RVA_g_gameMainTask))) return;
    s_lastToast = now() | 1;
    /* same arguments as the game's own call in rf4ShipmentReport_Tick: alt vtable, x 0, y 64 */
    ((ToastFn)RF4(RVA_Toast_SpawnInstantMessage))(parent, 1, 0.0f, 64.0f, 0, msg, 0, 0, 0);
}

/* Read script argument k (1 = the token at idx-3, 2 = idx-5), exactly like ops 375/376 do. */
static int vm_arg(const uint8_t *vm, int k, int *out)
{
    uint32_t n, cnt;
    const uint32_t *arr;
    if (!vm || !(n = *(const uint32_t *)(vm + 52))) return 0;
    if (!(arr = *(const uint32_t *const *)(vm + 40))) return 0;
    cnt = arr[n - 1];
    if (cnt < (uint32_t)k || n < 2 * cnt + 1) return 0;
    *out = (int)arr[n - 1 - 2 * k];
    return 1;
}

/* Containers that are each player's own right now (option "shared shipping bin" off): never locked,
 * deposits go straight in. */
static uint16_t private_mask(void) { return options_get(OPT_SHARED_BIN) ? 0 : LK_BIT(LK_SHIPPING); }

/* OpenMenu id (docs/21 table, cross-checked with World_DispatchInteractionEvent +0x1F75B0) -> boxes */
static uint16_t mask_for_menu(int id, int *any)
{
    *any = 0;
    switch (id) {
    case 23: return LK_BIT(LK_FRIDGE);      /* Trigger_ScriptAction_01 -> rf4Storage, right page 3 */
    case 12: return LK_BIT(LK_STORAGE);     /* _02 -> page 4 */
    case 45: return LK_BIT(LK_BOOKSHELF);   /* _03 -> page 5 (rune page on the left) */
    case 54: return LK_BIT(LK_WEAPONS);     /* _04 -> page 6 */
    case 55: return LK_BIT(LK_WARDROBE);    /* _05 -> page 7 */
    case 56: return LK_BIT(LK_TOOLS);       /* _06 -> page 8 */
    case 53: return (uint16_t)(LK_BIT(LK_SHIPPING) & ~private_mask());    /* _07 -> page 9 */
    case 74: return LK_BIT(LK_SHOPBOX);     /* _08 -> page 10 */
    }
    /* craft stations (actions 32..55, CraftStationMenuTask): ingredients come from every box
     * Inventory_CollectAllPages lists. Take whichever are free; the rest are hidden. */
    if (id == 14 || (id >= 16 && id <= 22) || (id >= 58 && id <= 73)) { *any = 1; return CRAFT_MASK; }
    return 0;
}

/* ------------------------------------------------------------------ host: the table */

static void send_reply(int peer, uint8_t seq, uint16_t mask, uint16_t granted, uint32_t delay)
{
    int i;
    MsgLockReply r;
    r.type = M_LOCKREPLY; r.seq = seq; r.mask = mask; r.granted = granted;
    if (delay) for (i = 0; i < 8; i++) if (!s_replies[i].used) {
        s_replies[i].used = 1; s_replies[i].peer = peer; s_replies[i].r = r; s_replies[i].at = now() + delay;
        return;
    }
    mp_lock_send(peer, &r, sizeof r);
}

static void host_release(int player, uint16_t mask)
{
    int c;
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++)
        if ((mask & LK_BIT(c)) && s_owner[c] == player) s_owner[c] = -1;
}

void locks_host_handle(int player, uint16_t mask, int op, uint16_t *granted)
{
    uint16_t ok = 0;
    int c;
    mask &= LK_ALL;
    if (granted) *granted = 0;
    if (op == LK_RELEASE) { host_release(player, mask); return; }
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++)
        if ((mask & LK_BIT(c)) && (s_owner[c] < 0 || s_owner[c] == player)) ok |= LK_BIT(c);
    if (op == LK_ACQUIRE && ok != mask) ok = 0;
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++) if (ok & LK_BIT(c)) s_owner[c] = (int8_t)player;
    if (granted) *granted = ok;
}

/* ------------------------------------------------------------------ this PC: requests */

static void send_release(uint16_t mask)
{
    mask &= s_held;
    if (!mask) return;
    s_held &= (uint16_t)~mask;
    if (mp_is_host()) host_release(0, mask);
    else {   /* also while resyncing: the host still has us in its table (send_to drops it if the net is down) */
        MsgLock m;
        m.type = M_LOCK; m.seq = 0; m.op = LK_RELEASE; m.mask = mask;
        mp_lock_send(0, &m, sizeof m);
    }
}

static void schedule_release(uint16_t mask)
{
    if (!mask) return;
    s_relMask |= mask;
    s_relAt = now() + RELEASE_DELAY;
}

void locks_on_reply(uint8_t seq, uint16_t granted)
{
    if (s_req.state == RQ_WAIT && seq == s_req.seq) {
        s_req.granted = granted;
        s_req.state = RQ_DONE;
        s_req.t = now();
        return;
    }
    /* answer to a request this PC gave up on: hand back what it does not use */
    granted &= (uint16_t)~s_held;
    if (granted) {
        s_held |= granted;
        send_release(granted);
    }
}

/* One step of "get these boxes". Called every frame by the waiting op until it is not AQ_WAIT. */
static int acquire_step(uint16_t need, int op, uint16_t *granted)
{
    *granted = 0;
    if (s_req.state == RQ_DONE && s_req.mask != need) {   /* someone else's result: drop it */
        uint16_t g = (uint16_t)(s_req.granted & ~s_held);
        s_req.state = RQ_IDLE;
        if (g) { s_held |= g; send_release(g); }
    }
    if (s_req.state == RQ_IDLE) {
        MsgLock m;
        s_relMask &= (uint16_t)~need;          /* a lingering release of these is cancelled */
        if ((s_held & need) == need) { *granted = need; return AQ_GRANTED; }
        s_req.state = RQ_WAIT;
        s_req.seq++;
        s_req.op = (uint8_t)op;
        s_req.mask = need;
        s_req.t = now();
        m.type = M_LOCK; m.seq = s_req.seq; m.op = (uint8_t)op; m.mask = need;
        if (mp_is_host()) {
            uint16_t g;
            locks_host_handle(0, need, op, &g);
            if (s_testDelay) {   /* pretend to be a guest: the answer arrives later */
                s_selfReply.used = 1; s_selfReply.seq = m.seq; s_selfReply.mask = need;
                s_selfReply.granted = g; s_selfReply.at = now() + s_testDelay;
            } else locks_on_reply(m.seq, g);
        } else {
            mp_lock_send(0, &m, sizeof m);
        }
    }
    if (s_req.state == RQ_WAIT) {
        if (!elapsed(s_req.t, LOCK_TIMEOUT)) return AQ_WAIT;
        mp_log("locks: no answer from the host for boxes %03X", need);
        s_req.state = RQ_IDLE;   /* a late grant is released by locks_on_reply */
        return AQ_DENIED;
    }
    /* RQ_DONE for this mask */
    s_req.state = RQ_IDLE;
    s_held |= s_req.granted;
    if (op == LK_ACQUIRE && s_req.granted != need) {
        send_release(s_req.granted);
        return AQ_DENIED;
    }
    *granted = s_req.granted;
    return AQ_GRANTED;
}

/* The shop box can be held by a box screen and by a villager's sale at once (a screen opened from the
 * sale's own scene); each release keeps what the other still needs. */
static uint16_t sale_mask(void) { return (uint16_t)(LK_BIT(LK_SHOPBOX) & ~(s_menu.phase != MS_NONE ? s_menu.mask : 0)); }
static void     menu_release(void) { schedule_release((uint16_t)(s_menu.mask & ~(s_sale.on ? LK_BIT(LK_SHOPBOX) : 0))); }

/* ------------------------------------------------------------------ op 375 / 376: container screens */

static char open_now(OpFn orig, void *ctx, void *vm)
{
    char r = orig(ctx, vm);
    if (((uint8_t *)ctx)[CTX_OP_STATE] & 7) {   /* World_DispatchInteractionEvent fired the trigger */
        s_menu.phase = MS_MENU;
        s_menu.t = now();
        s_menu.saw = 0;
        s_menu.clear = 0;
    }
    return r;
}

/* The diary (save screen) is the host's: a guest plays the host's world, and its save menu would
 * write nothing anyway (mp.c). OpenMenu id 1 is World_DispatchInteractionEvent's Trigger_SaveMenu
 * (+0x1F7727); the camp menu's save is Player_OpenMenuByKind(player, 5) (+0x16CEB0) from
 * FMenu_HandleBagButtonPress (+0xDE268). Both are refused on a guest before anything opens. */
#define OPENMENU_SAVE        1
#define RVA_Player_OpenMenuByKind 0x16CEB0
#define SITE_FMENU_OPEN      0xDE268
static void diary_refused(void) { toast("Only the host can write in the diary."); mp_log("locks: diary refused (a guest plays the host's world)"); }
static void __fastcall open_menu_kind_hook(void *player, int kind)
{
    if (kind == 5 && mp_guest_in_host_world()) { diary_refused(); return; }
    if (kind == 5 && !events_save_allowed()) return;   /* host: a guest's event is half done */
    ((void (__fastcall *)(void *, int))RF4(RVA_Player_OpenMenuByKind))(player, kind);
}

static char menu_op(OpFn orig, void *ctx, void *vm, int argk)
{
    int id, any, res;
    uint16_t need, got;
    if ((((uint8_t *)ctx)[CTX_OP_STATE] & 7)) return orig(ctx, vm);
    if (!vm_arg((const uint8_t *)vm, argk, &id)) return orig(ctx, vm);
    id &= 0xFF;
    if (argk == 1 && id == OPENMENU_SAVE && mp_guest_in_host_world()) { diary_refused(); return 0; }   /* op done, nothing opened */
    if (argk == 1 && id == OPENMENU_SAVE && !events_save_allowed()) return 0;
    if (!active() && !resyncing()) return orig(ctx, vm);
    if (!(need = mask_for_menu(id, &any))) return orig(ctx, vm);
    if (s_menu.phase == MS_OPENING && s_menu.id == id) return open_now(orig, ctx, vm);
    if (s_menu.phase != MS_NONE) {   /* an older screen never reported closing: hand it back first */
        menu_release();
        s_menu.phase = MS_NONE;
    }
    if (resyncing()) {   /* no new boxes until the snapshot is in; a craft station opens with the bag only */
        if (!any) { toast("Waiting for the host's world - try again in a moment."); return 0; }
        s_menu.phase = MS_OPENING;
        s_menu.id = id;
        s_menu.mask = 0;
        s_menu.t = now();
        return open_now(orig, ctx, vm);
    }
    res = acquire_step(need, any ? LK_ACQUIRE_ANY : LK_ACQUIRE, &got);
    if (res == AQ_WAIT) return 1;                  /* the script waits; the game keeps running */
    if (res == AQ_DENIED) {
        toast("Someone else is using this.");
        return 0;                                   /* op done, nothing opened */
    }
    if (any && got != need) toast("Some storage is in use by someone else.");
    s_menu.phase = MS_OPENING;
    s_menu.id = id;
    s_menu.mask = got;
    s_menu.t = now();
    return open_now(orig, ctx, vm);
}

static char __fastcall open_menu_hook(void *ctx, void *vm) { return menu_op(s_origOpen, ctx, vm, 1); }
static char __fastcall cal_menu_hook(void *ctx, void *vm)  { return menu_op(s_origCal, ctx, vm, 2); }

/* ------------------------------------------------------------------ op 428: quest item takes */

static char __fastcall take_any_hook(void *ctx, void *vm)
{
    int res;
    uint16_t got;
    char r;
    if (resyncing()) {   /* the boxes here are about to be replaced: wait for the host's */
        if (!s_takeNoticed) { toast("Waiting for the host's world."); s_takeNoticed = 1; }
        return 1;
    }
    if (!others()) { s_takeNoticed = 0; return s_origTake(ctx, vm); }
    if (s_takeRetryAt && !due(s_takeRetryAt)) return 1;
    res = acquire_step(TAKE_MASK, LK_ACQUIRE, &got);
    if (res == AQ_WAIT) return 1;
    if (res == AQ_DENIED) {   /* the op cannot be skipped (the quest would pay without taking): wait */
        if (!s_takeNoticed) { toast("Waiting for someone to close their storage."); s_takeNoticed = 1; }
        s_takeRetryAt = now() + TAKE_RETRY;
        return 1;
    }
    s_takeRetryAt = 0;
    s_takeNoticed = 0;
    r = s_origTake(ctx, vm);
    schedule_release(got);
    return r;
}

/* ------------------------------------------------------------------ op 659: villagers buying from the Shop Box */

/* A villager's purchase runs on whichever PC plays its scene: sub-op 1 picks a slot of this PC's copy
 * of the shop box, sub-op 7 (dialogue and haggling later) takes the items and adds the price to the
 * shared purse. Two PCs selling at once took the same items twice (the box bytes merge host-wins, the
 * gold adds up), so one item was paid twice. Now sub-op 1 first gets the shop box lock, as a box screen
 * does, and the sale keeps it until sub-op 7 has taken the items (or the scene ends without a sale);
 * the release follows the box delta (RELEASE_DELAY), so the next seller picks from the updated box.
 * Refused (the box is open or a villager buys on another PC), or no answer: sub-op 1 finds nothing,
 * which the scenes already handle (the villager wants nothing today). */
static char __fastcall myshop_hook(void *ctx, void *vm)
{
    int sub, who, res;
    uint16_t got;
    uint8_t *actor;
    char r;
    if (!vm_arg((const uint8_t *)vm, 1, &sub)) return s_origShop(ctx, vm);
    if (sub == 7) {
        r = s_origShop(ctx, vm);
        if (s_sale.on) {
            s_sale.on = 0;
            schedule_release(sale_mask());
            mp_log("locks: Shop Box sale done; box released");
        }
        return r;
    }
    if (sub != 1 || (!active() && !resyncing())) return s_origShop(ctx, vm);
    /* the child branch (no box) and a missing actor run as before */
    actor = *(uint8_t **)((uint8_t *)ctx + CTX_ACTOR);
    if (!actor || !vm_arg((const uint8_t *)vm, 2, &who)) return s_origShop(ctx, vm);
    if ((uint16_t)(who - 27) <= 20) who = *(uint16_t *)(actor + 8);
    if ((uint16_t)(who - 22) <= 1) return s_origShop(ctx, vm);
    if (resyncing()) res = AQ_DENIED;   /* the box here is about to be replaced by the snapshot */
    else if ((res = acquire_step(LK_BIT(LK_SHOPBOX), LK_ACQUIRE, &got)) == AQ_WAIT) return 1;   /* the scene waits */
    if (res == AQ_DENIED) {
        *(uint32_t *)((uint8_t *)vm + VM_RESULT) = 0;
        *(void **)((uint8_t *)ctx + CTX_SHOP_PICK) = NULL;
        mp_log("locks: Shop Box in use elsewhere; this villager buys nothing");
        return 0;
    }
    r = s_origShop(ctx, vm);
    if (*(uint32_t *)((uint8_t *)vm + VM_RESULT)) {
        if (!s_sale.on) mp_log("locks: Shop Box held for a villager's purchase (item %u)", *(uint32_t *)((uint8_t *)vm + VM_RESULT));
        s_sale.on = 1;
        s_sale.clear = 0;
    } else if (!s_sale.on) schedule_release(sale_mask());
    return r;
}

/* ------------------------------------------------------------------ CollectAllPages: hide boxes we do not hold */

static uint64_t __fastcall collect_hook(void **pages)
{
    uint64_t r = s_origCollect(pages);
    int n = (int)(r & 0xFFFF), i, k = 0;
    if ((!others() && !resyncing()) || n > 16) return r;
    for (i = 0; i < n; i++) {
        int c = container_of(pages[i]);
        if (c >= LK_FRIDGE && !(s_held & LK_BIT(c))) continue;
        pages[k++] = pages[i];
    }
    for (i = k; i < n && i < 16; i++) pages[i] = NULL;
    return (r & ~(uint64_t)0xFFFF) | (uint64_t)k;
}

/* ------------------------------------------------------------------ deposits (thrown into a box) */

static void accept_all(uint8_t *slot)   /* what Inventory_AddItemToPage leaves on full success */
{
    uint32_t keep = *(uint32_t *)(slot + 24);
    ((PackSlotFn)RF4(RVA_Item_PackSlotFields))(slot, 0, 0, 0);
    *(uint32_t *)(slot + 24) = keep;
}

static void into_own_bag(uint8_t *item, const char *why)
{
    void *bag = page_of(1);
    if (bag && item_count(item)) s_origAdd(item, bag);
    if (item_count(item))
        mp_log("locks: %s: %d x item %u did not fit anywhere and is lost", why, item_count(item),
               *(uint16_t *)item & 0x7FF);
}

/* host: run one deposit now; what does not fit goes back to the depositor */
static void host_apply_deposit(int c, int from, const uint8_t *item)
{
    uint8_t slot[28];
    void *page = page_of(c);
    memcpy(slot, item, sizeof slot);
    if (!page) return;
    s_origAdd(slot, page);
    if (!item_count(slot)) return;
    if (from == 0) into_own_bag(slot, "box full");
    else {
        MsgDeposit m;
        m.type = M_DEPOSITBACK; m.container = (uint8_t)c;
        memcpy(m.item, slot, sizeof m.item);
        mp_lock_send(from, &m, sizeof m);
    }
}

/* Someone else has the box open: the item is not put in (before, it was queued and added when the box
 * closed; the user asked for it to be blocked, 2026-10-21). It goes back to the thrower's bag. */
static void deposit_refused(int c, int from, const uint8_t *item)
{
    uint8_t slot[28];
    memcpy(slot, item, sizeof slot);
    mp_log("locks: player %d threw an item into box %d while player %d has it open; back to the bag", from + 1, c, s_owner[c] + 1);
    if (from == 0) { toast("Someone else is using this."); into_own_bag(slot, "box in use"); }
    else {
        MsgDeposit m;
        m.type = M_DEPOSITBACK; m.container = (uint8_t)(c | DEPOSIT_BUSY);
        memcpy(m.item, slot, sizeof m.item);
        mp_lock_send(from, &m, sizeof m);
    }
}

static void host_deposit(int c, int from, const uint8_t *item)
{
    if (s_owner[c] >= 0 && s_owner[c] != from) { deposit_refused(c, from, item); return; }
    host_apply_deposit(c, from, item);
}

static char __fastcall deposit_hook(uint8_t *slot, void *page)
{
    int c;
    /* stats.c: this player shipped it, unless the host refuses it right here (a guest holds the bin) */
    if (slot && item_count(slot) && container_of(page) == LK_SHIPPING
        && !(mp_is_host() && others() && !(private_mask() & LK_BIT(LK_SHIPPING)) && s_owner[LK_SHIPPING] > 0))
        stats_on_ship_item(slot, 1);
    if (!slot || (!others() && !resyncing()) || (c = container_of(page)) < LK_FRIDGE || !item_count(slot) || (private_mask() & LK_BIT(c)))
        return s_origAdd(slot, page);
    if (mp_is_host()) {
        if (s_owner[c] < 0 || s_owner[c] == 0) return s_origAdd(slot, page);
        host_deposit(c, 0, slot);
    } else {
        MsgDeposit m;
        m.type = M_DEPOSIT; m.container = (uint8_t)c;
        memcpy(m.item, slot, sizeof m.item);
        mp_lock_send(0, &m, sizeof m);
    }
    accept_all(slot);   /* the item leaves the hand; the box contents come back through the region sync */
    return 1;
}

/* ------------------------------------------------------------------ a box held through a resync */

/* A guest that re-syncs with a box screen open (mp.c ML_RESYNC: the host keeps its locks) goes on
 * editing that box, but sends nothing while unsynced, and the full snapshot would then overwrite those
 * edits (the bag keeps what was taken out: duplicated; what was put in: lost). While it resyncs, the
 * sync regions of the boxes it holds are paused (ss_set_region_paused): the full only becomes their
 * baseline and the live box stays as it is. Once synced the pause ends and the box's difference from
 * that baseline goes to the host as an ordinary delta; the host's copy is unchanged meanwhile (the lock
 * is ours), so SS_HOST_WINS takes it. A release of a paused box waits until the pause has ended and the
 * delta has gone out (RELEASE_DELAY > the delta period), so nobody else edits it in between. */
static const char *const k_boxRegion[LK_SHOPBOX + 1] = {
    NULL, NULL, NULL, "fridge", "storage_chest", "bookshelf", "weapon_rack", "wardrobe", "tool_box",
    "shipping_bin", "shop_box",
};

static void set_paused(uint16_t mask, int on)
{
    int c;
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++) if (mask & LK_BIT(c)) {
        int r = ss_region_index(k_boxRegion[c]);
        if (r >= 0) ss_set_region_paused(r, on);
    }
}

static void pause_tick(void)
{
    uint16_t want = resyncing() ? (uint16_t)((s_paused | s_held) & LK_ALL) : 0, off = (uint16_t)(s_paused & ~want), on = (uint16_t)(want & ~s_paused);
    if (on) { set_paused(on, 1); mp_log("locks: resync with boxes %03X open; their edits are kept", on); }
    if (off) {
        set_paused(off, 0);
        if (s_relMask & off) s_relAt = now() + RELEASE_DELAY;   /* the box's delta goes out first */
        mp_log("locks: synced; boxes %03X send their edits", off);
    }
    s_paused = want;
}

/* ------------------------------------------------------------------ messages, tick, lifecycle */

int locks_on_message(int peer, const uint8_t *msg, int len)
{
    if (len < 1) return 0;
    switch (msg[0]) {
    case M_LOCK:
        if (mp_is_host() && peer > 0 && len >= (int)sizeof(MsgLock)) {
            const MsgLock *m = (const MsgLock *)msg;
            uint16_t g;
            locks_host_handle(peer, m->mask, m->op, &g);
            if (m->op != LK_RELEASE) send_reply(peer, m->seq, m->mask, g, g ? GRANT_DELAY : 0);
        }
        return 1;
    case M_LOCKREPLY:
        if (!mp_is_host() && len >= (int)sizeof(MsgLockReply))
            locks_on_reply(((const MsgLockReply *)msg)->seq, ((const MsgLockReply *)msg)->granted);
        return 1;
    case M_DEPOSIT:
        if (mp_is_host() && peer > 0 && len >= (int)sizeof(MsgDeposit)) {
            const MsgDeposit *m = (const MsgDeposit *)msg;
            /* secgame: the slot goes into Inventory_AddItemToPage (+0x46640) on the host: never an id the
             * item tables have no row for (DESIGN.md section 21.2) */
            if (!ng_item_slot_ok(m->item))
                NG_LOG_LIMITED("locks: player %d's deposit holds item id %u (not an item); refused", peer + 1, *(const uint16_t *)m->item & 0x7FF);
            else if (m->container >= LK_FRIDGE && m->container <= LK_SHOPBOX && item_count(m->item))
                host_deposit(m->container, peer, m->item);
        }
        return 1;
    case M_DEPOSITBACK:
        if (!mp_is_host() && len >= (int)sizeof(MsgDeposit)) {
            uint8_t slot[28];
            memcpy(slot, ((const MsgDeposit *)msg)->item, sizeof slot);
            if (!ng_item_slot_ok(slot)) { NG_LOG_LIMITED("locks: a returned deposit holds item id %u (not an item); dropped", *(uint16_t *)slot & 0x7FF); return 1; }
            if (msg[1] & DEPOSIT_BUSY) toast("Someone else is using this.");
            if ((msg[1] & 0x7F) == LK_SHIPPING) stats_on_ship_item(slot, -1);   /* stats.c: not shipped after all */
            mp_log("locks: box %d %s; %d item(s) back to the bag", msg[1] & 0x7F, (msg[1] & DEPOSIT_BUSY) ? "is open on another player's screen" : "was full",
                   item_count(slot));
            into_own_bag(slot, (msg[1] & DEPOSIT_BUSY) ? "box in use" : "box full");
        }
        return 1;
    }
    return 0;
}

void locks_tick(void)
{
    int i;
    if (!s_installed) return;

    /* test knob: a pretend player 3 holds s_testBusy for s_testFrames once a world is loaded */
    if (s_testBusy && mp_is_host() && item_db() && mp_world_ready()) {   /* the item db exists at the title already */
        if (!s_testArmed) {
            s_testArmed = 1; s_testStart = now();
            locks_host_handle(3, s_testBusy, LK_ACQUIRE_ANY, NULL);
            mp_log("locks test: player 3 holds boxes %03X for %u frames", s_testBusy, s_testFrames);
        } else if (s_testArmed == 1 && s_testFrames && elapsed(s_testStart, s_testFrames)) {
            s_testArmed = 2;
            host_release(3, s_testBusy);
            mp_log("locks test: player 3 released boxes %03X", s_testBusy);
        }
    }
    if (s_selfReply.used && due(s_selfReply.at)) {
        s_selfReply.used = 0;
        locks_on_reply(s_selfReply.seq, s_selfReply.granted);
    }

    /* the container screen: GSF 0x800 is set by World_FireTrigger and cleared by
     * Game_TickAfterFadeOutInitTwinFadeInAndInterrupt after the screen's return fade */
    if (s_menu.phase == MS_MENU) {
        if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FIELD_MENU) { s_menu.saw = 1; s_menu.clear = 0; }
        else if (++s_menu.clear >= MENU_CLOSED_FRAMES && (s_menu.saw || elapsed(s_menu.t, OPEN_GIVEUP))) {
            menu_release();
            s_menu.phase = MS_NONE;
        }
    } else if (s_menu.phase == MS_OPENING && elapsed(s_menu.t, OPEN_GIVEUP)) {
        mp_log("locks: box screen %d never opened; releasing", s_menu.id);
        menu_release();
        s_menu.phase = MS_NONE;
    }
    if (s_sale.on) {   /* a sale whose scene ended without sub-op 7 (refused, haggling failed) */
        if (mp_local_scene(1)) s_sale.clear = 0;
        else if (++s_sale.clear >= SALE_IDLE_FRAMES) {
            s_sale.on = 0;
            schedule_release(sale_mask());
            mp_log("locks: villager scene over without a sale; Shop Box released");
        }
    }
    if (s_req.state == RQ_DONE && elapsed(s_req.t, REPLY_UNUSED)) {   /* the script went away */
        uint16_t g = (uint16_t)(s_req.granted & ~s_held);
        s_req.state = RQ_IDLE;
        if (g) { s_held |= g; send_release(g); }
    }
    pause_tick();
    if ((s_relMask & ~s_paused) && due(s_relAt)) {   /* a paused box is released after its resync */
        uint16_t m = (uint16_t)(s_relMask & ~s_paused);
        s_relMask &= s_paused;
        send_release(m);
    }

    if (mp_is_host()) {
        for (i = 0; i < 8; i++)
            if (s_replies[i].used && due(s_replies[i].at)) {
                s_replies[i].used = 0;
                mp_lock_send(s_replies[i].peer, &s_replies[i].r, sizeof s_replies[i].r);
            }
        for (i = 0; i < s_depN; ) {
            if (s_owner[s_dep[i].c] < 0 && item_db()) {
                host_apply_deposit(s_dep[i].c, s_dep[i].from, s_dep[i].item);
                s_dep[i] = s_dep[--s_depN];
            } else i++;
        }
    }
}

void locks_player_left(int peer)
{
    int i;
    if (!mp_is_host() || peer <= 0) return;
    host_release(peer, LK_ALL);
    for (i = 0; i < 8; i++) if (s_replies[i].used && s_replies[i].peer == peer) s_replies[i].used = 0;
    /* its queued deposits stay: the items already left that player's hand */
}

/* M_LOADED from a guest (not a resync: mp.c skips this for ML_RESYNC). At the title (atTitle) its world
 * is gone: everything it held is free. With a world loaded it is a fresh load, which holds nothing
 * here (its M_LOADED -1 at the unload freed it, and the guest's locks_reset forgot it), so what the
 * table still gives that player is a box open on its PC right now, or an acquire whose reply is still
 * queued. Both stay its: freed, another player could open a box the guest still has open (the guest
 * releases only when its screen closes, and its s_held survives a resync). */
void locks_player_reloaded(int peer, int atTitle)
{
    uint16_t kept = 0;
    int c;
    if (!mp_is_host() || peer <= 0) return;
    if (atTitle) { locks_player_left(peer); return; }
    for (c = LK_FRIDGE; c <= LK_SHOPBOX; c++) if (s_owner[c] == peer) kept |= LK_BIT(c);
    if (kept) mp_log("locks: player %d re-syncs holding boxes %03X; they stay its", peer + 1, kept);
}

void locks_reset(void)
{
    int i;
    if (s_depN) mp_log("locks: %d queued deposit(s) dropped with the world", s_depN);
    if (s_paused) { set_paused(s_paused, 0); s_paused = 0; }
    s_held = s_relMask = 0;
    memset(&s_req, 0, sizeof s_req);
    memset(&s_menu, 0, sizeof s_menu);
    memset(&s_sale, 0, sizeof s_sale);
    memset(s_replies, 0, sizeof s_replies);
    memset(&s_selfReply, 0, sizeof s_selfReply);
    s_takeRetryAt = 0;
    s_takeNoticed = 0;
    s_depN = 0;
    for (i = 0; i < 16; i++) s_owner[i] = -1;
    if (s_testArmed == 1) s_testArmed = 0;   /* re-arm the pretend holder for the next world */
}

uint16_t locks_held(void) { return s_held; }

/* ------------------------------------------------------------------ install */

static int patch_slot(int op, uint32_t expectRva, void *hook)
{
    uint64_t expect = (uint64_t)(g_base + expectRva), with = (uint64_t)hook;
    char what[48];
    snprintf(what, sizeof what, "script op %d handler", op);
    return patch_bytes(RVA_SceneActionTable + 8u * (uint32_t)op, (const uint8_t *)&expect,
                       (const uint8_t *)&with, 8, what);
}

static void read_test_knobs(void)
{
    const char *e = getenv("RF4MP_LOCKTEST"), *p;
    const char *t = getenv("RF4MP_LOCKTOAST");
    s_toastOn = t ? atoi(t) != 0 : 0;
    if (!e) return;
    if ((p = strstr(e, "busy="))) s_testBusy = (uint16_t)(strtoul(p + 5, NULL, 0) & LK_ALL);
    if ((p = strstr(e, "frames="))) s_testFrames = (uint32_t)strtoul(p + 7, NULL, 0);
    if ((p = strstr(e, "delay="))) s_testDelay = (uint32_t)strtoul(p + 6, NULL, 0);
    mp_log("locks test knobs: busy %03X frames %u delay %u", s_testBusy, s_testFrames, s_testDelay);
}

void locks_install(void)
{
    int i, ok;
    if (s_installed) return;
    read_test_knobs();
    locks_reset();
    s_origOpen    = (OpFn)RF4(RVA_Op_OpenMenu);
    s_origCal     = (OpFn)RF4(RVA_Op_CalMenu);
    s_origTake    = (OpFn)RF4(RVA_Op_TakeAny);
    s_origShop    = (OpFn)RF4(RVA_Op_MyShop);
    s_origCollect = (CollectFn)RF4(RVA_Inventory_CollectAllPages);
    s_origAdd     = (AddItemFn)RF4(RVA_Inventory_AddItemToPage);

    if (!patch_slot(OP_OPEN_MENU, RVA_Op_OpenMenu, (void *)open_menu_hook))
        mp_log("locks: OpenMenu (op 375) not hooked; container screens are NOT locked");
    if (!patch_slot(OP_CAL_MENU, RVA_Op_CalMenu, (void *)cal_menu_hook))
        mp_log("locks: op 376 not hooked");
    if (!patch_slot(OP_TAKE_ANY, RVA_Op_TakeAny, (void *)take_any_hook))
        mp_log("locks: op 428 not hooked; quest item takes do not wait for open boxes");
    if (!patch_slot(OP_MYSHOP, RVA_Op_MyShop, (void *)myshop_hook))
        mp_log("locks: op 659 not hooked; villagers on two PCs can sell one Shop Box item twice");
    for (i = 0, ok = 0; i < (int)(sizeof k_collectSites / sizeof k_collectSites[0]); i++)
        ok += hook_call(k_collectSites[i], RVA_Inventory_CollectAllPages, (void *)collect_hook);
    if (ok != (int)(sizeof k_collectSites / sizeof k_collectSites[0]))
        mp_log("locks: CollectAllPages hooks %d/%d", ok, (int)(sizeof k_collectSites / sizeof k_collectSites[0]));
    for (i = 0, ok = 0; i < (int)(sizeof k_depositSites / sizeof k_depositSites[0]); i++)
        ok += hook_call(k_depositSites[i], RVA_Inventory_AddItemToPage, (void *)deposit_hook);
    if (ok != (int)(sizeof k_depositSites / sizeof k_depositSites[0]))
        mp_log("locks: deposit hooks %d/%d", ok, (int)(sizeof k_depositSites / sizeof k_depositSites[0]));
    if (!hook_call(SITE_FMENU_OPEN, RVA_Player_OpenMenuByKind, (void *)open_menu_kind_hook))
        mp_log("locks: camp-menu save not hooked; a guest can open the save screen there");
    s_installed = 1;
    mp_log("locks installed (toast %s)", s_toastOn ? "on" : "off");
}
