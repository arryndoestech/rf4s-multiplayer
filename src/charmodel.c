/* charmodel.c: "play as any character" (see charmodel.h and DESIGN.md).
 *
 * Model side: Player_TransformToCharacterById (+0x165EB0) does what the game's own appearance change
 * does: actor +0x0C = char, scale +0x88 = rf3NpcParam rec +28, model_res_id +0x220 = rec +300 + 933
 * (char < 48 or >= 254) / + 12584 (48..253), +0x22C = model + 1, anim base +0x222 = 14497 / 14255 by
 * rec +60, then Actor_SpawnCharacterChangeTransformTask (the "char_change" task attaches +0x220, or
 * +0x22C - 1 + outfit when actor +488 != 0, two frames later), Actor_ReapplyEquipmentAndRecomputeStats,
 * Actor_RecomputeStats. Revert = the same function with 0 (only valid while transformed: it flips
 * Lest/Frey by the current model).
 *
 * Crash guards: the outfit variant is "model + outfit - 1", which for any costume lands on another file
 * (the next NPC, a clip, a texture). So while a costume is on, actor +488 = 0 (the real outfit is kept
 * here and written back into the record's bits 18..23) and +0x22C = 933, which makes
 * Actor_ApplyNpcOutfitVariant (+0xA49B0: wardrobe, swimsuit festival, script op 25/26) return at once.
 * Outfit changes still work: that function's entry is detoured (cm_outfit_hook) so that on the
 * costumed player it runs against the real character (real +0x22C and outfit, its attach suppressed)
 * and the result becomes the real outfit; the costume's separately selected variant is displayed without
 * changing the player's actual outfit or equipment state.
 *
 * Clip side (own-rig characters only): see cm_posttick. Every clip of a monster set is
 * set +0 .. +n-1, set = rec +302 + 12584, and the game's ladder is shared with the human one up to
 * index 12 (wait, fidget, walk, run, 4 hurts, 3 knockdowns, getup, lie); index 13 + k = attack k
 * (Actor_BeginAttackOrSkill: ordinal = anim_offset + 14).
 *
 * The camp menu's Equipment-tab figure is a separate char-0 actor: dressed at its spawn and, for an own
 * rig, given the monster's wait clip each frame (see dress_figure / cm_figure_tick).
 *
 * Portraits: the player's dialogue portrait (speaker slot 0) shows the costume character's portrait when it
 * has one (cm_portrait_compose, rules in portrait_core.h); the HUD face icon, the minimap's player icon and
 * the menus' status-window face show its face icons (keep_icons, the status-window thunk).
 *
 * The main character (Lest / Frey): the list offers the other main character's body as a costume (chars
 * 310 / 311); a guest in the host's world switches its own player's gender for real with the game's
 * Player_SetCharacterVariantLestOrFrey (gender_tick, charmodel_switch_gender; DESIGN.md section 6). */
#include <windows.h>
#include <ctype.h>
#include <string.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "options.h"
#include "charmodel.h"
#include "portrait_core.h"
#include "fault.h"

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define CM_RVA_g_playerActor                0xE15078  /* Actor_t*[3] */
#define CM_RVA_g_currentMapTask             0xE15188
#define CM_RVA_g_currentScene               0xE98FA8
#define CM_RVA_g_globalGameStateFlags       0xE94F6C
#define CM_RVA_g_playerAppearanceCharId     0xE9AC38  /* u32: the save's own appearance change (slot +0x20740) */
#define CM_RVA_g_playerEquipmentBonus       0xE7294C  /* 100-byte record; +32 equip_flags (outfit bits 18..23) */
#define CM_RVA_g_fileArchivePathTable       0x57AD30  /* 18179 x 256 B UTF-16 "rom:/..." paths, by file index */

#define CM_RVA_Player_TransformToCharacterById 0x165EB0 /* (actor, u16 char): 0 = back to Lest/Frey */
#define CM_RVA_Player_PostTick              0x165D10  /* Player_PostTick_StatusDamageAndFloatingWidget: task +0x40 of the player */
#define CM_RVA_Sprite_Tick3DAnimations_Type1 0x1BAD90 /* (model): advance +392 by +384, sample +368, write the pose */
#define CM_RVA_Actor_FreeAnimObject         0x1B6710  /* (model): frees the anim object at +368 */
#define CM_RVA_Actor_ApplyAnimArchiveToWidget 0x1B6390 /* (model, clip data): (re)builds the anim object at +368 */
#define CM_RVA_nsFileArchive_Load           0x241A50  /* (index, flags, 0, 0) -> data, refcounted */
#define CM_RVA_nsFileArchive_Release        0x241B80  /* (index, 0) */
#define CM_RVA_Text_LoadStringFromArchive   0x232290  /* (TextBuffer*, archive, entry, 0) */
#define CM_RVA_Memory_Free                  0x1B1410  /* (0, ptr) */
/* outfits while a costume is on (DESIGN.md section 9, "Outfits in costume") */
#define CM_RVA_Actor_ApplyNpcOutfitVariant  0xA49B0   /* (actor, u16 variant) -> 1 applied / 0 refused; entry detoured */
#define CM_RVA_OutfitAttachSite             0xA4AE8   /* its only call: Resource_AttachToTask(actor, file, 1) */
#define CM_RVA_Resource_AttachToTask        0x9F100   /* (actor, file index, 1 = skinned model) */
/* the camp menu's player figure (Equipment tab; DESIGN.md section 9, "Camp menu figure") */
#define CM_RVA_Player_StartAnimSequence     0x9F680   /* (actor, ordinal): binds +0x222 + ordinal - 1 (char 0: no override) */
#define CM_RVA_FigureSpawnSite              0x23569   /* rf4CampMenuEquip_Step29_SpawnFigurineAndButton: call [fp](task, 0, 0, 11264, 0) */
#define CM_RVA_FigureTickSite               0x2268B   /* BagMenu_TickSyncEquipIcons: call [fp](work +0xF8 figure task, &pos) every frame */
#define CM_RVA_fp_SpawnCharByIdAndVariant   0xE6EC38  /* = Actor_SpawnByCharIdWithVariantAndScale (+0x37350), set by NpcInfoApi_Register */
#define CM_RVA_fp_PreviewSetPosition        0xE6EC40  /* = Character_TickPose3DPreview_Wrapper (+0x376A0) */
/* portraits and face icons (DESIGN.md section 9, "Portraits") */
#define CM_RVA_EmotePortrait_ComposeContent 0x1D9D50  /* (slot, face, state, u16 out[2] body/face file, gender, portrait) */
#define CM_RVA_PortraitComposeSite          0x1D8C53  /* EmotePortrait_Show (+0x1D8730): its story-mode compose call, gender 0 */
#define CM_RVA_EmotePortrait_ResolveSpriteRow 0x1D9E70 /* (slot, portrait) -> row; slot 0 = 0 Lest / 1 Frey */
#define CM_RVA_g_portraitRows               0x4DA980  /* 30 x 6 u16: body file, face set of states 0..4 */
#define CM_RVA_g_fMenuTask                  0xE94FD8  /* the field HUD; work +200 = its face icon widget */
#define CM_RVA_HudFaceIconRetarget          0xD5AD0   /* IDB "Shop_RetargetCustomerCharacterIcon": (icon) retargets that widget */
#define CM_RVA_g_minimapTask                0xE95C50  /* work +168 = this player's icon widget */
#define CM_RVA_Minimap_SetIconSpriteAndScale 0x139C60 /* (unused, icon) */
#define CM_RVA_StatusFaceIconSite           0x68848   /* StatusWindow_SpawnPlayerFaceIcon (+0x68790): add ecx, 0FC1h; mov [rax+4], ecx */
#define CM_RVA_EmotePortrait_SetPosition    0x1D83B0  /* (portrait, x, y): body/face widget positions, face offset and pivot by row and slot */
#define CM_RVA_g_saveConfigFlags            0xE704B0  /* bit 0x40: Newlywed mode (E-mote portraits) */
/* the main character's gender (DESIGN.md section 6 "Frey or Lest") */
#define CM_RVA_g_saveBody_genderIsFrey      0xE7292E  /* u8, slot file +0x36: 1 Frey. Written only by rf3BackupSaveDataBuild
                                                       * (+0x7DC96, from the player's flag), read only by PlayerSetup_PostLoadFinalize
                                                       * (+0x83FC0: 1 = Player_SetCharacterVariantLestOrFrey(player, 0, ..) after the
                                                       * world boots and after a faint's respawn, Game_OnReturnFromCutsceneOrLoad_
                                                       * RelinkAndDispatch +0x8852D) */
#define CM_ARC_EMO_SHY                      2145      /* rom:/effect/tex/emo_SHY_<row>: ActionConstructor_Action186 loads 2145 + row */

#define CM_ARC_NPC_PARAM    14812   /* rom:/param/rf3NpcParam.bin: record = data + 308*id + 28 */
#define CM_ARC_NPC_NAMES    16369   /* rom:/textAndData/text/rf3TxtNpc_split2_1 (.jpn id; the game swaps the locale), entry = char id */
#define CM_PARAM_COUNT      392
#define CM_PATHS            18179

static const struct { uint32_t rva; uint8_t n; uint8_t b[16]; const char *name; } s_sig[] = {
    { CM_RVA_Player_TransformToCharacterById, 16, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x74,0x24,0x10,0x57,0x48,0x83,0xEC,0x20,0x0F}, "Player_TransformToCharacterById" },
    { CM_RVA_Player_PostTick,               16, {0x48,0x89,0x5C,0x24,0x18,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0xB9,0xA8,0x01,0x00}, "Player_PostTick_StatusDamageAndFloatingWidget" },
    { CM_RVA_Sprite_Tick3DAnimations_Type1, 16, {0x40,0x53,0x48,0x83,0xEC,0x30,0xF7,0x05,0xF0,0x57,0xC6,0x00,0x00,0x01,0x00,0x00}, "Sprite_Tick3DAnimations_Type1" },
    { CM_RVA_Actor_FreeAnimObject,          16, {0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B,0x99,0x70,0x01,0x00}, "Actor_FreeAnimObject" },
    { CM_RVA_Actor_ApplyAnimArchiveToWidget,10, {0x48,0x85,0xC9,0x0F,0x84,0x6B,0x03,0x00,0x00,0x55}, "Actor_ApplyAnimArchiveToWidget" },
    { CM_RVA_nsFileArchive_Load,            10, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x6C,0x24,0x10}, "nsFileArchive_Load" },
    { CM_RVA_nsFileArchive_Release,         10, {0x40,0x53,0x57,0x41,0x56,0x48,0x83,0xEC,0x40,0x48}, "nsFileArchive_Release" },
    { CM_RVA_Text_LoadStringFromArchive,    12, {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x57,0x48}, "Text_LoadStringFromArchive" },
    { CM_RVA_Memory_Free,                   12, {0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x54,0x24,0x10,0x57,0x48}, "Memory_Free" },
};

/* the camp menu figure sites: FF 15 rel32 (call through the NpcInfoApi pointers) -> E8 rel32 thunk + 90 */
static const uint8_t s_figSpawnBytes[6] = { 0xFF,0x15,0xC9,0xB6,0xE4,0x00 };   /* -> +0xE6EC38 */
static const uint8_t s_figTickBytes[6]  = { 0xFF,0x15,0xAF,0xC5,0xE4,0x00 };   /* -> +0xE6EC40 */
static const uint8_t s_startAnimHead[12] = { 0x48,0x89,0x5C,0x24,0x08,0x57,0x48,0x83,0xEC,0x20,0x48,0x8B };
/* portraits and face icons */
static const uint8_t s_rowHead[12]     = { 0x48,0x83,0xEC,0x38,0x44,0x8B,0x15,0xF1,0xB0,0xCB,0x00,0x44 };   /* EmotePortrait_ResolveSpriteRow */
static const uint8_t s_hudIconHead[12] = { 0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x1D,0xFB,0xF4,0xDB };   /* HUD face icon retarget */
static const uint8_t s_mapIconHead[12] = { 0x40,0x53,0x48,0x83,0xEC,0x20,0x48,0x8B,0x1D,0xE3,0xBF,0xD5 };   /* Minimap_SetIconSpriteAndScale */
static const uint8_t s_statusIconBytes[9] = { 0x81,0xC1,0xC1,0x0F,0x00,0x00,0x89,0x48,0x04 };            /* add ecx, 0FC1h; mov [rax+4], ecx */

