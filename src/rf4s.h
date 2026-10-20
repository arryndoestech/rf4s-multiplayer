/* RF4S.exe addresses used by the multiplayer mod.
 * Every value is an RVA from the RF4S.exe image base (read from the IDB).
 * DESIGN.md section 15 documents each structure and the offsets used. */
#pragma once
#include <stdint.h>

/* ---- globals ---- */
#define RVA_g_playerActor               0xE15078  /* Actor_t*[3]: 0 this PC's player, 1..2 companions */
#define RVA_g_gameMainTask              0xE12878  /* Task_t* */
#define RVA_g_currentMapTask            0xE15188  /* Task_t* */
#define RVA_g_currentScene              0xE98FA8  /* non-NULL during scenes/events */
#define RVA_g_globalGameStateFlags      0xE94F6C  /* u32 */
#define RVA_g_gameFlagsBuffer           0xE9E4B0  /* ptr -> 832-byte bitset */
#define RVA_g_goldAndMaterials          0xE94FA0  /* u32 x 5 */
#define RVA_g_saveConfigFlags           0xE704B0  /* u32; bit 0x40 selects the save bank */

/* pad input block, copied whole (stops before g_motionSensorHandlePool +0xE98DD8) */
#define RVA_PadBlock                    0xE98D10

#define GSF_FADE                        0x8000000u
#define GSF_FIELD_MENU                  0x800u     /* set while the field (bag/camp) menu is open */
#define GSF_ARRIVING                    0x800000u  /* set from map load until the arrival is placed */

/* ---- code ---- */
#define RVA_TickCallSite                0x89587   /* E8 rel32 inside Engine_TickFrame_WithPacing */
#define RVA_Input_TickPadStickPointerAndMotion 0x1C1780
/* every call into rf3BackupLoadDataApply */
#define RVA_ApplySite_BootMainWorld     0x83DB6   /* E8, Game_BootMainWorld */
#define RVA_ApplySite_LoadDataBuild     0x82478   /* E9 tail jump, rf3BackupLoadDataBuild */
#define RVA_ApplySite_TitleCharSelect   0x1549FE  /* E8, TitleCharSelect_Tick */
#define RVA_TitleBootInitLea            0x829A1   /* lea rdx, Boot_TitleMode_FlagWorldResetPlayer in CushionTask_TickAndSpawnBoot */
#define RVA_Boot_TitleMode              0x82A10   /* Boot_TitleMode_FlagWorldResetPlayer (task init) */
/* fixes.c */
#define RVA_LimiterLoop                 0x1A794   /* frame-limiter spin in MageApplication_RenderScreen */
#define RVA_LimiterYieldCall            0x1A7C0   /* FF 15 call [__imp__Thrd_yield] inside it */
#define RVA_g_lastFrameTime             0xDEF550  /* double, seconds */
#define RVA_imp_Thrd_yield              0x443150  /* __imp__Thrd_yield */
#define RVA_SDL_Delay_thunk             0x3F9FD6  /* SDL_Delay import thunk (jmp [IAT]) */
#define RVA_ReturnToTitleLabelCall      0x157D84  /* E8 call SaveLoadMenu_RefreshTitleLabelFont in rf3MenuSaveLoad_TickReturnToTitleFade */
#define RVA_rf3BackupLoadDataApply      0x7F770   /* rf3BackupLoadDataApply(char is_continue) */

/* sidecar: slot load / save */
#define RVA_LoadJustInitCallSite        0x157FB5  /* E8 rf3BackupLoadJustInit(region) in SaveLoadMenu_DispatchAction */
#define RVA_rf3BackupLoadJustInit       0x80AB0
#define RVA_ContinueJustInitCallSite    0x157F35  /* E8 rf3BackupContinueJustInit(region) */
#define RVA_rf3BackupContinueJustInit   0x81010
#define RVA_SaveInitCallSite            0x157A70  /* E8 rf3BackupSaveInit(task, region 21..40) - slot save, main thread */
#define RVA_rf3BackupSaveInit           0x80630
#define RVA_SaveSysCallSite             0x1580EA  /* E8 rf3BackupSaveInit(task, slot+1): the rf4_sys.sav half of a menu save (SaveLoadMenu_DispatchAction) */
#define RVA_g_saveTaskHandle            0xE70478  /* Task_t*: the running save task (NULL = none); the save menu waits on it */
#define RVA_g_runeMedals                0xE704CC  /* u32 Rune Medals (rf4_sys.sav +0x2C), capped at 20000 by RuneMedal_PassiveTick */

#define RVA_Player_SetCharacterVariantLestOrFrey 0x166060  /* (actor, int16 lest, char skip_rebuild) */

