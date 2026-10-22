/* Guest quick join: on a guest whose host is in its world, Story Mode on the title loads the host's
 * slot at once, with no New/Continue submenu and no slot list. See DESIGN.md section 3 "Quick join".
 *
 * How the game loads a slot from the title (TitleMenu_Tick -> Continue):
 *   World_FireTrigger(Trigger_LoadMenu): a transition task fades out, unloads the title map, sets the
 *   main task's child-busy byte and spawns a task whose init is Trigger_LoadMenu (gsf |= 0x100000,
 *   Menu_OpenSaveLoadMenu(1), gsf |= 0x100008). Bit 0x100000 makes the transition leave title mode.
 *   The player picks a row; SaveLoadMenu_DispatchAction calls rf3BackupLoadJustInit(row + 21), which
 *   reads, checks and applies the file at once (rf3BackupLoadDataBuild -> rf3BackupLoadDataApply).
 *   60 frames later the menu fades to black (FadeTask_Init(1.0, 4, 0)) and sets main work +8 bit 0x10;
 *   SaveLoadMenu_TickClose waits for the fade, clears the child-busy byte and ends itself. The
 *   transition then sees bit 0x10 and runs Game_OnReturnFromCutsceneOrLoad_RelinkAndDispatch, which
 *   (gsf 0x100000 + 0x8) puts the player at the saved place: the normal arrival.
 * Quick join fires the same transition with its own init instead of Trigger_LoadMenu: the same gsf
 * bits and menu-open side effects, then on its first tick the same rf3BackupLoadJustInit call (through
 * mp.c's call-site hook, so the sidecar note runs), the same fade, flag and child-busy release. If
 * the file does not load, it opens the normal load menu instead. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "hud.h"
#include "quickjoin.h"

typedef uint64_t (__fastcall *FireTriggerFn)(void *initFn);
typedef uint64_t (__fastcall *FadeInitFn)(float level, int frames, int arg);
typedef uint64_t (__fastcall *OpenMenuFn16)(uint16_t mode);
typedef uint64_t (__fastcall *RegionLoadFn)(uint64_t region);

static unsigned s_region;     /* the region being loaded (21..40) */
static int      s_bank;
static int      s_stage;      /* the load task: 0 load, 1 wait for the fade, 2 done */
static int      s_installed;

static uint8_t *task_work(uint8_t *task) { return task ? *(uint8_t **)(task + TASK_WORK_BUFFER) : NULL; }
static uint8_t *main_work(void) { return task_work(RF4V(uint8_t *, RVA_g_gameMainTask)); }

int quickjoin_at_title(void)
{
    uint8_t *mw = main_work();
    return (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_TITLE_MODE) && mw && !(*(uint32_t *)(mw + MAINWORK_FLAGS) & 4)
        && !RF4V(void *, RVA_g_saveTaskHandle);
}

int quickjoin_reload_system(void)
{
    uint64_t r;
    if (!RF4V(uint32_t, RVA_g_saveSystemBuffer)) return 1;   /* not read yet: the boot reads the new file itself */
    r = ((RegionLoadFn)RF4(RVA_rf3BackupLoadJustInit))(0);    /* region 0 = rf4_sys.sav (rf3BackupLoadSystemDataBuild) */
    mp_log("quick join: rf4_sys.sav re-read (%s)", (uint16_t)r ? "ok" : "checksum FAILED");
    return (uint16_t)r != 0;
}

static void kill_current_task(void)
{
    uint8_t *t = RF4V(uint8_t *, RVA_g_currentTask);
    if (t) *(uint32_t *)(t + TASK_FLAGS) |= 0x100;
}