/* ---------------------------------------------------------------- offsets */
#define A_TASK          0x000
#define A_CHAR_ALT      0x00C   /* written by the transform (current appearance char) */
#define A_NODE          0x018
#define A_MODEL         0x020
#define A_STATS         0x130
#define A_ANIM_ORD      0x1CC   /* anim ordinal (Player_StartAnimSequence) */
#define A_ANIM_ID       0x1D0   /* bound clip file index */
#define A_MODEL_RES     0x1D8   /* attached model file index (Resource_AttachToTask writes it first) */
#define A_CB_ANIM_END   0x048   /* actor callback Actor_ApplyNpcOutfitVariant calls after the attach */
#define A_FLAGS         0x010   /* bit 3: the actor takes outfit / model changes (Actor_ApplyNpcOutfitVariant's gate) */
#define A_SCALE         0x088   /* i32 x, y, z (Q12) */
#define A_OUTFIT        0x1E8   /* u16 */
#define A_MODEL_BASE    0x220   /* u16 model_res_id */
#define A_ANIM_BASE     0x222   /* u16 */
#define A_OUTFIT_BASE   0x22C   /* i32 */
#define A_CONTROL       0x238   /* 0x8000000 Lest, 0x4 char change pending */
#define T_POST_TICK     0x040
#define T_WORK          0x0B0

#define M_FLAGS         8       /* bit 1 paused, bit 2 loop, bit 3 ended */
#define M_ARCHIVE       168     /* bound clip data */
#define M_ATTACHED      352
#define M_ANIM          368     /* N3DSkeletalAnimationObject* */
#define M_ANIM2         376     /* secondary (material) animation */
#define M_RATE          384
#define M_TIME_PREV     388
#define M_TIME          392
#define ANIMOBJ_RES     56      /* -> resource; resource +8 = end time (float) */

#define STATS_RECORD_FLAGS 448  /* record +32: equip_flags, outfit bits 18..23 */
#define STATS_EQ_TASK   248     /* +248/+256/+264 "equip" Task_t* */
#define EQW_HIDE        0x20000u /* equip task work +32: HeldItemSpriteTask_TickMain forces the model hidden */

#define CF_LEST         0x8000000u
#define CF_CHAR_CHANGE  0x4u
#define GSF_BUSY        (0x8000000u | 0x800000u | 0x400000u | 0x1000u)   /* fade, arriving, not in game */
#define OUTFIT_LOCK     933     /* +0x22C value that makes Actor_ApplyNpcOutfitVariant return */
#define HUMAN_CLIPS     242     /* 14497..14738 / 14255..14496 */
#define TIME_SENTINEL   (-12345.0f)

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef void  (__fastcall *ActorFn)(void *actor);
typedef void *(__fastcall *TransformFn)(void *actor, uint16_t chr);
typedef void  (__fastcall *ApplyAnimFn)(void *model, void *archive);
typedef void *(__fastcall *LoadFn)(int index, int flags, int64_t a3, int64_t a4);
typedef void  (__fastcall *ReleaseFn)(int index, int a2);
typedef struct { char *ptr; uint32_t len; uint32_t pad; } TextBuffer;
typedef char  (__fastcall *LoadStrFn)(TextBuffer *out, unsigned int archive, int64_t entry, int64_t unused);
typedef void  (__fastcall *MemFreeFn)(int64_t pool, void *ptr);
typedef int64_t (__fastcall *OutfitFn)(void *actor, uint32_t variant);
typedef void  (__fastcall *AttachFn)(void *actor, int index, int mode);
typedef void  (__fastcall *StartAnimFn)(void *actor, uint32_t ordinal);
typedef void *(__fastcall *FigSpawnFn)(void *parent, uint32_t chr, uint32_t variant, uint32_t scale, uint8_t team);

/* ---------------------------------------------------------------- the list */
typedef struct {
    uint16_t id;
    uint16_t model;      /* file index of the .bfres */
    uint16_t clipBase;   /* own rig: first clip; 0 for the human rig */
    uint8_t  nClips;     /* own rig: clips in the set */
    uint8_t  kind;       /* 0 default, 1 human rig, 2 own rig */
    uint8_t  pslot;      /* dialogue speaker slot whose portrait it shows (0 = none: the save's character's) */
    char     name[48];
} Entry;

#define MAX_ENTRIES 400
static Entry s_list[MAX_ENTRIES];
static volatile LONG s_listReady;
static int s_count;

/* ---------------------------------------------------------------- state */
static int  s_ok;
/* the main character's gender */
static const uint8_t s_variantHead[12] = { 0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x18,0x57,0x48 };   /* Player_SetCharacterVariantLestOrFrey */
static int  s_genderOk;               /* its bytes are as expected */
static volatile LONG s_genderPref = -1;   /* [mp] gender: 0 Lest, 1 Frey, -1 none */
static volatile LONG s_genderNow = -1;    /* this PC's player (the tick) */
static volatile LONG s_genderLive;        /* a guest in the host's world */
static volatile LONG s_genderTries;
static uint32_t s_genderFrame, s_genderLast;
static char s_ini[MAX_PATH];
int mp_guest_in_host_world(void);     /* mp.c: a guest playing the host's world (its redirected save folder) */
static volatile LONG s_want;     /* chosen char id */
static volatile LONG s_suspended;
static int  s_test;              /* RF4MP_TEST_MODEL: not stored */
static int  s_cur;               /* char id applied by us (0 = none) */
static const Entry *s_entry;     /* entry of s_cur */
static uint8_t *s_actor;         /* the actor s_cur was applied to */
static uint16_t s_realOutfit;
static int32_t  s_realBase;      /* actor +0x22C before the first costume (the real model + 1) */
static char s_costumeOutfit[32]; /* independent suffix, e.g. _SWIM; empty = the costume's base model */
static char s_outfitNames[25][32];
static char s_outfitSuffixes[25][32];
static int s_outfitFiles[25], s_outfitCount;
static uint16_t s_outfitCacheModel;
static int s_outfitCacheReady, s_outfitCacheValid;
static uint16_t s_wantRes;       /* selected costume file, or its base model */
static int  s_varFails, s_lastVar;
/* the outfit detour (Actor_ApplyNpcOutfitVariant entry + its attach call) */
static OutfitFn s_outfitOrig;    /* trampoline: the original function */
static int  s_outfitHooked;
static uint8_t *s_dry;           /* the call in progress runs against the real character: attach suppressed */
static int  s_fails, s_lastTry;
static uint32_t s_frame;
static int  s_remapOff;          /* a fault in the clip remap: off for the session */
static int  s_leaks;
static int  s_settled;           /* field up, no fade / arrival (set by charmodel_tick) */
static uint8_t *s_wrapTask;      /* task whose +0x40 we replaced */
static struct { uint8_t *task; int had; } s_hide[3];
/* the camp menu figure (Equipment tab) */
static int  s_figHooked, s_figOff;
static uint8_t *s_fig;           /* figure actor dressed by us (compared, never dereferenced) */
static int  s_figChar;           /* the costume it wears */

/* the monster clip sampled on top of the human one */
static struct {
    uint8_t *model;      /* model the object was built for */
    void    *obj;        /* N3DSkeletalAnimationObject (our own; never in +368 outside our calls) */
    uint16_t clip;       /* bound clip (we hold one archive ref) */
    uint32_t lastH;      /* the game's clip the last sample followed */
    float    phase;      /* loop clock in the monster clip */
    float    lastT, lastRate;
    int      loop, valid;
} s_m;

static uint8_t **party(void) { return (uint8_t **)RF4(CM_RVA_g_playerActor); }
static uint32_t gsf(void)    { return RF4V(uint32_t, CM_RVA_g_globalGameStateFlags); }

static const wchar_t *path_of(uint32_t idx)
{
    if (!idx || idx >= CM_PATHS) return L"";
    return (const wchar_t *)RF4(CM_RVA_g_fileArchivePathTable + 256u * idx);
}

static int path_ends(uint32_t idx, const wchar_t *ext)
{
    const wchar_t *p = path_of(idx);
    size_t n = wcsnlen(p, 127), e = wcslen(ext);
    return n > e && !_wcsicmp(p + n - e, ext);
}

/* the path table is where this exe keeps it (checked once); if not, every id passes, as before */
static int table_ok(void)
{
    static int ok = -1;
    if (ok < 0) ok = !wcsncmp(path_of(CM_ARC_NPC_PARAM), L"rom:/param/rf3NpcParam.bin", 26);
    return ok;
}

int charmodel_is_model_file(uint32_t idx) { return !table_ok() || path_ends(idx, L".bfres"); }
int charmodel_is_clip_file(uint32_t idx)  { return !table_ok() || path_ends(idx, L".bfskl"); }

/* ---------------------------------------------------------------- building the list (game thread) */

static void load_name(int id, char *out, int n)
{
    TextBuffer tb = { NULL, 0, 0 };
    char *at;
    out[0] = 0;
    ((LoadStrFn)RF4(CM_RVA_Text_LoadStringFromArchive))(&tb, CM_ARC_NPC_NAMES, id, 0);
    if (tb.ptr) {
        strncpy_s(out, n, tb.ptr, _TRUNCATE);
        ((MemFreeFn)RF4(CM_RVA_Memory_Free))(0, tb.ptr);
    }
    if ((at = strstr(out, "\xEF\xBC\xA0")) != NULL) *at = 0;   /* a fullwidth @ control token */
    {
        size_t k = strlen(out);
        while (k && (out[k - 1] == ' ' || out[k - 1] == '\n' || out[k - 1] == '\r')) out[--k] = 0;
    }
}

/* the clip set of an own-rig character: consecutive .bfskl files sharing the first one's name stem
 * ("rom:/mons/M18_0_" for M18_0_00.bfskl) */
static int count_clips(uint16_t base)
{
    const wchar_t *p0 = path_of(base);
    size_t n = wcsnlen(p0, 127), stem;
    int k;
    if (n < 9 || _wcsicmp(p0 + n - 8, L"00.bfskl")) return path_ends(base, L".bfskl") ? 1 : 0;
    stem = n - 8;
    for (k = 1; k < 64; k++) {
        const wchar_t *p = path_of(base + k);
        if (!path_ends(base + k, L".bfskl") || wcsncmp(p, p0, stem)) break;
    }
    return k;
}

/* the portrait slot of a list entry: by char id (pc_slot_of_char), else by name, so another body of the same
 * person ("Leon (322)") shows that person's portrait; pnames[slot] = the name plate's text of each slot */
static int portrait_slot(int id, const char *name, char pnames[PC_ROWS][48])
{
    int slot = pc_slot_of_char(id), k;
    if (slot || !name[0] || name[0] == '?') return slot;
    for (k = 1; k < PC_ROWS; k++)
        if (pnames[k][0] && !strcmp(pnames[k], name)) return k;
    return 0;
}