/* quick join (quickjoin.c) */
#define RVA_TitleStorySubmenuSite       0x13EE33  /* TitleMenu_Tick, main screen, DECIDE on Story Mode: mov qword [rbx+0x380], 1 (11 bytes) */
#define TITLE_PENDING_SCREEN            0x380     /* title work: pending screen (qword, -1 none; 1 = the Story submenu) */
#define TITLE_REINIT                    0x388     /* title work: byte, 1 = re-run the first-frame init on return */
#define RVA_World_FireTrigger           0x87580   /* (fn) -> transition task, 0 if one is running: fade out, unload the map, spawn a task with init fn */
#define RVA_Menu_OpenSaveLoadMenu       0x1554C0  /* (u16 mode): 1 = LOAD (Trigger_LoadMenu's call) */
#define RVA_FadeTask_Init               0x241490  /* (float level, int frames, int) */
#define RVA_g_currentTask               0xE159A0  /* Task_t*: the task whose init/tick is running */
#define RVA_g_fadeTask                  0xE9E530  /* Task_t*: the screen fade; work +0x3C bit 2 = the fade has finished */
#define RVA_g_npcStreamingController    0xE12D70  /* Task_t*; work +0x30 flags (the load menu sets 8) */
#define RVA_g_saveSystemBuffer          0xE704A0  /* rf4_sys.sav in memory: u32 magic 'RF4D', u32 crc, 0x2450 bytes (g_saveConfigFlags at +0x10) */
#define GSF_TITLE_MODE                  0x40000u  /* the title screen runs (MiniMap_Tick -> TitleMenu_Tick) */
#define MAINWORK_FLAGS                  8         /* g_gameMainTask work +8: 4 = transition running, 0x10 = a save was loaded */
#define MAINWORK_CHILD_BUSY             0x10      /* g_gameMainTask work byte: the transition's child task runs (load menu) */
#define TASK_TICK                       0x38      /* Task_t: tick callback */

/* shared world */
#define RVA_g_farmMonsterMng            0xE9ABE0  /* -> farm monster manager; +252 u16 fodder bin */
#define FARM_FODDER                     252
#define RVA_ShippingBin_ProcessOvernight 0x5F000  /* (page) -> gold; empties the bin, records sales */
#define RVA_ShipSite_HourTick           0x85710   /* E8 in Calendar_TimeAdvance (clock passes 8:00) */
#define RVA_ShipSite_Sleep              0x1EF780  /* E8 in Player_SleepInBed */
#define RVA_g_currentRoomId             0x9EC578  /* u16 base room id */
#define RVA_Calendar_SetAbsoluteDateTimeAndAdvance 0x19C1F0  /* (u32 t[6]: sec, min, hour, day, season, year) */

/* guest items and record */
#define RVA_g_playerEquipmentBonus      0xE7294C  /* 100-byte player record (save file 0x54) */
#define RVA_Actor_ReapplyEquipmentAndRecomputeStats 0x16CF80  /* (actor) */

/* guest menus */
#define RVA_g_itemDatabase              0xE6EED0  /* -> ItemDatabase: +0x00 equip page, +0x08 bag page, +0x10 rune page */
#define RVA_Player_PostLoadRefreshEquippedSlots 0x16DB40  /* (actor) */
#define PAD_HELD_LO                     (0xE98D48 - RVA_PadBlock)  /* block offset: held key bits (menus read this) */
#define BTN_CANCEL                      0x800   /* measured: Escape */

/* ---- struct offsets ---- */
#define TASK_FLAGS          0x20
#define TASK_WORK_BUFFER    0xB0
#define TASK_FIRST_CHILD    0x60
#define TASK_CHILD_NEXT     0x70

#define ACTOR_TASK          0x00
#define ACTOR_X             0x58   /* Q12 */
#define ACTOR_Y             0x5C   /* Q12 */
#define ACTOR_STATS         0x130
#define ACTOR_SKILLS        0x138   /* -> 40 x {u32 level, u32 xp} (400 B allocated) */
#define ACTOR_OUTFIT        488     /* u16 outfit variant */
#define ACTOR_FOOD_BUFF     496     /* Save_Item_t of the food whose buff is active, 28 B (Item_UseOnActor +0xB4150 copies
                                       the eaten item's record here; Actor_RecomputeStats adds its stats) */
#define ACTOR_FOOD_TIMER    528     /* u32 buff time left (days * 0x2A30); Actor_PreTickFrameCleanupAndDecay counts it
                                       down while the clock runs and clears +496's item id at 0 */
#define ACTOR_CONTROL_FLAGS 568     /* bit 0x8000000 = Lest (clear = Frey) */
#define STATS_RECORD        416     /* 100-byte progression record (EquipmentBonusRecord_t) */
#define STATS_LEVEL         440     /* u16 level (record +24) */
#define ACTOR_INNER         0x1A8

#define INNER_WATERING_CAN  1855

typedef void (__fastcall *PreTickFn)(void *actor);
typedef void (__fastcall *InputTickFn)(void *block);
typedef void *(__fastcall *CreatePlayerFn)(void *parentTask);
typedef void (__fastcall *OpenMenuFn)(void *actor, int kind);

extern uint8_t *g_base;
#define RF4(rva)        ((void *)(g_base + (rva)))
#define RF4V(type, rva) (*(type *)(g_base + (rva)))
