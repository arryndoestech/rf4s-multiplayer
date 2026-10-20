/* RF4S.exe addresses used by the multiplayer mod.
 * Every value is an RVA from the RF4S.exe image base (read from the IDB).
 * DESIGN.md section 15 documents each structure and the offsets used. */
#pragma once
#include <stdint.h>

/* ---- globals ---- */
#define RVA_g_playerActor               0xE15078  /* Actor_t*[3]: 0 host, 1 guest body, 2 companion */
#define RVA_g_partyInner                0xE15090  /* ActorInner_t*[3] */
#define RVA_g_gameMainTask              0xE12878  /* Task_t* */
#define RVA_g_currentTask               0xE159A0  /* Task_t* */
#define RVA_g_currentMapTask            0xE15188  /* Task_t* */
#define RVA_g_currentScene              0xE98FA8  /* non-NULL during scenes/events */
#define RVA_g_globalGameStateFlags      0xE94F6C  /* u32 */
#define RVA_g_mmixRandomState           0xE980A8  /* u64 gameplay LCG */
#define RVA_g_calendarDailyRandomSeed   0xE94F98  /* u32 */
#define RVA_g_dungeonGenRngState        0xE95D58  /* u32 */
#define RVA_g_asyncLoaderUseTimeBudget  0xE17632  /* u8 */
#define RVA_g_calendarTask              0xE96008  /* Task_t* */
#define RVA_g_gameFlagsBuffer           0xE9E4B0  /* ptr -> 832-byte bitset */
#define RVA_g_goldAndMaterials          0xE94FA0  /* u32 x 5 */
#define RVA_g_renderFrameCounter        0xE70490  /* u32 */
#define RVA_g_slotSaveChecksum          0xE728F8  /* u32 CRC, then the slot body (g_saveBuffer_start +0xE728FC) */
#define SAVE_SLOT_BYTES                 (4 + 140196)
#define RVA_g_saveConfigFlags           0xE704B0  /* u32; bit 0x40 selects the save bank */
#define RVA_g_sys_activeSlotByBank      0xE704B4  /* u16[2] active slot per bank (20 = new game) */
#define RVA_g_saveSlotMetadata          0xE70990  /* 164-byte entries [bank*20 + slot]: player_name, farm_name_0..4 */
#define SAVE_META_BYTES                 164

/* pad input block, copied whole (stops before g_motionSensorHandlePool +0xE98DD8) */
#define RVA_PadBlock                    0xE98D10
#define PAD_BLOCK_SIZE                  0xC8

#define GSF_FADE                        0x8000000u
#define GSF_FIELD_MENU                  0x800u     /* set while the field (bag/camp) menu is open */
#define GSF_ARRIVING                    0x800000u  /* set from map load until the arrival is placed */

/* ---- code ---- */
#define RVA_TickCallSite                0x89587   /* E8 rel32 inside Engine_TickFrame_WithPacing */
#define RVA_Input_TickPadStickPointerAndMotion 0x1C1780
#define RVA_DrawListsCallSite           0x89697   /* E8 in Engine_TickFrame_WithPacing (skipped on slow frames) */
#define RVA_Renderer_BeginFrameSetupDualScreenDrawLists 0x246140
#define RVA_RenderScreenCallSite        0x1AA42   /* E8 in MageApplication_RenderScreen, after the tick */
#define RVA_MutekiApplication_RenderScreen 0x3E54F0  /* (app, screen index) */
#define RVA_Player_PreTick              0x165060  /* Player_PreTick_InputMirrorRunFlagAndPassives */
#define RVA_Player_CreatePlayerActorTask 0x164980
/* every call into rf3BackupLoadDataApply */
#define RVA_ApplySite_BootMainWorld     0x83DB6   /* E8, Game_BootMainWorld */
#define RVA_ApplySite_LoadDataBuild     0x82478   /* E9 tail jump, rf3BackupLoadDataBuild */
#define RVA_ApplySite_TitleCharSelect   0x1549FE  /* E8, TitleCharSelect_Tick */
#define RVA_VideoLoopInputCallSite      0x3C5732  /* E8 Input_TickPadStickPointerAndMotion inside Cutscene_PlayVideoById's modal loop */
#define RVA_VideoSkippableBranch        0x3C5778  /* jz (skippable flag clear) in that loop; NOP = always test the skip button */
#define RVA_VideoSkipEdgeWord           0xE98D3C  /* Input_GetButtonsReleasedEdge(0)[1] = +0xE98D10 + 40 + 4: the word the movie loop tests for 0x200 (confirm) */
#define RVA_TitleBootInitLea            0x829A1   /* lea rdx, Boot_TitleMode_FlagWorldResetPlayer in CushionTask_TickAndSpawnBoot */
#define RVA_Boot_TitleMode              0x82A10   /* Boot_TitleMode_FlagWorldResetPlayer (task init) */
#define RVA_FrameTickDeltaBranch        0x4C9C4   /* jz in Engine_TickFrameTimingInputAndMotion; NOP = delta always 1 */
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