static void build_list(void)
{
    const uint8_t *data = (const uint8_t *)((LoadFn)RF4(CM_RVA_nsFileArchive_Load))(CM_ARC_NPC_PARAM, 2, 0, 0);
    int id, i, n = 0;
    char pnames[PC_ROWS][48];
    if (!data) return;
    for (i = 0; i < PC_ROWS; i++) {
        pnames[i][0] = 0;
        if (pc_char_of_slot(i)) load_name(pc_char_of_slot(i), pnames[i], sizeof pnames[i]);
    }
    memset(s_list, 0, sizeof s_list);
    s_list[0].kind = 0;
    strcpy_s(s_list[0].name, sizeof s_list[0].name, "Default (your save's character)");
    n = 1;
    for (id = 310; id <= 311; id++) {   /* the main characters' own bodies (rf3NpcParam "Earthmate" 310 Lest / 311 Frey) */
        const uint8_t *rec = data + 308 * id + 28;
        int16_t mi = *(const int16_t *)(rec + 272), si = *(const int16_t *)(rec + 274);
        uint16_t model = (uint16_t)(mi + 933);
        if (mi == -1 || si != -1 || (model != PC_MODEL_LEST && model != PC_MODEL_FREY) || !path_ends(model, L".bfres")) continue;
        s_list[n].id = (uint16_t)id;
        s_list[n].model = model;
        s_list[n].kind = 1;
        strcpy_s(s_list[n].name, sizeof s_list[n].name, model == PC_MODEL_LEST ? "Lest" : "Frey");
        n++;
    }
    for (int pass = 1; pass <= 2; pass++) {   /* human rigs first, then own rigs */
        for (id = 1; id < CM_PARAM_COUNT && n < MAX_ENTRIES; id++) {
            const uint8_t *rec = data + 308 * id + 28;   /* = the CharTemplate (Char_GetTemplate) */
            int16_t mi = *(const int16_t *)(rec + 272), si = *(const int16_t *)(rec + 274);
            uint16_t model, clip = 0;
            int kind, nc = 0, dup = 0;
            Entry *e;
            if (mi == -1 || si == 0) continue;
            model = (uint16_t)(mi + ((uint16_t)(id - 48) <= 0xCD ? 12584 : 933));   /* as the transform computes it */
            if (!path_ends(model, L".bfres")) continue;                             /* texture rows crash Resource_AttachToTask */
            if (model == PC_MODEL_LEST || model == PC_MODEL_FREY) continue;         /* Lest / Frey: added above */
            kind = si == -1 ? 1 : 2;
            if (kind != pass) continue;
            if (kind == 2) {
                clip = (uint16_t)(si + 12584);
                nc = count_clips(clip);
                if (nc < 4) continue;                                               /* no walk/run: not playable */
            }
            for (i = 1; i < n; i++)   /* the same body twice (travellers, soldiers, re-used bosses) */
                if (s_list[i].model == model && s_list[i].clipBase == clip) { dup = 1; break; }
            if (dup) continue;
            e = &s_list[n];
            e->id = (uint16_t)id;
            e->model = model;
            e->clipBase = clip;
            e->nClips = (uint8_t)nc;
            e->kind = (uint8_t)kind;
            load_name(id, e->name, sizeof e->name);
            e->pslot = (uint8_t)portrait_slot(id, e->name, pnames);
            if (!e->name[0] || e->name[0] == '?') snprintf(e->name, sizeof e->name, "%s (%d)", e->name[0] ? e->name : "Character", id);
            else
                for (i = 1; i < n; i++)
                    if (!strcmp(s_list[i].name, e->name)) {
                        char tmp[48];
                        snprintf(tmp, sizeof tmp, "%s (%d)", e->name, id);
                        strcpy_s(e->name, sizeof e->name, tmp);
                        break;
                    }
            n++;
        }
    }
    ((ReleaseFn)RF4(CM_RVA_nsFileArchive_Release))(CM_ARC_NPC_PARAM, 0);
    s_count = n;
    MemoryBarrier();
    InterlockedExchange(&s_listReady, 1);
    mp_log("charmodel: %d characters", n - 1);
}

static const Entry *entry_of(int id)
{
    int i;
    if (!s_listReady || id <= 0) return NULL;
    for (i = 1; i < s_count; i++) if (s_list[i].id == id) return &s_list[i];
    return NULL;
}

/* ---------------------------------------------------------------- clip mapping */

/* human clip index (file - anim base, DESIGN: 00_000 .. 00_500) -> index in a monster set */
static int map_index(int h, int n)
{
    int idx, atk = n > 13 ? n - 13 : 0;
    if (h < 0 || h >= HUMAN_CLIPS) idx = 0;
    else if (h <= 12) idx = h;                                    /* wait, fidget, walk, run, hurts, downs, getup, lie */
    else switch (h) {
        case 14: case 22: case 37: case 43: case 51: case 55: case 73: case 91: case 103:
        case 115: case 131: case 154: case 156: case 184:
            idx = 2; break;                                       /* walks (holding, charging, climbing, umbrella) */
        case 15: case 33: case 157: case 182:
            idx = 3; break;                                       /* runs */
        case 16: case 18: case 19: case 20: case 25: case 26:
        case 36: case 42: case 50: case 54: case 72: case 90: case 102: case 114: case 130: case 153: case 183:
            idx = 1; break;                                       /* take, put, set, eat, pick up; charging */
        case 31: case 237: case 240:
            idx = 8; break;                                       /* down, damage down, fall */
        case 234: case 235: case 236:
            idx = 10; break;                                      /* faint */
        default:
            if ((h >= 27 && h <= 30) || (h >= 34 && h <= 154) || (h >= 158 && h <= 181))
                idx = atk ? 13 + h % atk : 1;                     /* tools, weapons, spells, specials */
            else
                idx = 0;                                          /* hold, sleep, ride, emotes, talk */
            break;
    }
    if (idx >= n) idx = (idx >= 13 && n > 1) ? 1 : 0;
    return idx;
}

static float clip_len(void *obj)
{
    uint8_t *res = obj ? AT(uint8_t *, obj, ANIMOBJ_RES) : NULL;
    return res ? (float)(int)AT(float, res, 8) : 0.0f;
}

/* ---------------------------------------------------------------- the monster anim object */

/* Free our object through the game's own Actor_FreeAnimObject (swapped into +368 for the call). Only
 * while the model it was built for is still alive; otherwise it is lost (a few KB). */
static void free_m(uint8_t *liveModel)
{
    if (s_m.obj) {
        if (liveModel && s_m.model == liveModel) {
            void *keep = AT(void *, liveModel, M_ANIM);
            AT(void *, liveModel, M_ANIM) = s_m.obj;
            ((ActorFn)RF4(CM_RVA_Actor_FreeAnimObject))(liveModel);
            AT(void *, liveModel, M_ANIM) = keep;
        } else {
            s_leaks++;
            mp_log("charmodel: model rebuilt under the costume clip; one anim object dropped (%d so far)", s_leaks);
        }
    }
    if (s_m.clip) ((ReleaseFn)RF4(CM_RVA_nsFileArchive_Release))(s_m.clip, 0);
    memset(&s_m, 0, sizeof s_m);
}

/* Bind `clip` into our object with the game's Actor_ApplyAnimArchiveToWidget: our object is swapped into
 * +368 for the call (NULL the first time: the game allocates one) and every field it writes is restored. */
static int bind_m(uint8_t *model, uint16_t clip)
{
    void *arc, *obj, *was;
    uint8_t save[8];
    uint32_t flags;
    float rate;
    void *arcPtr;
    if (!AT(void *, model, M_ATTACHED) || !charmodel_is_clip_file(clip)) return 0;
    if (s_m.obj && s_m.model != model) free_m(NULL);   /* built for an older model: lost */
    arc = ((LoadFn)RF4(CM_RVA_nsFileArchive_Load))(clip, 0x40, 0, 0);
    if (!arc) return 0;
    was = AT(void *, model, M_ANIM);
    arcPtr = AT(void *, model, M_ARCHIVE);
    flags = AT(uint32_t, model, M_FLAGS);
    rate = AT(float, model, M_RATE);
    memcpy(save, (uint8_t *)model + M_TIME_PREV, 8);
    AT(void *, model, M_ANIM) = s_m.obj;
    ((ApplyAnimFn)RF4(CM_RVA_Actor_ApplyAnimArchiveToWidget))(model, arc);
    obj = AT(void *, model, M_ANIM);
    AT(void *, model, M_ANIM) = was;
    AT(void *, model, M_ARCHIVE) = arcPtr;
    AT(uint32_t, model, M_FLAGS) = flags;
    AT(float, model, M_RATE) = rate;
    memcpy((uint8_t *)model + M_TIME_PREV, save, 8);
    if (!obj) { ((ReleaseFn)RF4(CM_RVA_nsFileArchive_Release))(clip, 0); return 0; }
    if (s_m.clip) ((ReleaseFn)RF4(CM_RVA_nsFileArchive_Release))(s_m.clip, 0);
    s_m.obj = obj;
    s_m.model = model;
    s_m.clip = clip;
    s_m.phase = 0;
    return 1;
}

/* Sample our object at time t into the model's pose buffer: Sprite_Tick3DAnimations_Type1 with our
 * object in +368, no secondary animation, a tiny rate (pre-subtracted) and the loop bit (no clamp, no
 * "ended" bit); every field it touches is restored, so the game's clip keeps its own time and flags. */
static void sample_m(uint8_t *model, float t)
{
    void *a1 = AT(void *, model, M_ANIM), *a2 = AT(void *, model, M_ANIM2);
    uint32_t flags = AT(uint32_t, model, M_FLAGS);
    float rate = AT(float, model, M_RATE), tp = AT(float, model, M_TIME_PREV), tc = AT(float, model, M_TIME);
    const float rs = 1.0f / 1024;
    AT(void *, model, M_ANIM) = s_m.obj;
    AT(void *, model, M_ANIM2) = NULL;
    AT(float, model, M_RATE) = rs;
    AT(float, model, M_TIME) = t - rs;
    AT(uint32_t, model, M_FLAGS) = (flags | 4u) & ~2u;
    ((ActorFn)RF4(CM_RVA_Sprite_Tick3DAnimations_Type1))(model);
    AT(void *, model, M_ANIM) = a1;
    AT(void *, model, M_ANIM2) = a2;
    AT(float, model, M_RATE) = rate;
    AT(float, model, M_TIME_PREV) = tp;
    AT(float, model, M_TIME) = tc;
    AT(uint32_t, model, M_FLAGS) = flags;
}

static void remap(uint8_t *a, uint8_t *model, int ticked)
{
    const Entry *e = s_entry;
    uint32_t hid = AT(uint32_t, a, A_ANIM_ID);
    int base = AT(uint16_t, a, A_ANIM_BASE);
    uint16_t want;
    void *hobj;
    float lh, lm, rate, t;
    if (!e || e->kind != 2 || !s_settled || !AT(void *, model, M_ATTACHED)) return;   /* no new object while a map may be torn down */
    if (hid != s_m.lastH) { s_m.lastH = hid; ticked = 1; }   /* a new game clip wrote its first pose: cover it */
    want = (uint16_t)(e->clipBase + map_index(hid ? (int)hid - base : -1, e->nClips));
    if (!s_m.obj || s_m.model != model || s_m.clip != want) {
        if (!bind_m(model, want)) { s_m.valid = 0; return; }
        ticked = 1;   /* the bind wrote the clip's first pose: draw the mapped time now */
    }
    if (!ticked) return;   /* the game did not tick the clip (hit-stop, paused): the pose buffer still holds ours */
    hobj = AT(void *, model, M_ANIM);
    lh = clip_len(hobj);
    lm = clip_len(s_m.obj);
    rate = AT(float, model, M_RATE);
    if (lm <= 0) return;
    if ((AT(uint32_t, model, M_FLAGS) & 4u) || lh <= 0) {   /* looping (walk, run, idle): the monster clip at its own pace */
        s_m.phase += rate;
        while (s_m.phase >= lm) s_m.phase -= lm;
        if (s_m.phase < 0) s_m.phase = 0;
        t = s_m.phase;
        s_m.lastRate = rate;
        s_m.loop = 1;
    } else {                                                 /* one-shot: stretched over the human clip's length */
        t = AT(float, model, M_TIME) / lh * lm;
        if (t > lm - 0.01f) t = lm - 0.01f;
        if (t < 0) t = 0;
        s_m.lastRate = rate * lm / lh;
        s_m.loop = 0;
    }
    sample_m(model, t);
    s_m.lastT = t;
    s_m.valid = 1;
}

