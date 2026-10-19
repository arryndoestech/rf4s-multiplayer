/* RF4S.exe addresses used by the multiplayer mod.
 * Every value is an RVA from the RF4S.exe image base (read from the IDB).
 * DESIGN.md section 8 documents each structure and the offsets used. */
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

/* pad input block, copied whole (stops before g_motionSensorHandlePool +0xE98DD8) */
#define RVA_PadBlock                    0xE98D10
#define PAD_BLOCK_SIZE                  0xC8

#define GSF_FADE                        0x8000000u

/* ---- code ---- */
#define RVA_TickCallSite                0x89587   /* E8 rel32 inside Engine_TickFrame_WithPacing */
#define RVA_Input_TickPadStickPointerAndMotion 0x1C1780
#define RVA_Player_PreTick              0x165060  /* Player_PreTick_InputMirrorRunFlagAndPassives */
#define RVA_Player_CreatePlayerActorTask 0x164980

/* ---- struct offsets ---- */
#define TASK_FLAGS          0x20
#define TASK_HOOK_PRE_TICK  0x30
#define TASK_WORK_BUFFER    0xB0

#define ACTOR_TASK          0x00
#define ACTOR_ROOM          0x54
#define ACTOR_X             0x58   /* Q12 */
#define ACTOR_Y             0x5C   /* Q12 */
#define ACTOR_FACING        0x9C
#define ACTOR_STATS         0x130
#define ACTOR_INNER         0x1A8

#define INNER_SLOT_INDEX    0x08

#define CALENDAR_HASH_BYTES 64
#define GAMEFLAGS_BYTES     832

typedef void (__fastcall *PreTickFn)(void *actor);
typedef void (__fastcall *InputTickFn)(void *block);
typedef void *(__fastcall *CreatePlayerFn)(void *parentTask);

extern uint8_t *g_base;
#define RF4(rva)        ((void *)(g_base + (rva)))
#define RF4V(type, rva) (*(type *)(g_base + (rva)))