/* shared world */
#define RVA_ShippingBin_ProcessOvernight 0x5F000  /* (page) -> gold; empties the bin, records sales */
#define RVA_ShipSite_HourTick           0x85710   /* E8 in Calendar_TimeAdvance (clock passes 8:00) */
#define RVA_ShipSite_Sleep              0x1EF780  /* E8 in Player_SleepInBed */
#define RVA_g_currentRoomId             0x9EC578  /* u16 base room id */
#define RVA_Calendar_SetAbsoluteDateTimeAndAdvance 0x19C1F0  /* (u32 t[6]: sec, min, hour, day, season, year) */

/* guest items and record */
#define RVA_g_playerEquipmentBonus      0xE7294C  /* 100-byte player record (save file 0x54) */
#define RVA_Equipment_ApplyBonuses      0xAE150   /* (actor): record -> stats+416, derives stats+0.. */
#define RVA_Save_SerializePlayerEquipment 0xAE750 /* (actor): stats -> record; called on save AND on actor destroy */
#define RVA_Actor_ReapplyEquipmentAndRecomputeStats 0x16CF80  /* (actor) */

/* guest menus */
#define RVA_g_itemDatabase              0xE6EED0  /* -> ItemDatabase: +0x00 equip page, +0x08 bag page, +0x10 rune page */
#define RVA_Player_OpenMenuByKind       0x16CEB0  /* (actor, kind): 1 quest, 2 action 9, 3 calendar (29), 4 SAVE menu, 5+ bag/camp (30) */
#define MENU_KIND_BAG                   5          /* the IDB comment says 4; the code maps 4 to Trigger_SaveMenu */
#define RVA_Trigger_ScriptAction_30     0x89C00
#define RVA_Trigger_SaveMenu            0x89B40
#define RVA_TransitionSpawnCallSite     0x87B13   /* E8 Task_Spawn(parent, trigger, ...) in the transition's phase C */
#define RVA_Task_Spawn                  0x1C3660
#define RVA_MenuReturnCallSite          0x87C5E   /* E8 Game_OnReturnFromCutsceneOrLoad_RelinkAndDispatch */
#define RVA_Game_OnReturnRelinkAndDispatch 0x881E0
#define RVA_Player_PostLoadRefreshEquippedSlots 0x16DB40  /* (actor) */
#define PAD_HELD_LO                     (0xE98D48 - RVA_PadBlock)  /* block offset: held key bits (menus read this) */
#define PAD_PRESSED_HI                  (0xE98D4C - RVA_PadBlock)  /* block offset: pressed key bits */
#define PAD_ABSTRACT_PRESSED            (0xE98D14 - RVA_PadBlock)
#define PAD_ABSTRACT_HELD               (0xE98D18 - RVA_PadBlock)
#define BTN_CONFIRM                     0x200   /* measured: Return */
#define BTN_CANCEL                      0x800   /* measured: Escape */
#define BTN_JOURNAL                     0x1000
#define BTN_BAG                         0x2000