/* The player's post-tick (task +0x40), while an own-rig costume is on: the original runs untouched
 * (physics, statuses, hit volumes, transform sync and the human clip's tick), then the mapped monster
 * clip is sampled over the pose. The tick of the human clip is detected by +388 (the previous time,
 * written only by Sprite_Tick3DAnimations_Type1 and the clip bind). */
static void __fastcall cm_posttick(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *model = AT(uint8_t *, a, A_MODEL);
    int armed = 0, ticked;
    float tp = 0;
    if (!s_remapOff && a == s_actor && model && model == AT(uint8_t *, a, A_NODE)) {
        tp = AT(float, model, M_TIME_PREV);
        AT(float, model, M_TIME_PREV) = TIME_SENTINEL;
        armed = 1;
    }
    ((ActorFn)RF4(CM_RVA_Player_PostTick))(actor);
    if (!armed) return;
    if (AT(uint8_t *, a, A_MODEL) != model) return;   /* the model was rebuilt during the post-tick */
    ticked = AT(float, model, M_TIME_PREV) != TIME_SENTINEL;
    if (!ticked) AT(float, model, M_TIME_PREV) = tp;
    __try {
        remap(a, model, ticked);
    } __except (mp_fault_filter(GetExceptionInformation(), "charmodel", "monster costume clips", "monster clips off for this session")) {
        s_remapOff = 1;
    }
}

/* ---------------------------------------------------------------- apply / revert */

static void unwrap(void)
{
    if (s_wrapTask && AT(void *, s_wrapTask, T_POST_TICK) == (void *)cm_posttick)
        AT(void *, s_wrapTask, T_POST_TICK) = RF4(CM_RVA_Player_PostTick);
    s_wrapTask = NULL;
}

static void unhide(uint8_t *a)
{
    uint8_t *stats = a ? AT(uint8_t *, a, A_STATS) : NULL;
    int k;
    for (k = 0; k < 3; k++) {
        uint8_t *t = s_hide[k].task, *w;
        if (t && stats && AT(uint8_t *, stats, STATS_EQ_TASK + 8 * k) == t && !s_hide[k].had && (w = AT(uint8_t *, t, T_WORK)) != NULL)
            AT(uint32_t, w, 32) &= ~EQW_HIDE;
        s_hide[k].task = NULL;
    }
}

/* held models hang on hand / head bones a monster skeleton does not have: hide them (the game's own
 * equip-task bit; mirrored to the other players through PuppetState.equip_hide) */
static void hide_equipment(uint8_t *a)
{
    uint8_t *stats = AT(uint8_t *, a, A_STATS);
    int k;
    if (!stats) return;
    for (k = 0; k < 3; k++) {
        uint8_t *t = AT(uint8_t *, stats, STATS_EQ_TASK + 8 * k), *w;
        if (!t || (w = AT(uint8_t *, t, T_WORK)) == NULL) continue;
        if (s_hide[k].task != t) { s_hide[k].task = t; s_hide[k].had = (AT(uint32_t, w, 32) & EQW_HIDE) != 0; }
        AT(uint32_t, w, 32) |= EQW_HIDE;
    }
}

/* the record keeps the real outfit (Save_SerializePlayerEquipment packs actor +488 into bits 18..23) */
static void keep_outfit_bits(uint8_t *a)
{
    uint8_t *stats = AT(uint8_t *, a, A_STATS);
    uint32_t bits = ((uint32_t)s_realOutfit & 0x3F) << 18;
    uint32_t *rec = (uint32_t *)((uint8_t *)RF4(CM_RVA_g_playerEquipmentBonus) + 32);
    *rec = (*rec & ~0xFC0000u) | bits;
    if (stats) AT(uint32_t, stats, STATS_RECORD_FLAGS) = (AT(uint32_t, stats, STATS_RECORD_FLAGS) & ~0xFC0000u) | bits;
}

/* ---------------------------------------------------------------- outfits in costume */

/* Costume variants follow each base model (NPC_PLAYER_00 +1 _PAJAMA, +2 _SWIM, +3 _WED, +4 _Z_BATH, ...).
 * The selected suffix is looked up among the 24 files after the costume's model; no match = plain model. */
static void outfit_label(const char *suffix, char *name, size_t cap)
{
    size_t i;
    int upper = 1;
    if (!_stricmp(suffix, "PAJAMA")) { strcpy_s(name, cap, "Pyjama"); return; }
    if (!_stricmp(suffix, "SWIM"))   { strcpy_s(name, cap, "Swimsuit"); return; }
    if (!_stricmp(suffix, "WED"))    { strcpy_s(name, cap, "Wedding"); return; }
    if (!_stricmp(suffix, "Z_BATH")){ strcpy_s(name, cap, "Bath"); return; }
    strncpy_s(name, cap, suffix, _TRUNCATE);
    for (i = 0; name[i]; i++) {
        if (name[i] == '_') { name[i] = ' '; upper = 1; }
        else { name[i] = (char)(upper ? toupper((unsigned char)name[i]) : tolower((unsigned char)name[i])); upper = 0; }
    }
}

static void costume_variants(const Entry *e)
{
    const wchar_t *base, *p;
    size_t n;
    int k, ready = table_ok();
    uint16_t model = e ? e->model : UINT16_MAX;
    if (s_outfitCacheValid && s_outfitCacheModel == model && s_outfitCacheReady == ready) return;
    s_outfitCount = 1;
    strcpy_s(s_outfitNames[0], sizeof s_outfitNames[0], "Default");
    s_outfitSuffixes[0][0] = 0;
    s_outfitFiles[0] = e ? e->model : 0;
    if (e && ready) {
        base = path_of(e->model); n = wcsnlen(base, 127);
        if (n >= 7 && !_wcsicmp(base + n - 6, L".bfres")) {
            for (k = 1; k <= 24 && s_outfitCount < 25; k++) {
                p = path_of(e->model + k);
                if (!_wcsnicmp(p, base, n - 6) && p[n - 6] == L'_' && path_ends(e->model + k, L".bfres")) {
                    size_t pn = wcsnlen(p, 127), suffixLen = pn - (n - 5) - 6;
                    char suffix[32];
                    wchar_t suffixWide[32];
                    if (!suffixLen || suffixLen > 31) continue;
                    s_outfitFiles[s_outfitCount] = e->model + k;
                    wmemcpy(suffixWide, p + n - 5, suffixLen);
                    suffixWide[suffixLen] = 0;
                    wcstombs_s(NULL, suffix, sizeof suffix, suffixWide, _TRUNCATE);
                    strcpy_s(s_outfitSuffixes[s_outfitCount], sizeof s_outfitSuffixes[s_outfitCount], suffix);
                    outfit_label(suffix, s_outfitNames[s_outfitCount], sizeof s_outfitNames[s_outfitCount]);
                    s_outfitCount++;
                }
            }
        }
    }
    s_outfitCacheModel = model;
    s_outfitCacheReady = ready;
    s_outfitCacheValid = 1;
}

static uint16_t costume_file(const Entry *e)
{
    int i;
    if (!e || !s_costumeOutfit[0]) return e ? e->model : 0;
    costume_variants(e);
    for (i = 1; i < s_outfitCount; i++)
        if (!_stricmp(s_outfitSuffixes[i], s_costumeOutfit)) return (uint16_t)s_outfitFiles[i];
    return e->model;
}

/* what Actor_ApplyNpcOutfitVariant does to change the body: Resource_AttachToTask (a new, hidden,
 * unanimated model and signal slot), then the actor's +0x48 callback (Player_AnimEndTransition for the
 * player: binds a clip and goes on with the state machine) */
static void attach_costume_file(uint8_t *a, uint16_t file)
{
    ActorFn cb;
    free_m(AT(uint8_t *, a, A_MODEL));                                     /* the costume clip object belongs to the old model */
    ((AttachFn)RF4(CM_RVA_Resource_AttachToTask))(a, file, 1);
    cb = AT(ActorFn, a, A_CB_ANIM_END);
    if (cb) cb(a);
}

/* attach the independently selected costume file now (the char_change task is not involved) */
static void show_outfit(uint8_t *a)
{
    uint16_t want = costume_file(s_entry);
    s_wantRes = want;
    if (!want || AT(uint32_t, a, A_CONTROL) & CF_CHAR_CHANGE) return;   /* the pending change attaches; the tick follows */
    if (AT(uint32_t, a, A_MODEL_RES) == want) return;
    attach_costume_file(a, want);
    mp_log("charmodel: costume file %u", want);
}

/* The only Resource_AttachToTask call inside Actor_ApplyNpcOutfitVariant: suppressed while that call
 * runs against the real character (s_dry), passed through otherwise. */
static void __fastcall cm_attach_hook(void *actor, int index, int mode)
{
    if (s_dry && (uint8_t *)actor == s_dry) return;
    ((AttachFn)RF4(CM_RVA_Resource_AttachToTask))(actor, index, mode);
}

/* Actor_ApplyNpcOutfitVariant (wardrobe, swimsuit festival, script ops 25/26, party outfit ops,
 * Npc_SetOutfitFlagsAndApplyVariant). On the costumed player the game's own rules run against the real
 * character: +0x22C = the real model + 1 and +488 = the real outfit for the call, its attach is
 * suppressed, and what it leaves in +488 is the new real outfit (saved through the record bits and
 * charmodel_presave). Then the costume lock is put back and the costume's own variant is shown. */
static int64_t __fastcall cm_outfit_hook(void *actor, uint32_t variant)
{
    uint8_t *a = (uint8_t *)actor;
    int64_t r;
    uint16_t now;
    if (!s_ok || !s_cur || !s_entry || a != s_actor || s_dry || AT(int32_t, a, A_OUTFIT_BASE) != OUTFIT_LOCK
        || s_realBase <= 1 || s_realBase == OUTFIT_LOCK)
        return s_outfitOrig(actor, variant);
    AT(int32_t, a, A_OUTFIT_BASE) = s_realBase;
    AT(uint16_t, a, A_OUTFIT) = s_realOutfit;
    s_dry = a;
    r = s_outfitOrig(actor, variant);
    s_dry = NULL;
    now = AT(uint16_t, a, A_OUTFIT);
    AT(uint16_t, a, A_OUTFIT) = 0;
    AT(int32_t, a, A_OUTFIT_BASE) = OUTFIT_LOCK;
    if (now != s_realOutfit) {
        mp_log("charmodel: outfit %u -> %u while in costume (kept for your own character)", s_realOutfit, now);
        s_realOutfit = now;
        keep_outfit_bits(a);
        s_varFails = 0;
        show_outfit(a);
    }
    return r;
}

/* entry detour: E9 at +0xA49B0 -> thunk -> cm_outfit_hook; trampoline = the 5 displaced bytes
 * (mov [rsp+10h], rbx: position-independent) + jmp back to +0xA49B5 */