/* The load task's tick (g_currentTask = the task). */
static void __fastcall qj_tick(void *work)
{
    uint8_t *mw = main_work(), *fade;
    (void)work;
    if (s_stage == 0) {
        uint64_t r;
        if (RF4V(void *, RVA_g_saveTaskHandle)) return;   /* as the menu: no load while a save task runs */
        r = mp_quickjoin_load(s_region);
        if (!(uint16_t)r) {
            mp_log("quick join: slot %u did not load; opening the load menu", s_region - 20 + (s_bank ? 20 : 0));
            hud_toast("The host's save did not load here - pick it from the list");
            *(void **)(RF4V(uint8_t *, RVA_g_currentTask) + TASK_TICK) = NULL;   /* the menu is our child now */
            s_stage = 2;
            ((OpenMenuFn16)RF4(RVA_Menu_OpenSaveLoadMenu))(1);
            return;
        }
        ((FadeInitFn)RF4(RVA_FadeTask_Init))(1.0f, 4, 0);
        if (mw) *(uint32_t *)(mw + MAINWORK_FLAGS) |= 0x10;
        s_stage = 1;
        return;
    }
    if (s_stage == 1) {   /* SaveLoadMenu_TickClose: wait for the fade, then let the transition go on */
        fade = task_work(RF4V(uint8_t *, RVA_g_fadeTask));
        if (fade && !(*(uint32_t *)(fade + 0x3C) & 2)) return;   /* bit 2 = the fade has finished */
        if (mw) mw[MAINWORK_CHILD_BUSY] = 0;
        s_stage = 2;
        kill_current_task();
        mp_log("quick join: slot loaded; entering the world");
    }
}

/* The transition's child-task init (g_currentTask = the new task), in place of Trigger_LoadMenu. */
static void __fastcall qj_init(void)
{
    uint8_t *t = RF4V(uint8_t *, RVA_g_currentTask), *ns = task_work(RF4V(uint8_t *, RVA_g_npcStreamingController));
    uint8_t *db = RF4V(uint8_t *, RVA_g_itemDatabase), *equip = db ? *(uint8_t **)db : NULL;
    static const int equipFlags[] = { 0x34, 0x64, 0x94, 0xC4, 0x124, 0x154, 0x184, 0x1B4 };
    int i;
    RF4V(uint32_t, RVA_g_globalGameStateFlags) |= 0x100000;
    /* what Menu_OpenSaveLoadMenu does to the game besides its own task */
    if (ns) *(uint32_t *)(ns + 0x30) |= 8;
    if (equip) for (i = 0; i < 8; i++) *(uint32_t *)(equip + equipFlags[i]) &= 0xBFFFFFFF;
    RF4V(uint32_t, RVA_g_globalGameStateFlags) |= 0x100008;
    s_stage = 0;
    if (t) *(void **)(t + TASK_TICK) = (void *)qj_tick;
    mp_log("quick join: loading the host's slot (region %u%s)", s_region, s_bank ? ", Newlywed bank" : "");
}

/* TitleMenu_Tick, DECIDE on Story Mode (title = its work buffer). 1 = quick join started. */
static int start_quick_join(uint8_t *title, int slotFile)
{
    uint32_t *cfg = (uint32_t *)RF4(RVA_g_saveConfigFlags);
    s_bank = slotFile > 20;
    s_region = (unsigned)((slotFile - 1) % 20 + 21);
    /* as the submenus' Continue: Story clears the bank bit; Newlywed clears gsf 0x100008 and sets it */
    if (s_bank) { RF4V(uint32_t, RVA_g_globalGameStateFlags) &= 0xFFEFFFF7; *cfg |= 0x40; }
    else *cfg &= ~0x40u;
    if (!((FireTriggerFn)RF4(RVA_World_FireTrigger))((void *)qj_init)) { mp_log("quick join: a transition is running"); return 0; }
    title[TITLE_REINIT] = 1;
    return 1;
}

/* Story Mode pressed before the host was ready: the submenu opens as usual, and the join starts on
 * its own once the host is in a world with a saved slot that this PC has (quickjoin_tick). Leaving the
 * title screen, or any transition (an entry picked in the submenu), cancels the wait. */
static uint8_t *s_waitTitle;