/* camera */
#define RVA_CameraState                 0xE980C0  /* CameraState_t `state` (368 B) */
#define CAM_POS                         0x10      /* int32[3] Q12, the drawn centre */
#define CAM_BOUNDS_MIN                  0xAC      /* int32[3] Q12; valid when flags (+0) bit 0 */
#define CAM_BOUNDS_MAX                  0xB8
#define RVA_CommitTargetCallSite        0x9D9E7   /* E8 in Camera_TickFrame */
#define RVA_Camera_CommitTargetAndClampToBounds 0x1AF440  /* (state, const int32 focus[3]) */
#define RVA_BuildViewCallSite           0x24614B  /* E8 in Renderer_BeginFrameSetupDualScreenDrawLists (top screen) */
#define RVA_Camera_BuildViewMatrices    0x1AD910  /* sub_4CD910(cam): view +752, inverse +800, projection +848 */
#define RVA_g_currentCameraSettings     0xE6E8E8  /* 3D camera object (top screen) */
#define CAM3D_EYE                       468       /* float x, y, z: camera world translation */
#define CAM3D_LOOKAT_PTR                1024      /* -> object with the look-at point */
#define LOOKAT_POS                      32        /* float x, y, z */
#define CAM3D_VIEW_MATS                 752       /* view 3x4 (48 B) + inverse view (48 B); projection +848 is unaffected */
#define RVA_RenderPassCallSite          0x89732   /* E8 in Engine_TickFrame_WithPacing: the frame's render pass */
#define RVA_RenderPass                  0x3C27A0  /* (obj): draws the 3D lists and the shape (2D) list layers */
#define RVA_g_shapeDrawList_tail        0xE98CD0  /* shape draw list: node +0 type (2 = sprite), +8 flags, +24 -> previous */
#define SPRITE_POS                      80        /* float x, y, z added to the sprite's vertices at draw time */
#define RVA_g_fMenuTask                 0xE94FD8  /* Task_t*: field HUD (HP/RP panel, clock bar, buttons) */
#define RVA_g_minimapTask               0xE95C50  /* Task_t*: minimap */
#define RVA_g_bottomHudTask             0xE12870  /* Task_t*: bottom HUD */
#define LEASH_X                         (320 << 12)  /* guest within +-320 x +-160 world units of the host: */
#define LEASH_Y                         (160 << 12)  /* each player then stays >= 40 units inside the 400x240 view */

/* ---- struct offsets ---- */
#define TASK_FLAGS          0x20
#define TASK_HOOK_PRE_TICK  0x30
#define TASK_WORK_BUFFER    0xB0
#define TASK_FIRST_CHILD    0x60
#define TASK_CHILD_NEXT     0x70

#define ACTOR_TASK          0x00
#define ACTOR_ROOM          0x54
#define ACTOR_X             0x58   /* Q12 */
#define ACTOR_Y             0x5C   /* Q12 */
#define ACTOR_FACING        0x9C
#define ACTOR_STATS         0x130
#define ACTOR_SKILLS        0x138   /* -> 40 x {u32 level, u32 xp} (400 B allocated) */
#define ACTOR_OUTFIT        488     /* u16 outfit variant */
#define ACTOR_HELD_ITEM     496     /* Save_Item_t held in hand, 28 B */
#define ACTOR_CONTROL_FLAGS 568     /* bit 0x8000000 = Lest (clear = Frey) */
#define STATS_RECORD        416     /* 100-byte progression record (EquipmentBonusRecord_t) */
#define STATS_LEVEL         440     /* u16 level (record +24) */
#define ACTOR_INNER         0x1A8

#define INNER_SLOT_INDEX    0x08
#define INNER_WATERING_CAN  1855
#define INNER_ACTION_FLAGS  0x758  /* 0x40108 = input locked (menu, talk, event) */
#define INNER_EQUIP_PAGE    1656   /* -> equipment page (11 slots) */
#define INNER_BAG_PAGE      1664   /* -> backpack page (60 slots) */
#define INNER_RUNE_PAGE     1672   /* -> rune/spell page (30 slots) */

#define CALENDAR_HASH_BYTES 64
#define CALENDAR_RUNNING    60    /* calendar work byte: 0 while a menu or an event has stopped the clock */
#define GAMEFLAGS_BYTES     832
#define GAMEFLAGS_HDR       16    /* header with a heap pointer at +8; flags follow */

typedef void (__fastcall *PreTickFn)(void *actor);
typedef void (__fastcall *InputTickFn)(void *block);
typedef void *(__fastcall *CreatePlayerFn)(void *parentTask);
typedef void (__fastcall *OpenMenuFn)(void *actor, int kind);

extern uint8_t *g_base;
#define RF4(rva)        ((void *)(g_base + (rva)))
#define RF4V(type, rva) (*(type *)(g_base + (rva)))