static void install_outfit_hook(void)
{
    static const uint8_t head[16] = { 0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x48,0x89,0x74,0x24,0x20,0x57 };
    uint8_t *site = (uint8_t *)RF4(CM_RVA_Actor_ApplyNpcOutfitVariant), *thunk, *tramp, jmp[5];
    int32_t rel;
    if (memcmp(site, head, sizeof head)) { mp_log("charmodel: Actor_ApplyNpcOutfitVariant has unexpected bytes; outfits stay locked in costume"); return; }
    if (!hook_call(CM_RVA_OutfitAttachSite, CM_RVA_Resource_AttachToTask, (void *)cm_attach_hook)) {
        mp_log("charmodel: outfit attach site not as expected; outfits stay locked in costume");
        return;
    }
    thunk = exec_alloc(16);
    tramp = exec_alloc(32);
    if (!thunk || !tramp) { mp_log("charmodel: no thunk memory; outfits stay locked in costume"); return; }
    thunk[0] = 0xFF; thunk[1] = 0x25; *(uint32_t *)(thunk + 2) = 0; *(uint64_t *)(thunk + 6) = (uint64_t)(uintptr_t)cm_outfit_hook;
    memcpy(tramp, head, 5);
    tramp[5] = 0xFF; tramp[6] = 0x25; *(uint32_t *)(tramp + 7) = 0; *(uint64_t *)(tramp + 11) = (uint64_t)(uintptr_t)(site + 5);
    FlushInstructionCache(GetCurrentProcess(), thunk, 16);
    FlushInstructionCache(GetCurrentProcess(), tramp, 32);
    s_outfitOrig = (OutfitFn)(void *)tramp;
    rel = (int32_t)(thunk - (site + 5));
    jmp[0] = 0xE9; memcpy(jmp + 1, &rel, 4);
    if (!patch_bytes(CM_RVA_Actor_ApplyNpcOutfitVariant, head, jmp, 5, "Actor_ApplyNpcOutfitVariant entry (outfits in costume)")) return;
    s_outfitHooked = 1;
}

/* ---------------------------------------------------------------- the camp menu figure */

/* The Equipment tab's 3D figure is its own actor: rf4CampMenuEquip_Step29_SpawnFigurineAndButton spawns it
 * through Actor_SpawnByCharIdWithVariantAndScale(task, 0, 0, 11264, 0) (Actor_SpawnAtPos char 0 = a
 * "char_npc" Lest/Frey by the player's control flag, then the player's outfit +488 through
 * Actor_ApplyNpcOutfitVariant), and plays ordinal 1 on it. Dressed here the way Actor_ApplyNpcOutfitVariant
 * changes its body: Resource_AttachToTask(figure, file, 1), then its +0x48 callback
 * (Npc_FinalizeTeleportAndNotify: binds an idle clip, idle state). The figure gets the costume file the
 * player shows (its independently selected variant), the player's scale (the transform's rf3NpcParam +28,
 * times the menu's 11264), and for the human rig the player's clip set (14497 / 14255 by gender). */
static void dress_figure(uint8_t *f, uint8_t *a, uint32_t scale)
{
    const Entry *e = s_entry;
    uint16_t file = s_wantRes ? s_wantRes : e->model;
    ActorFn cb;
    int k;
    if (!(AT(uint8_t, f, A_FLAGS) & 8) || !AT(void *, f, A_NODE) || !charmodel_is_model_file(file)) return;
    if (!scale) scale = 11264;
    AT(uint16_t, f, A_MODEL_BASE) = e->model;
    AT(int32_t, f, A_OUTFIT_BASE) = OUTFIT_LOCK;   /* no outfit variant of the Lest/Frey files on top of it */
    AT(uint16_t, f, A_OUTFIT) = 0;
    if (e->kind == 1) AT(uint16_t, f, A_ANIM_BASE) = AT(uint16_t, a, A_ANIM_BASE);
    for (k = 0; k < 3; k++)
        AT(int32_t, f, A_SCALE + 4 * k) = (int32_t)(((int64_t)AT(int32_t, a, A_SCALE + 4 * k) * scale) >> 12);
    ((AttachFn)RF4(CM_RVA_Resource_AttachToTask))(f, file, 1);
    cb = AT(ActorFn, f, A_CB_ANIM_END);
    if (cb) cb(f);
    s_fig = f;
    s_figChar = s_cur;
    mp_log("charmodel: camp menu figure wears %s (file %u)", e->name, file);
}

/* call site +0x23569 (was call [Companion_SpawnCharByIdAndVariant_fp]): the game's spawn, then the costume */
static void *__fastcall cm_figure_spawn(void *parent, uint32_t chr, uint32_t variant, uint32_t scale, uint8_t team)
{
    void *t = RF4V(FigSpawnFn, CM_RVA_fp_SpawnCharByIdAndVariant)(parent, chr, variant, scale, team);
    uint8_t *a = s_ok ? party()[0] : NULL, *f;
    s_fig = NULL;
    if (!t || (uint16_t)chr || s_figOff || !s_cur || !s_entry || !a || a != s_actor || s_suspended) return t;
    f = AT(uint8_t *, t, T_WORK);
    if (!f) return t;
    __try {
        dress_figure(f, a, scale);
    } __except (mp_fault_filter(GetExceptionInformation(), "charmodel", "the camp menu figure", "it shows your own character from now on")) {
        s_figOff = 1;
        s_fig = NULL;
    }
    return t;
}

/* Own rig, every frame from BagMenu_TickSyncEquipIcons (before the figure's pose update): the figure keeps
 * the human clip set, so the game's own binds (ordinal 1 after the spawn, the first tick's idle pick) are
 * human clips; once one is bound, the monster's wait clip (its set +0, index 0) is bound instead with
 * Player_StartAnimSequence(figure, 1) over the monster set, looping (the pose update and the idle state only
 * rebind an ended, non-looping clip). Held items are hidden as on the field player. */
static void __fastcall cm_figure_tick(void *task)
{
    const Entry *e = s_entry;
    uint8_t *f, *stats, *node;
    int k;
    if (!task || !s_fig || s_figOff || !e || e->kind != 2 || s_figChar != s_cur) return;
    __try {
        f = AT(uint8_t *, task, T_WORK);
        if (f != s_fig || !(node = AT(uint8_t *, f, A_NODE)) || !AT(void *, f, A_MODEL)) return;
        if ((stats = AT(uint8_t *, f, A_STATS)) != NULL)
            for (k = 0; k < 3; k++) {
                uint8_t *t = AT(uint8_t *, stats, STATS_EQ_TASK + 8 * k), *w;
                if (t && (w = AT(uint8_t *, t, T_WORK)) != NULL) AT(uint32_t, w, 32) |= EQW_HIDE;
            }
        if (AT(uint32_t, f, A_ANIM_ID) != e->clipBase && AT(uint16_t, f, A_ANIM_BASE)) {
            uint16_t base = AT(uint16_t, f, A_ANIM_BASE);
            AT(uint16_t, f, A_ANIM_BASE) = e->clipBase;
            ((StartAnimFn)RF4(CM_RVA_Player_StartAnimSequence))(f, 1);
            AT(uint16_t, f, A_ANIM_BASE) = base;   /* +0x1D0 keeps the monster file: the next clear releases it */
            AT(uint32_t, AT(uint8_t *, f, A_NODE), M_FLAGS) |= 4u;
        }
    } __except (mp_fault_filter(GetExceptionInformation(), "charmodel", "the camp menu figure", "its clip faulted; it shows your own character from now on")) {
        s_figOff = 1;
    }
}

/* Both sites are "call [rip+fp]" (6 bytes) -> "call thunk; nop". The spawn thunk jumps to cm_figure_spawn
 * (an ordinary call: same arguments). The tick thunk keeps rcx, rdx, r8, r9, xmm0..5 and the stack as the
 * site left them (the pose update reads its angle and height flag from the caller's stack slots and xmm2/3),
 * calls cm_figure_tick(rcx), then jumps through the game's pointer. */
static void install_figure_hooks(void)
{
    uint8_t *spawnSite = (uint8_t *)RF4(CM_RVA_FigureSpawnSite), *tickSite = (uint8_t *)RF4(CM_RVA_FigureTickSite);
    uint8_t *ts, *tt, call[6];
    int n = 0, k;
    int32_t rel;
    if (memcmp(spawnSite, s_figSpawnBytes, 6) || memcmp(tickSite, s_figTickBytes, 6)
        || memcmp(RF4(CM_RVA_Player_StartAnimSequence), s_startAnimHead, sizeof s_startAnimHead)) {
        mp_log("charmodel: camp menu figure sites have unexpected bytes; the figure shows your own character");
        return;
    }
    ts = exec_alloc(16);
    tt = exec_alloc(128);
    if (!ts || !tt) { mp_log("charmodel: no thunk memory; the camp menu figure shows your own character"); return; }
    ts[0] = 0xFF; ts[1] = 0x25; *(uint32_t *)(ts + 2) = 0; *(uint64_t *)(ts + 6) = (uint64_t)(uintptr_t)cm_figure_spawn;
    tt[n++] = 0x51; tt[n++] = 0x52; tt[n++] = 0x41; tt[n++] = 0x50; tt[n++] = 0x41; tt[n++] = 0x51;   /* push rcx, rdx, r8, r9 */
    tt[n++] = 0x48; tt[n++] = 0x81; tt[n++] = 0xEC; *(uint32_t *)(tt + n) = 0x88; n += 4;          /* sub rsp, 88h (16-aligned) */
    for (k = 0; k < 6; k++) {                                                                        /* movups [rsp+20h+16k], xmmk */
        tt[n++] = 0x0F; tt[n++] = 0x11; tt[n++] = (uint8_t)(0x44 | (k << 3)); tt[n++] = 0x24; tt[n++] = (uint8_t)(0x20 + 16 * k);
    }
    tt[n++] = 0x48; tt[n++] = 0xB8; *(uint64_t *)(tt + n) = (uint64_t)(uintptr_t)cm_figure_tick; n += 8;   /* mov rax, fn */
    tt[n++] = 0xFF; tt[n++] = 0xD0;                                                                  /* call rax */
    for (k = 0; k < 6; k++) {                                                                        /* movups xmmk, [rsp+20h+16k] */
        tt[n++] = 0x0F; tt[n++] = 0x10; tt[n++] = (uint8_t)(0x44 | (k << 3)); tt[n++] = 0x24; tt[n++] = (uint8_t)(0x20 + 16 * k);
    }
    tt[n++] = 0x48; tt[n++] = 0x81; tt[n++] = 0xC4; *(uint32_t *)(tt + n) = 0x88; n += 4;          /* add rsp, 88h */
    tt[n++] = 0x41; tt[n++] = 0x59; tt[n++] = 0x41; tt[n++] = 0x58; tt[n++] = 0x5A; tt[n++] = 0x59;   /* pop r9, r8, rdx, rcx */
    tt[n++] = 0x48; tt[n++] = 0xB8; *(uint64_t *)(tt + n) = (uint64_t)(uintptr_t)RF4(CM_RVA_fp_PreviewSetPosition); n += 8;
    tt[n++] = 0xFF; tt[n++] = 0x20;                                                                  /* jmp [rax] */
    FlushInstructionCache(GetCurrentProcess(), ts, 16);
    FlushInstructionCache(GetCurrentProcess(), tt, 128);
    call[0] = 0xE8; call[5] = 0x90;
    rel = (int32_t)(tt - (tickSite + 5)); memcpy(call + 1, &rel, 4);
    if (!patch_bytes(CM_RVA_FigureTickSite, s_figTickBytes, call, 6, "camp menu figure tick (costume clip)")) return;
    rel = (int32_t)(ts - (spawnSite + 5)); memcpy(call + 1, &rel, 4);
    if (!patch_bytes(CM_RVA_FigureSpawnSite, s_figSpawnBytes, call, 6, "camp menu figure spawn (costume)")) return;
    s_figHooked = 1;
}