static void __fastcall story_pressed(uint8_t *title)
{
    int slot = -1, st = mp_quickjoin_state(&slot);
    if (st == QJ_READY && start_quick_join(title, slot)) { s_waitTitle = NULL; return; }
    switch (st) {
    case QJ_NOT_CONNECTED:  hud_toast("Not connected to the host"); break;
    case QJ_HOST_AT_TITLE:  hud_toast("Waiting for the host to enter a world - you join automatically"); break;
    case QJ_HOST_UNSAVED:   hud_toast("Waiting for the host's first save - you join automatically"); break;
    case QJ_FETCHING:       hud_toast("Getting the host's save - you join automatically"); mp_quickjoin_fetch(); break;
    }
    s_waitTitle = (st == QJ_HOST_AT_TITLE || st == QJ_HOST_UNSAVED || st == QJ_FETCHING) ? title : NULL;
    *(int64_t *)(title + TITLE_PENDING_SCREEN) = 1;   /* the replaced instruction: open the Story submenu */
}

void quickjoin_cancel(void) { s_waitTitle = NULL; }   /* a join from the title was given up (mp.c rejoin_refuse) */

void quickjoin_tick(void)
{
    int slot = -1, st;
    if (!s_waitTitle) return;
    if (!quickjoin_at_title()) { s_waitTitle = NULL; mp_log("quick join: wait cancelled (left the title)"); return; }
    st = mp_quickjoin_state(&slot);
    if (st == QJ_FETCHING) { mp_quickjoin_fetch(); return; }   /* rate-limited */
    if (st != QJ_READY) { if (st == QJ_NOT_CONNECTED || st == QJ_OFF) s_waitTitle = NULL; return; }
    mp_log("quick join: the host is ready; joining");
    if (start_quick_join(s_waitTitle, slot)) hud_toast("Joining the host's world");
    s_waitTitle = NULL;
}

/* 0x13EE33: mov qword [rbx+0x380], 1 -> call thunk; nop6. thunk: mov rcx,rbx; sub rsp,28h;
 * mov rax,story_pressed; call rax; add rsp,28h; ret (rsp is 16-aligned at the site; volatile registers
 * are dead there, rbx/rbp are preserved by the C function). */
int quickjoin_install(void)
{
    static const uint8_t expect[11] = { 0x48, 0xC7, 0x83, 0x80, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 };
    uint8_t patch[11], *t, *site = g_base + RVA_TitleStorySubmenuSite;
    int32_t rel;
    if (s_installed) return 1;
    if (memcmp(site, expect, sizeof expect)) { mp_log("quick join: unexpected bytes at +%X; Story Mode stays as it is", RVA_TitleStorySubmenuSite); return 0; }
    if (!(t = exec_alloc(32))) return 0;
    t[0] = 0x48; t[1] = 0x89; t[2] = 0xD9;                 /* mov rcx, rbx */
    t[3] = 0x48; t[4] = 0x83; t[5] = 0xEC; t[6] = 0x28;    /* sub rsp, 28h */
    t[7] = 0x48; t[8] = 0xB8; *(uint64_t *)(t + 9) = (uint64_t)(uintptr_t)story_pressed;
    t[17] = 0xFF; t[18] = 0xD0;                            /* call rax */
    t[19] = 0x48; t[20] = 0x83; t[21] = 0xC4; t[22] = 0x28; /* add rsp, 28h */
    t[23] = 0xC3;
    rel = (int32_t)(t - (site + 5));
    patch[0] = 0xE8; memcpy(patch + 1, &rel, 4);
    patch[5] = 0x66; patch[6] = 0x0F; patch[7] = 0x1F; patch[8] = 0x44; patch[9] = 0x00; patch[10] = 0x00;
    if (!patch_bytes(RVA_TitleStorySubmenuSite, expect, patch, sizeof patch, "title Story Mode (quick join)")) return 0;
    s_installed = 1;
    return 1;
}