/* ---------------------------------------------------------------- portraits and face icons */

typedef uint32_t (__fastcall *ComposeFn)(uint32_t slot, uint32_t face, uint32_t state, uint16_t *out, uint32_t gender, void *portrait);
typedef uint32_t (__fastcall *RowFn)(uint32_t slot, void *portrait);
typedef void     (__fastcall *HudIconFn)(uint32_t icon);
typedef void     (__fastcall *MapIconFn)(void *unused, uint32_t icon);

static int  s_portraitTried, s_portraitHooked, s_portraitOff, s_portraitLogged, s_statusHooked, s_iconsOk, s_iconsOff;
static volatile LONG s_statusIcon;   /* the status window's face icon (0 = Lest/Frey); read by its thunk */

/* the player's portrait (slot, face, state) -> the costume character's: its slot; the face with the same
 * base mood (pc_map_face); states 2..4 (swimsuit, room, wedding) only when the character has that body, else 0; the SP
 * portraits (state 1 / 5, face ids 255 / 254) -> its normal face */
static void map_portrait(uint32_t *slot, uint32_t *face, uint32_t *state, void *portrait)
{
    const uint16_t *rows = (const uint16_t *)RF4(CM_RVA_g_portraitRows);
    int sl = s_entry->pslot, rowT = sl + 1, rowMc, st = (uint8_t)*state, f = (uint16_t)*face, g, nTg;
    const uint16_t *t;
    uint16_t base;
    if (rowT >= PC_ROWS) return;
    t = rows + 6 * rowT;
    if (!t[0] || !t[1]) return;
    rowMc = (int)(((RowFn)RF4(CM_RVA_EmotePortrait_ResolveSpriteRow))(0, portrait) & 0xFFFF);
    if (rowMc > 1) return;
    if (st == 1 || st >= 5) { st = 0; f = 0; }
    else if (st && !pc_body_ok(path_of(t[0]), path_of((uint32_t)t[0] + (uint32_t)st), st)) st = 0;
    base = t[1 + st] ? t[1 + st] : t[1];
    nTg = pc_face_count(base, rows, path_of);
    g = pc_map_face(f, rowMc, nTg);
    if (!s_portraitLogged) {
        s_portraitLogged = 1;
        mp_log("charmodel: your dialogue portrait is %s's (slot %d; face %d -> %d, state %u -> %d)",
               s_entry->name, sl, f, g, (uint8_t)*state, st);
    }
    *slot = (uint32_t)sl;
    *face = (uint32_t)g;
    *state = (uint32_t)st;
}

/* EmotePortrait_Show's story-mode compose (call +0x1D8C53; the save menu calls ComposeContent itself with a
 * gender and is not affected). Slot 0 is this PC's player (dialogue, the player's own shop line); every
 * other slot (the villager talking) passes through. Newlywed mode's E-mote portraits do not come here. */
/* the player's portrait (slot 0) is swapped for the costume's now: a costume with art, this PC's own player,
 * story mode (Newlywed mode draws E-mote portraits by row, which are left alone), and the portrait object (if
 * any) without the save menu's gender override (+100) and without an E-mote player (+16) */
static int portrait_swapped(const uint8_t *portrait)
{
    uint8_t *a;
    if (!s_portraitHooked || s_portraitOff || !s_ok || !s_cur || !s_entry || !s_entry->pslot || s_suspended) return 0;
    if ((a = party()[0]) == NULL || a != s_actor) return 0;
    if (RF4V(uint32_t, CM_RVA_g_saveConfigFlags) & 0x40) return 0;
    if (portrait && (AT(int32_t, portrait, 100) || AT(void *, portrait, 16))) return 0;
    return 1;
}

static uint32_t __fastcall cm_portrait_compose(uint32_t slot, uint32_t face, uint32_t state, uint16_t *out, uint32_t gender, void *portrait)
{
    uint32_t sl = slot, fc = face, st = state;
    if (!(uint8_t)slot && !(uint16_t)gender && portrait_swapped((const uint8_t *)portrait)) {
        __try {
            map_portrait(&sl, &fc, &st, portrait);
        } __except (mp_fault_filter(GetExceptionInformation(), "charmodel", "costume portraits", "your own portrait from now on")) {
            s_portraitOff = 1;
            sl = slot; fc = face; st = state;
        }
    }
    return ((ComposeFn)RF4(CM_RVA_EmotePortrait_ComposeContent))(sl, fc, st, out, gender, portrait);
}

/* Everything else the portrait draws is placed by row and slot, not by the files it shows: the face sprite's
 * offset on the body (+0x4DABA0 per row, EmotePortrait_ResolveOffsetWithPerCharOverrides +0x1D9280) and pivot
 * (+0x4DA580 per row), the body's pivot for slots 4/6/17/20/21 and Margaret's x + 26 (EmotePortrait_SetPosition
 * +0x1D83B0, which reads the slot from the portrait's +36), the spawn height (+0x4D58D8 per row,
 * EmotePortrait_SpawnPositioned +0x1D8110), the mood icons' anchor (EmotePortrait_TickTask) and the blush
 * overlay emo_SHY_<row> (ActionConstructor_Action186 +0xC5FE0). With only the files swapped, the costume's
 * face square was drawn where the player's face sits. So, while the portrait is swapped: SetPosition runs with
 * +36 = the costume's slot (put back after; +36 also identifies the speaker, so it stays 0 otherwise), and the
 * row the other places ask for slot 0 is the costume's row. */
static uint32_t __fastcall cm_portrait_row(uint32_t slot, void *portrait)
{
    if (!(uint16_t)slot && portrait_swapped((const uint8_t *)portrait)) return (uint32_t)s_entry->pslot + 1;
    return ((RowFn)RF4(CM_RVA_EmotePortrait_ResolveSpriteRow))(slot, portrait);
}

/* the blush overlay file is 2145 + row: only rows that have one (emo_SHY_*; rows 28/29 run into other icons) */
static uint32_t __fastcall cm_portrait_row_shy(uint32_t slot, void *portrait)
{
    uint32_t row = cm_portrait_row(slot, portrait);
    if (row > 1 && !wcsstr(path_of(CM_ARC_EMO_SHY + row), L"emo_SHY_"))
        row = ((RowFn)RF4(CM_RVA_EmotePortrait_ResolveSpriteRow))(slot, portrait);
    return row;
}

typedef void (__fastcall *SetPosFn)(void *portrait, uint32_t x, uint32_t y);

static void __fastcall cm_portrait_setpos(void *portrait, uint32_t x, uint32_t y)
{
    uint8_t *p = (uint8_t *)portrait;
    if (p && !AT(uint16_t, p, 36) && portrait_swapped(p)) {
        uint16_t sl = s_entry->pslot;
        AT(uint16_t, p, 36) = sl;
        ((SetPosFn)RF4(CM_RVA_EmotePortrait_SetPosition))(portrait, x, y);
        if (AT(uint16_t, p, 36) == sl) AT(uint16_t, p, 36) = 0;
        return;
    }
    ((SetPosFn)RF4(CM_RVA_EmotePortrait_SetPosition))(portrait, x, y);
}

/* the costume's face icons (0 = Lest/Frey): its own, else those of the person whose portrait it shows */
static int hud_icon_of(const Entry *e)
{
    int i = e ? (pc_mc_hud_icon(e->model) ? pc_mc_hud_icon(e->model) : pc_hud_icon(e->id)) : 0;
    return (!i && e && e->pslot) ? pc_hud_icon(pc_char_of_slot(e->pslot)) : i;
}

static int map_icon_of(const Entry *e)
{
    int i = e ? (pc_mc_map_icon(e->model) ? pc_mc_map_icon(e->model) : pc_map_icon(e->id)) : 0;
    return (!i && e && e->pslot) ? pc_map_icon(pc_char_of_slot(e->pslot)) : i;
}

/* puppet.c: the minimap face icon of the costume another player wears, from its model (PuppetState
 * .model_base = actor +0x220, which Player_TransformToCharacterById sets to the costume's model); 0 = no
 * costume of the list, or one without a face icon: the caller keeps Lest/Frey */
int charmodel_map_icon_of_model(uint32_t model)
{
    int i;
    if (!s_listReady || !model) return 0;
    for (i = 1; i < s_count; i++) if (s_list[i].model == model) return map_icon_of(&s_list[i]);
    return 0;
}

/* The HUD face icon (g_fMenuTask work +200) and the minimap's player icon (g_minimapTask work +168) while a
 * costume is on. Player_TransformToCharacterById retargets the HUD icon for chars 1..25 and 309 only and
 * keeps the minimap's Lest/Frey icon, and both widgets are built again with Lest/Frey (f_menu_BuildWidgets,
 * MiniMap_BuildInitialIcons). Whenever one shows a Lest/Frey icon (widget +0 = file), the game's own setters
 * put the costume's there; the revert's transform puts Lest/Frey back. */
static void keep_icons(void)
{
    int hud = hud_icon_of(s_entry), map = map_icon_of(s_entry);
    uint8_t *task, *w;
    uint32_t *wid;
    if (!s_iconsOk || s_iconsOff) return;
    /* not on the title screen: it runs the minimap task too (MiniMap_Tick -> TitleMenu_Tick), and setting
     * the player icon there drew the costume's face over the title menu (2026-10-22) */
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & (GSF_TITLE_MODE | 0x401000u)) return;
    __try {
        if (hud && (task = RF4V(uint8_t *, CM_RVA_g_fMenuTask)) != NULL && (w = AT(uint8_t *, task, T_WORK)) != NULL
            && (wid = AT(uint32_t *, w, 200)) != NULL && (wid[0] == 4032 || wid[0] == 4033))
            ((HudIconFn)RF4(CM_RVA_HudFaceIconRetarget))((uint32_t)hud);
        if (map && (task = RF4V(uint8_t *, CM_RVA_g_minimapTask)) != NULL && (w = AT(uint8_t *, task, T_WORK)) != NULL
            && (wid = AT(uint32_t *, w, 168)) != NULL && AT(void *, wid, 8) && (wid[0] == 4062 || wid[0] == 4063))
            ((MapIconFn)RF4(CM_RVA_Minimap_SetIconSpriteAndScale))(NULL, (uint32_t)map);
    } __except (mp_fault_filter(GetExceptionInformation(), "charmodel", "costume face icons", "Lest/Frey icons from now on")) {
        s_iconsOff = 1;
    }
}

/* +0x68848 in StatusWindow_SpawnPlayerFaceIcon (the camp, craft and storage menus' status window):
 * "add ecx, 0FC1h; mov [rax+4], ecx" (ecx = 0 / -1 by gender -> face_PC01 / face_PC00) becomes a call of
 * this thunk + 4 nops: the same, with the costume's face icon when s_statusIcon is set. Only rcx/rdx
 * change; the rest of the function reads neither. */
/* every EmotePortrait_SetPosition call (spawn, tick, shop, quest board, title) and the row calls of the spawn
 * height, the mood icons and the blush overlay; all are E8 calls checked by hook_call. The costume portrait is
 * turned on only when all of them are in place (a portrait half swapped is what this fixes). */
static int install_layout_hooks(void)
{
    static const uint32_t posSites[8] = { 0x1D8285, 0x1D9B61, 0x3A7E6, 0x3A862, 0x3BF78, 0x3C01A, 0x15408B, 0x154139 };
    static const uint32_t rowSites[2] = { 0x1D8232 /* SpawnPositioned: height */, 0x1D96A5 /* TickTask: mood icons */ };
    const uint8_t *b;
    int i;
    for (i = 0; i < 8; i++) {   /* all checked before any is changed */
        b = (const uint8_t *)RF4(posSites[i]);
        if (b[0] != 0xE8 || b + 5 + *(const int32_t *)(b + 1) != (const uint8_t *)RF4(CM_RVA_EmotePortrait_SetPosition)) return 0;
    }
    for (i = 0; i < 3; i++) {
        b = (const uint8_t *)RF4(i < 2 ? rowSites[i] : 0xC6121);
        if (b[0] != 0xE8 || b + 5 + *(const int32_t *)(b + 1) != (const uint8_t *)RF4(CM_RVA_EmotePortrait_ResolveSpriteRow)) return 0;
    }
    for (i = 0; i < 8; i++)
        if (!hook_call(posSites[i], CM_RVA_EmotePortrait_SetPosition, (void *)cm_portrait_setpos)) return 0;
    for (i = 0; i < 2; i++)
        if (!hook_call(rowSites[i], CM_RVA_EmotePortrait_ResolveSpriteRow, (void *)cm_portrait_row)) return 0;
    return hook_call(0xC6121, CM_RVA_EmotePortrait_ResolveSpriteRow, (void *)cm_portrait_row_shy);
}

static void install_portrait_hooks(void)
{
    const uint16_t *rows = (const uint16_t *)RF4(CM_RVA_g_portraitRows);
    uint8_t *site, *th, call[9];
    int n = 0;
    int32_t rel;
    if (memcmp(RF4(CM_RVA_EmotePortrait_ResolveSpriteRow), s_rowHead, sizeof s_rowHead)
        || rows[0] != 2371 || rows[1] != 2376 || rows[6] != 2457 || rows[7] != 2462 || !wcsstr(path_of(rows[1]), L"_face_"))
        mp_log("charmodel: portrait tables not as expected; dialogue shows your own portrait");
    else if (!install_layout_hooks())
        mp_log("charmodel: portrait layout sites not as expected; dialogue shows your own portrait");
    else if (hook_call(CM_RVA_PortraitComposeSite, CM_RVA_EmotePortrait_ComposeContent, (void *)cm_portrait_compose))
        s_portraitHooked = 1;
    s_iconsOk = !memcmp(RF4(CM_RVA_HudFaceIconRetarget), s_hudIconHead, sizeof s_hudIconHead)
             && !memcmp(RF4(CM_RVA_Minimap_SetIconSpriteAndScale), s_mapIconHead, sizeof s_mapIconHead);
    if (!s_iconsOk) mp_log("charmodel: HUD / minimap icon setters not as expected; they keep the game's icons");
    site = (uint8_t *)RF4(CM_RVA_StatusFaceIconSite);
    if (memcmp(site, s_statusIconBytes, sizeof s_statusIconBytes)) {
        mp_log("charmodel: status window face icon site not as expected; it shows Lest/Frey");
        return;
    }
    if (!(th = exec_alloc(48))) return;
    th[n++] = 0x81; th[n++] = 0xC1; *(uint32_t *)(th + n) = 0xFC1; n += 4;                         /* add ecx, 0FC1h */
    th[n++] = 0x48; th[n++] = 0xBA; *(uint64_t *)(th + n) = (uint64_t)(uintptr_t)&s_statusIcon; n += 8; /* mov rdx, &s_statusIcon */
    th[n++] = 0x8B; th[n++] = 0x12;                                                                  /* mov edx, [rdx] */
    th[n++] = 0x85; th[n++] = 0xD2;                                                                  /* test edx, edx */
    th[n++] = 0x74; th[n++] = 0x02;                                                                  /* jz +2 */
    th[n++] = 0x89; th[n++] = 0xD1;                                                                  /* mov ecx, edx */
    th[n++] = 0x89; th[n++] = 0x48; th[n++] = 0x04;                                                  /* mov [rax+4], ecx */
    th[n++] = 0xC3;                                                                                  /* ret */
    FlushInstructionCache(GetCurrentProcess(), th, 48);
    rel = (int32_t)(th - (site + 5));
    call[0] = 0xE8; memcpy(call + 1, &rel, 4); memset(call + 5, 0x90, 4);
    if (patch_bytes(CM_RVA_StatusFaceIconSite, s_statusIconBytes, call, 9, "status window face icon (costume)")) s_statusHooked = 1;
}

static void apply(uint8_t *a, const Entry *e)
{
    uint16_t of = AT(uint16_t, a, A_OUTFIT);
    if (!s_cur) {                           /* first costume: remember what the player wears */
        int32_t base = AT(int32_t, a, A_OUTFIT_BASE);
        s_realOutfit = of;
        s_realBase = (base > 1 && base != OUTFIT_LOCK) ? base : ((AT(uint32_t, a, A_CONTROL) & CF_LEST) ? 1218 : 1234);
    } else if (of) s_realOutfit = of;       /* someone dressed the player meanwhile */
    free_m(AT(uint8_t *, a, A_MODEL));
    AT(uint16_t, a, A_OUTFIT) = 0;          /* char_change attaches +0x220, never +0x22C - 1 + outfit */
    ((TransformFn)RF4(CM_RVA_Player_TransformToCharacterById))(a, e->id);
    AT(int32_t, a, A_OUTFIT_BASE) = OUTFIT_LOCK;
    if (pc_mc_hud_icon(e->model))            /* the other main character: the player's own size of that body, not char 311's */
        AT(int32_t, a, A_SCALE) = AT(int32_t, a, A_SCALE + 4) = AT(int32_t, a, A_SCALE + 8) = pc_mc_scale(e->model);
    if (e->kind == 2)                        /* own rig: keep the player's own clip set (state machine, weapon tables) */
        AT(uint16_t, a, A_ANIM_BASE) = (AT(uint32_t, a, A_CONTROL) & CF_LEST) ? 14497 : 14255;
    s_cur = e->id;
    s_entry = e;
    s_actor = a;
    s_portraitLogged = 0;
    keep_outfit_bits(a);
    s_wantRes = costume_file(e);   /* attached by the tick once char_change is done */
    s_varFails = 0;
    mp_log("charmodel: you are %s (char %u, model %u, %s)", e->name, e->id, e->model,
           e->kind == 2 ? "own clips remapped" : "human clips");
}

static void revert(uint8_t *a)
{
    uint32_t app = RF4V(uint32_t, CM_RVA_g_playerAppearanceCharId);
    uint16_t base;
    free_m(a ? AT(uint8_t *, a, A_MODEL) : NULL);
    unwrap();
    unhide(a);
    if (a && a == s_actor) {
        AT(uint16_t, a, A_OUTFIT) = s_realOutfit;
        base = AT(uint16_t, a, A_MODEL_BASE);
        if (app && app < CM_PARAM_COUNT)           /* the save's own appearance change, as PlayerSetup_PostLoadFinalize applies it */
            ((TransformFn)RF4(CM_RVA_Player_TransformToCharacterById))(a, (uint16_t)app);
        else if (base != ((AT(uint32_t, a, A_CONTROL) & CF_LEST) ? PC_MODEL_LEST : PC_MODEL_FREY))
            /* only while transformed (also into the other main character): with 0 it sets the player's own
             * Lest/Frey again from the model and puts the control flag back */
            ((TransformFn)RF4(CM_RVA_Player_TransformToCharacterById))(a, 0);
        mp_log("charmodel: back to your own character");
    }
    s_cur = 0;
    s_entry = NULL;
    s_actor = NULL;
    s_wantRes = 0;
    InterlockedExchange(&s_statusIcon, 0);
}

/* ---------------------------------------------------------------- the main character's gender */

typedef void (__fastcall *VariantFn)(void *actor, int16_t lest, char skipRebuild);

static int gender_of(const uint8_t *a) { return (AT(uint32_t, a, A_CONTROL) & CF_LEST) ? 0 : 1; }

int charmodel_gender_target(void *actor, int record)
{
    int cur = actor ? gender_of((const uint8_t *)actor) : 0;
    return pc_gender_target((int)s_genderPref, s_genderOk && mp_guest_in_host_world(), record, cur);
}

/* The game's own switch, as PlayerSetup_PostLoadFinalize (+0x83FC0) makes a Frey save's player:
 * Player_SetCharacterVariantLestOrFrey(actor, lest, 0) (+0x166060: control flag, model 1217 / 1233, clip set,
 * scale, HUD and minimap icons, then the char_change transform, Actor_ReapplyEquipmentAndRecomputeStats and
 * Actor_RecomputeStats), or with the save's own appearance change (g_playerAppearanceCharId) the variant
 * without the rebuild and then Player_TransformToCharacterById(actor, appearance). Everything else that
 * depends on the gender reads that flag of this PC's own player: the portrait row, voices, the lines'
 * he/she and default name, the camp menu figure, the marriage candidates (the host's, section 10c).
 * In the host's world the save body's gender byte becomes this player's too, so the faint respawn's
 * PostLoadFinalize does not turn a Lest guest of a Frey host into Frey; that copy of the host's save is
 * never written (section 6), and the host's own save is never touched. Costume reverted first by the caller. */
int charmodel_switch_gender(void *actor, int frey)
{
    uint8_t *a = (uint8_t *)actor;
    uint32_t app;
    frey = frey != 0;
    if (!a || !s_genderOk) return 0;
    if (gender_of(a) != frey) {
        app = RF4V(uint32_t, CM_RVA_g_playerAppearanceCharId);
        if (s_ok && app && app < CM_PARAM_COUNT) {
            ((VariantFn)RF4(RVA_Player_SetCharacterVariantLestOrFrey))(a, (int16_t)(frey ? 0 : 1), 1);
            ((TransformFn)RF4(CM_RVA_Player_TransformToCharacterById))(a, (uint16_t)app);
        } else {
            ((VariantFn)RF4(RVA_Player_SetCharacterVariantLestOrFrey))(a, (int16_t)(frey ? 0 : 1), 0);
        }
        mp_log("your character is %s: model switched", frey ? "Frey" : "Lest");
    }
    if (mp_guest_in_host_world()) RF4V(uint8_t, CM_RVA_g_saveBody_genderIsFrey) = (uint8_t)frey;
    InterlockedExchange(&s_genderNow, frey);
    return 1;
}

/* Every frame: a guest in the host's world whose player is not its chosen gender switches, once the map is
 * settled and no scene runs; a costume is taken off first (the next frames put it back on). Returns 1 while a
 * switch is under way, so the costume waits. */
static int gender_tick(uint8_t *a)
{
    int pref = (int)s_genderPref, now;
    s_genderFrame++;
    if (!a || (gsf() & 0x401000u)) {
        InterlockedExchange(&s_genderNow, -1);
        InterlockedExchange(&s_genderLive, 0);
        return 0;
    }
    now = gender_of(a);
    InterlockedExchange(&s_genderNow, now);
    InterlockedExchange(&s_genderLive, s_genderOk && mp_guest_in_host_world());
    if (!s_genderLive || (pref != 0 && pref != 1) || now == pref) { InterlockedExchange(&s_genderTries, 0); return 0; }
    if (!RF4V(void *, CM_RVA_g_currentMapTask) || (gsf() & GSF_BUSY) || RF4V(void *, CM_RVA_g_currentScene) || s_suspended) return 0;
    if (AT(uint32_t, a, A_CONTROL) & CF_CHAR_CHANGE) return 1;   /* a model change is still being attached */
    if (s_genderTries >= 5) return 0;
    if (s_ok && s_cur) { revert(a); return 1; }
    if (s_genderTries && s_genderFrame - s_genderLast < 60) return 1;
    s_genderLast = s_genderFrame;
    InterlockedIncrement(&s_genderTries);
    charmodel_switch_gender(a, pref);
    return 1;
}

int charmodel_gender_now(void)  { return (int)s_genderNow; }
int charmodel_gender_pref(void) { return (int)s_genderPref; }
int charmodel_gender_live(void) { return (int)s_genderLive; }

void charmodel_set_gender(int frey)
{
    if (frey != 0 && frey != 1) frey = -1;
    InterlockedExchange(&s_genderPref, frey);
    InterlockedExchange(&s_genderTries, 0);
    if (s_ini[0]) WritePrivateProfileStringA("mp", "gender", frey < 0 ? NULL : frey ? "frey" : "lest", s_ini);   /* NULL deletes the key */
    mp_log("charmodel: your character in the host's world: %s", frey < 0 ? "as saved" : frey ? "Frey" : "Lest");
}

/* the panel does not offer a main character's body as a costume where it is the player's own, or while the
 * real switch is there (a guest in the host's world) */
int charmodel_hidden(int i)
{
    const Entry *e;
    if (!s_listReady || i <= 0 || i >= s_count) return 0;
    e = &s_list[i];
    if (!pc_mc_hud_icon(e->model)) return 0;
    if (s_genderLive) return 1;
    return s_genderNow >= 0 && e->model == (s_genderNow ? PC_MODEL_FREY : PC_MODEL_LEST);
}

static void gender_install(void)
{
    char buf[16], *slash;
    if (GetModuleFileNameA(NULL, s_ini, sizeof s_ini) && (slash = strrchr(s_ini, '\\')) != NULL && (size_t)(slash - s_ini) + 12 < sizeof s_ini)
        strcpy_s(slash, sizeof s_ini - (size_t)(slash - s_ini), "\\rf4mp.ini");   /* where mp.c keeps it: next to RF4S.exe */
    else
        s_ini[0] = 0;
    if (s_ini[0]) {
        size_t n;
        GetPrivateProfileStringA("mp", "costume_outfit", "", s_costumeOutfit, sizeof s_costumeOutfit, s_ini);
        /* Older builds stored the displayed suffix including its .bfres extension. */
        n = strlen(s_costumeOutfit);
        if (n > 6 && !_stricmp(s_costumeOutfit + n - 6, ".bfres")) s_costumeOutfit[n - 6] = 0;
    }
    buf[0] = 0;
    if (!GetEnvironmentVariableA("RF4MP_GENDER", buf, sizeof buf) && s_ini[0])
        GetPrivateProfileStringA("mp", "gender", "", buf, sizeof buf, s_ini);
    s_genderPref = pc_gender_parse(buf);
    s_genderOk = !memcmp(RF4(RVA_Player_SetCharacterVariantLestOrFrey), s_variantHead, sizeof s_variantHead);
    if (!s_genderOk) mp_log("charmodel: Player_SetCharacterVariantLestOrFrey at +%X has unexpected bytes; a guest keeps the host's Lest/Frey",
                            RVA_Player_SetCharacterVariantLestOrFrey);
    else if (s_genderPref >= 0) mp_log("charmodel: your character in the host's world: %s", s_genderPref ? "Frey" : "Lest");
}

/* ---------------------------------------------------------------- API */

void charmodel_install(void)
{
    char buf[32];
    int i;
    gender_install();
    s_ok = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++)
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, s_sig[i].n)) {
            mp_log("charmodel: %s at +%X has unexpected bytes; character choice off", s_sig[i].name, s_sig[i].rva);
            return;
        }
    if (!table_ok()) {
        mp_log("charmodel: file table not where expected; character choice off");
        return;
    }
    s_ok = 1;
    if (!s_outfitHooked) install_outfit_hook();
    if (!s_figHooked) install_figure_hooks();
    if (!s_portraitTried) { s_portraitTried = 1; install_portrait_hooks(); }
    s_want = options_model();
    if (GetEnvironmentVariableA("RF4MP_TEST_MODEL", buf, sizeof buf)) { s_want = atoi(buf); s_test = 1; }
    mp_log("charmodel: installed, chosen char %ld%s", (long)s_want, s_test ? " (RF4MP_TEST_MODEL)" : "");
}

void charmodel_set(int id)
{
    if (id < 0 || id >= CM_PARAM_COUNT) id = 0;
    InterlockedExchange(&s_want, id);
    s_fails = 0;
    if (!s_test) options_set_model(id);
}

int charmodel_get(void) { return (int)s_want; }

int charmodel_outfit_count(void)
{
    const Entry *e = entry_of((int)s_want);
    costume_variants(e);
    return s_outfitCount;
}

const char *charmodel_outfit_name(int i)
{
    const Entry *e = entry_of((int)s_want);
    costume_variants(e);
    return i >= 0 && i < s_outfitCount ? s_outfitNames[i] : "";
}

int charmodel_outfit_get(void)
{
    int i;
    const Entry *e = entry_of((int)s_want);
    costume_variants(e);
    for (i = 1; i < s_outfitCount; i++) if (!_stricmp(s_outfitSuffixes[i], s_costumeOutfit)) return i;
    return 0;
}

void charmodel_outfit_set(int i)
{
    char v[32];
    const Entry *e = entry_of((int)s_want);
    costume_variants(e);
    if (i < 0 || i >= s_outfitCount) return;
    strcpy_s(v, sizeof v, i ? s_outfitSuffixes[i] : "");
    strcpy_s(s_costumeOutfit, sizeof s_costumeOutfit, v);
    if (s_ini[0]) WritePrivateProfileStringA("mp", "costume_outfit", v[0] ? v : NULL, s_ini);
}

int charmodel_count(void) { return s_listReady ? s_count : 0; }
const char *charmodel_name(int i) { return (s_listReady && i >= 0 && i < s_count) ? s_list[i].name : ""; }
int charmodel_id(int i) { return (s_listReady && i >= 0 && i < s_count) ? s_list[i].id : 0; }
int charmodel_kind(int i) { return (s_listReady && i >= 0 && i < s_count) ? s_list[i].kind : 0; }

const char *charmodel_name_of(int id)
{
    const Entry *e;
    static char buf[32];
    if (id <= 0) return s_listReady ? s_list[0].name : "Default";
    if ((e = entry_of(id)) != NULL) return e->name;
    snprintf(buf, sizeof buf, "char %d", id);
    return buf;
}

void charmodel_suspend(void)
{
    InterlockedExchange(&s_suspended, 1);
    if (s_ok && s_cur) revert(party()[0]);
}

void charmodel_resume(void) { InterlockedExchange(&s_suspended, 0); }

int charmodel_real_outfit(int current) { return s_cur ? s_realOutfit : current; }

void charmodel_presave(void)
{
    uint8_t *a = s_ok ? party()[0] : NULL;
    if (a && s_cur && a == s_actor) AT(uint16_t, a, A_OUTFIT) = s_realOutfit;
}

void charmodel_postsave(void)
{
    uint8_t *a = s_ok ? party()[0] : NULL;
    if (a && s_cur && a == s_actor) AT(uint16_t, a, A_OUTFIT) = 0;
}

void charmodel_capture_anim(PuppetState *o)
{
    if (!s_ok || !s_cur || !s_entry || s_entry->kind != 2 || !s_m.valid || s_remapOff || party()[0] != s_actor) return;
    o->anim = s_m.clip;
    o->anim_time = s_m.lastT;
    {
        float r = s_m.lastRate * 256.0f;
        o->anim_rate_q8 = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
    if (s_m.loop) o->flags |= PST_ANIM_LOOP; else o->flags &= ~PST_ANIM_LOOP;
}

void charmodel_tick(void)
{
    uint8_t *a;
    const Entry *e;
    int want, settled, switching;
    a = party()[0];
    switching = gender_tick(a);                /* before the costume: it waits while the gender changes */
    if (!s_ok) return;
    s_frame++;
    if (!s_listReady && a && !(gsf() & 0x401000u)) build_list();   /* text and params are up once a world exists */
    s_settled = 0;
    if (s_actor && a && a != s_actor) {      /* the player was rebuilt (load, title): nothing of ours is on it */
        free_m(NULL);
        s_wrapTask = NULL;
        memset(s_hide, 0, sizeof s_hide);
        s_cur = 0; s_entry = NULL; s_actor = NULL; s_wantRes = 0;
    }
    if (!a || !s_listReady) return;
    InterlockedExchange(&s_statusIcon, (s_cur && s_entry && a == s_actor && !s_suspended) ? hud_icon_of(s_entry) : 0);
    settled = RF4V(void *, CM_RVA_g_currentMapTask) && !(gsf() & GSF_BUSY);
    s_settled = settled;
    if (!settled) {                          /* map change / fade: free the costume clip while its model is alive */
        if (s_m.obj && s_m.model == AT(uint8_t *, a, A_MODEL)) free_m(s_m.model);
        return;
    }
    if (s_cur) keep_outfit_bits(a);
    if (s_cur && s_entry) {
        uint16_t desired = costume_file(s_entry);
        if (desired != s_wantRes) { s_wantRes = desired; s_varFails = 0; }
    }
    if (s_cur && s_wantRes && AT(uint32_t, a, A_MODEL_RES) == s_wantRes) s_varFails = 0;
    /* the costume's outfit file, after char_change (or a scene's pose reset) attached the plain model;
     * also during scenes (the swimsuit festival and the wedding dress the player inside one) */
    if (s_cur && s_entry && s_wantRes && !s_suspended && a == s_actor
        && !(AT(uint32_t, a, A_CONTROL) & CF_CHAR_CHANGE) && AT(uint16_t, a, A_MODEL_BASE) == s_entry->model
        && AT(uint32_t, a, A_MODEL_RES) != s_wantRes && s_varFails < 5 && (int)s_frame - s_lastVar > 30) {
        s_lastVar = (int)s_frame;
        s_varFails++;                        /* reset once the file is seen attached; 5 tries otherwise */
        attach_costume_file(a, s_wantRes);
    }
    if (s_suspended || RF4V(void *, CM_RVA_g_currentScene) || switching) return;   /* changes wait for the end of scenes */

    want = (int)s_want;
    e = entry_of(want);
    if (!e) want = 0;
    if (want != s_cur) {
        if (s_cur) revert(a);
        if (e) apply(a, e);
        s_fails = 0;
        s_lastTry = (int)s_frame;
    } else if (s_cur && !(AT(uint32_t, a, A_CONTROL) & CF_CHAR_CHANGE)) {
        /* something reset the model (stats recompute, a scene, a load) or dressed the player: again */
        if ((AT(uint16_t, a, A_MODEL_BASE) != s_entry->model || AT(uint16_t, a, A_OUTFIT) != 0)
            && s_fails < 5 && (int)s_frame - s_lastTry > 60) {
            s_fails++;
            s_lastTry = (int)s_frame;
            mp_log("charmodel: the game reset the model (base %u, outfit %u); applying again",
                   AT(uint16_t, a, A_MODEL_BASE), AT(uint16_t, a, A_OUTFIT));
            apply(a, s_entry);
        }
        if (AT(uint16_t, a, A_MODEL_BASE) == s_entry->model) AT(int32_t, a, A_OUTFIT_BASE) = OUTFIT_LOCK;
    }
    if (s_cur && s_entry && a == s_actor && !(s_frame % 30) && !(AT(uint32_t, a, A_CONTROL) & CF_CHAR_CHANGE)) keep_icons();
    if (!s_cur || !s_entry || s_entry->kind != 2) { if (s_wrapTask) unwrap(); return; }
    hide_equipment(a);
    {
        uint8_t *task = AT(uint8_t *, a, A_TASK);
        if (task && !s_remapOff) {
            void *pt = AT(void *, task, T_POST_TICK);
            if (pt == RF4(CM_RVA_Player_PostTick)) { AT(void *, task, T_POST_TICK) = (void *)cm_posttick; s_wrapTask = task; }
            /* another post-tick (set by the game) is left alone: no remap until it is back */
        }
    }
}
