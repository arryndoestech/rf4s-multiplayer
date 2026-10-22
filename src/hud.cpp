/* hud.cpp - name tags over the other players' puppets, a small player list, and toast lines.
 * Drawn by overlay.cpp just before SDL_GL_SwapWindow with ImGui's BACKGROUND draw list (no ImGui
 * windows, so nothing here takes input). See DESIGN.md for the evidence behind each number.
 *
 * World -> screen repeats the game's own model vertex path:
 *   Render_GatherViewProjMatricesToUniforms (+0x1BA1C0) copies g_currentCameraSettings
 *   (+0xE6E8E8) into the "View" uniform block: cameraMtx row j = (V[j], V[3+j], V[6+j], V[9+j])
 *   from cam +752, projMtx row j = (P[j], P[4+j], P[8+j], P[12+j]) from cam +848. The shaders
 *   (bundleMuteki mtk_body_v.glsl etc.) compute pos_v = cameraMtx . (p,1), clip = projMtx . pos_v,
 *   then Rf4PolygonOffsetSetPosZ (rf4lib.glsl.inc) sets clip = (-clip.x, clip.y, z', w): the
 *   PC shaders MIRROR X, compensating the camera's mirrored basis (LookAtTargetViewUpdater
 *   +0x1ADC60 builds x = z cross up). So ndc.x = -clip.x / clip.w, ndc.y = clip.y / clip.w.
 *   The feet are the actor's scene node translation (node = actor +0x18, trans +80): what
 *   Actor_SyncSceneNodeTransformAndAnim (+0xA0F60) writes, = (actor x + tile, actor y + height +
 *   tile, depth + 307200) / 4096 minus the map-scroll origin. Screen y grows downward (-y is up).
 *   The head is the model's own skeleton: the world matrices of every bone (model +352 -> +32,
 *   48 bytes each, translation at floats 9..11, count u16 at +80) and the Bip01_Head matrix the
 *   signal slot (actor +0x250, +0x70, valid byte +0x102) copies in
 *   rf3CharNodeCallBackSignalSlot__CalculateWorld_CaptureAttachBones (+0x9E4A0). Same space as the
 *   node translation (the mount seat writes a rider's node from the same matrices).
 * NDC -> window: the top screen spans the whole content view, x and y scaled independently:
 *   Input_ReadTouchStateFromUi (+0x3D1670) maps a touch in MUNavigationViewContentView to 1280x720 by
 *   the view's size and Input_TickPadStickPointerAndMotion (+0x1C1780, pointer mode 1) maps that
 *   linearly to 400x240 (mode 2, the bottom screen, keeps its aspect with a 53.33 offset instead); in
 *   the single-screen layout Application_RenderScene (+0x3E9BD0) sizes the main screen to the window.
 *   hud_fit=fit (the frustum's aspect, centred) is kept for comparison. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <math.h>
#include "imgui.h"
#include "uilayout.h"

extern "C" {
#include "rf4s.h"
#include "options.h"
#include "puppet.h"
#include "hud.h"
#include "chat.h"
#include "companions.h"
#include "vitals.h"
#include "fault.h"
void mp_log(const char *fmt, ...);
int  overlay_chat_open(void);
int  overlay_is_open(void);               /* the F9 panel: the movable pieces show frames and can be dragged */
int  mp_status_short(char *buf, int n);   /* the status line; 0 = nothing to say */
void overlay_note_text(const char *utf8);
int  mp_player_index(void);
}

/* ---- RF4S.exe (RVAs; not in rf4s.h yet - see DESIGN.md "rf4s.h additions") ---- */
#define HUD_RVA_g_playerNameBuffer          0xE94E60  /* char[19] UTF-8, Save_GetPlayerNameOrDefault (+0x89A30) */
#define HUD_PLAYER_NAME_BUF                 19
#define HUD_RVA_Text_LoadStringFromArchive  0x232290  /* (TextBuffer_t*, archive id, entry, unused) -> ok */
#define HUD_RVA_Memory_Free                 0x1B1410  /* (pool 0, ptr): deferred free (end of render frame) */
#define HUD_ARCHIVE_LOCATION_NAMES          0x3B51    /* 15185: location names, entry = room id + 1 (Minimap_BuildLocationNameLabel) */
#define HUD_RVA_g_currentCameraSettings     0xE6E8E8  /* GfxCTR camera (top screen), built per frame by +0x1AD910 */
#define HUD_CAM3D_VIEW                      752       /* view 4x3 (48 B) */
#define HUD_CAM3D_PROJ                      848       /* 4x4 projection (64 B) */
#define HUD_INNER_ACTION_FLAGS              0x758     /* ActorInner u32 */
#define HUD_RVA_CameraState                 0xE980C0  /* CameraState_t: +0x10/+0x14 drawn centre, Q12 (debug log only) */
#define HUD_NODE_FLAGS                      8         /* bit 0 = not drawn */
#define HUD_NODE_TRANS                      80        /* float x, y, z (render units) */
#define HUD_NODE_SCALE                      96        /* float x, y, z */
#define HUD_A_MODEL                         0x20      /* MCModel */
#define HUD_A_SIGNAL_SLOT                   0x250     /* rf3CharNodeCallBackSignalSlot (Resource_ResolveBoneNames) */
#define HUD_M_SKELETON                      352       /* model -> skeleton instance */
#define HUD_SK_WORLD                        32        /* -> bone world matrices, 48 B each */
#define HUD_SK_COUNT                        80        /* u16 bone count */
#define HUD_SS_HEAD                         0x70      /* signal slot: Bip01_Head world matrix */
#define HUD_SS_HEAD_OK                      0x102     /* u8: head matrix captured */
#define HUD_MTX_T                           36        /* translation = floats 9..11 of a 48-byte matrix */
#define HUD_HEAD_K                          0.45f     /* head joint -> top of hair, as a part of feet -> head joint */
#define HUD_TOP_K                           0.15f     /* no head bone: above the topmost joint */
#define HUD_STATS_HP                        0
#define HUD_STATS_RP_Q12                    4
#define HUD_STATS_HP_MAX                    8
#define HUD_STATS_RP_MAX                    12
#define HUD_GSF_NO_WORLD                    0x401000u /* the game nulls g_playerActor while any is set */
#define HUD_INPUT_LOCK                      0x40108u  /* ActorInner +0x758: menu, talk, event */
#define HUD_MAX_ROOMS                       1024
/* status in the player list (vitals.h) */
#define HUD_A_AILMENTS                      0xB4      /* u32 status conditions (Actor_TickStatusConditionDamageAndIcon +0xA5440) */
#define HUD_RVA_Item_GetNameString          0x38830   /* (Save_Item_t *) -> name: g_itemDatabase +0x88 blob, entry id & 0x7FF
                                                         (the item detail window, rf4DetailWindowTask_Init +0x3073B) */
#define HUD_MAX_ITEMS                       2048

typedef struct { char *ptr; uint32_t len; uint32_t pad; } TextBuffer;
typedef char (__fastcall *LoadStrFn)(TextBuffer *out, unsigned int archive, int64_t entry, int64_t unused);
typedef void (__fastcall *MemFreeFn)(int64_t pool, void *p);

/* ---- state ---- */
typedef struct {
    int       known;            /* name or vitals seen */
    int       slot;             /* puppet slot 1..3 (0 = unknown) */
    char      name[HUD_NAME_BYTES];
    HudVitals v;
    int       haveVitals;
    ULONGLONG vitalsAt;
} HudPlayer;

#define TOASTS      4
#define TOAST_MS    4000
#define TOAST_FADE  600
#define WARN_MS     12000   /* a warning (hud_warn: something switched itself off) stays three times as long */
#define CHAT_LINES      8       /* chat log: the newest lines ... */
#define CHAT_SHOW_MS    10000   /* ... each for 10 s (all of them while the chat box is open) */
#define CHAT_FADE_MS    1000
#define CHAT_BUBBLE_MS  6000    /* the bubble over the sender's name tag */
typedef struct { char text[160]; ULONGLONG at; uint32_t ms; int warn; } Toast;

static CRITICAL_SECTION s_lock;
static volatile LONG s_lockInit;
static HudPlayer s_pl[4];
static Toast     s_toast[TOASTS];
static int       s_toastCount;
static char      s_cfgName[HUD_NAME_BYTES];      /* name= (guest's own name; host fallback) */
static char      s_applyName[HUD_PLAYER_NAME_BUF];/* guest: what the game buffer must hold ("" = off) */
static char      s_polled[HUD_NAME_BYTES];
static int       s_polledOnce;
static int       s_isGuest, s_debug, s_stretch;
static float     s_tagHeight = 42.0f;             /* render units above the feet; only for a model without a skeleton */
static float     s_listX = 6.0f, s_listY = 62.0f; /* logical px (240 high) */
static char     *s_mapName[HUD_MAX_ROOMS];
static uint8_t   s_mapTried[HUD_MAX_ROOMS];
static int       s_mapNamesOk = -1;               /* -1 unchecked, 0 off (unexpected bytes), 1 on */
static char     *s_itemName[HUD_MAX_ITEMS];       /* food buff names (the tooltip), each looked up once */
static uint8_t   s_itemTried[HUD_MAX_ITEMS];
static int       s_itemNamesOk = -1;              /* as s_mapNamesOk */

static const ImU32 s_color[4] = {
    IM_COL32(255, 214, 102, 255),   /* player 1 (host) */
    IM_COL32(110, 205, 255, 255),   /* player 2 */
    IM_COL32(140, 230, 120, 255),   /* player 3 */
    IM_COL32(255, 140, 200, 255),   /* player 4 */
};

static void lock_init(void)
{
    if (InterlockedCompareExchange(&s_lockInit, 1, 0) == 0) { InitializeCriticalSection(&s_lock); s_lockInit = 2; }
    while (s_lockInit != 2) Sleep(0);
}
static void lock(void)   { lock_init(); EnterCriticalSection(&s_lock); }
static void unlock(void) { LeaveCriticalSection(&s_lock); }

/* copy UTF-8, cut at a character boundary, drop control characters */
static void utf8_copy(char *dst, int n, const char *src)
{
    int o = 0;
    if (!src) src = "";
    while (*src && o < n - 1) {
        unsigned char c = (unsigned char)*src;
        int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        int i;
        if (!len) { src++; continue; }                      /* stray continuation byte */
        for (i = 1; i < len; i++) if (((unsigned char)src[i] & 0xC0) != 0x80) break;
        if (i < len) { src += i; continue; }                /* truncated sequence */
        if (o + len > n - 1) break;
        if (len == 1 && c < 0x20) { src++; continue; }
        memcpy(dst + o, src, len); o += len; src += len;
    }
    dst[o] = 0;
    while (o > 0 && dst[o - 1] == ' ') dst[--o] = 0;
}

/* what the game's own name buffer may hold: printable ASCII without the text escape '@' or '%' */
static void game_safe_name(char *dst, int n, const char *src)
{
    int o = 0;
    for (; src && *src && o < n - 1; src++) {
        unsigned char c = (unsigned char)*src;
        if (c < 0x20 || c > 0x7E || c == '@' || c == '%' || c == '\\') continue;
        if (o == 0 && c == ' ') continue;
        dst[o++] = (char)c;
    }
    dst[o] = 0;
    while (o > 0 && dst[o - 1] == ' ') dst[--o] = 0;
}

static uint8_t *player0(void)
{
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & HUD_GSF_NO_WORLD) return NULL;
    return RF4V(uint8_t *, RVA_g_playerActor);
}

/* in the field: a map, no scene, no fade, no world teardown */
static int in_field(void)
{
    uint32_t f = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    return !(f & (HUD_GSF_NO_WORLD | GSF_FADE | GSF_ARRIVING)) && RF4V(void *, RVA_g_currentMapTask)
        && !RF4V(void *, RVA_g_currentScene) && RF4V(void *, RVA_g_playerActor);
}

/* world-anchored HUD may show: in the field, no field menu, no menu/talk/event input lock */
static int world_visible(void)
{
    uint8_t *me, *in;
    if (!in_field() || (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FIELD_MENU)) return 0;
    if (!RF4V(void *, HUD_RVA_g_currentCameraSettings)) return 0;
    me = RF4V(uint8_t *, RVA_g_playerActor);
    __try {   /* the swap hook runs outside the tick hook's guards */
        in = me ? *(uint8_t **)(me + ACTOR_INNER) : NULL;
        if (in && (*(uint32_t *)(in + HUD_INNER_ACTION_FLAGS) & HUD_INPUT_LOCK)) return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

/* ------------------------------------------------------------------ config and names */

static void windows_user_name(char *out, int n)
{
    wchar_t w[128];
    DWORD k = GetEnvironmentVariableW(L"USERNAME", w, 128);
    out[0] = 0;
    if (k > 0 && k < 128) {
        char tmp[256];
        if (WideCharToMultiByte(CP_UTF8, 0, w, -1, tmp, sizeof tmp, NULL, NULL) > 0) utf8_copy(out, n, tmp);
    }
    if (!out[0]) utf8_copy(out, n, "Player");
}

extern "C" void hud_init(const char *ini, int isGuest)
{
    char buf[128], name[128];
    wchar_t wname[64];
    lock_init();
    s_isGuest = isGuest;
    /* name= is read as UTF-16 so a non-ASCII name survives the ANSI code page */
    {
        wchar_t wini[MAX_PATH];
        name[0] = 0;
        if (MultiByteToWideChar(CP_ACP, 0, ini, -1, wini, MAX_PATH) > 0
            && GetPrivateProfileStringW(L"mp", L"name", L"", wname, 64, wini) > 0)
            WideCharToMultiByte(CP_UTF8, 0, wname, -1, name, sizeof name, NULL, NULL);
    }
    if (GetEnvironmentVariableA("RF4MP_NAME", buf, sizeof buf) > 0) strcpy(name, buf);
    utf8_copy(s_cfgName, sizeof s_cfgName, name);
    if (!s_cfgName[0]) windows_user_name(s_cfgName, sizeof s_cfgName);
    s_debug = GetPrivateProfileIntA("mp", "hud_debug", 0, ini) != 0
           || (GetEnvironmentVariableA("RF4MP_HUD_DEBUG", buf, sizeof buf) > 0 && buf[0] != '0');
    GetPrivateProfileStringA("mp", "hud_fit", "stretch", buf, sizeof buf, ini);
    s_stretch = _stricmp(buf, "fit") != 0;
    GetPrivateProfileStringA("mp", "tag_height", "42", buf, sizeof buf, ini);
    s_tagHeight = (float)atof(buf);
    if (s_tagHeight < 0 || s_tagHeight > 200) s_tagHeight = 42.0f;
    GetPrivateProfileStringA("mp", "hud_list_x", "6", buf, sizeof buf, ini);  s_listX = (float)atof(buf);
    GetPrivateProfileStringA("mp", "hud_list_y", "62", buf, sizeof buf, ini); s_listY = (float)atof(buf);
    mp_log("hud: name \"%s\"%s, fit %s, tag height %.0f%s", s_cfgName, isGuest ? " (guest)" : "",
           s_stretch ? "stretch" : "aspect", s_tagHeight, s_debug ? ", debug on" : "");
}

extern "C" const char *hud_local_name(void)
{
    static char live[HUD_NAME_BYTES];
    const char *b;
    if (s_isGuest) return s_cfgName;
    b = (const char *)RF4(HUD_RVA_g_playerNameBuffer);
    if (player0() && b[0]) {
        char tmp[HUD_PLAYER_NAME_BUF + 1];
        memcpy(tmp, b, HUD_PLAYER_NAME_BUF); tmp[HUD_PLAYER_NAME_BUF] = 0;
        utf8_copy(live, sizeof live, tmp);
        if (live[0]) return live;
    }
    return s_cfgName;
}

extern "C" int hud_poll_local_name(char out[HUD_NAME_BYTES])
{
    const char *n = hud_local_name();
    int changed = !s_polledOnce || strcmp(n, s_polled) != 0;
    if (changed) { utf8_copy(s_polled, sizeof s_polled, n); s_polledOnce = 1; }
    utf8_copy(out, HUD_NAME_BYTES, s_polled);
    return changed;
}

extern "C" void hud_apply_local_name(const char *utf8)
{
    game_safe_name(s_applyName, sizeof s_applyName, utf8);
    if (utf8 && utf8[0] && !s_applyName[0]) mp_log("hud: \"%s\" has no printable ASCII; the game keeps its own name", utf8);
    else if (s_applyName[0]) mp_log("hud: this PC's dialogue will say \"%s\"", s_applyName);
}

/* guest: keep the game's live name buffer on our own name (a slot load restores the host's) */
static void enforce_local_name(void)
{
    char *b = (char *)RF4(HUD_RVA_g_playerNameBuffer);
    size_t n = strlen(s_applyName);
    if (!n || !player0()) return;
    if (!strncmp(b, s_applyName, HUD_PLAYER_NAME_BUF) ) return;
    {
        char old[HUD_PLAYER_NAME_BUF + 1];
        memcpy(old, b, HUD_PLAYER_NAME_BUF); old[HUD_PLAYER_NAME_BUF] = 0;
        memset(b, 0, HUD_PLAYER_NAME_BUF);
        memcpy(b, s_applyName, n);
        mp_log("hud: player name buffer \"%s\" -> \"%s\"", old, s_applyName);
    }
}

/* ------------------------------------------------------------------ players */

extern "C" void hud_set_player(int player, int slot, const char *utf8Name)
{
    if (player < 0 || player > 3) return;
    lock();
    s_pl[player].known = 1;
    if (slot >= 1 && slot <= PUPPET_MAX_PEERS) s_pl[player].slot = slot;
    if (utf8Name && utf8Name[0]) utf8_copy(s_pl[player].name, sizeof s_pl[player].name, utf8Name);
    unlock();
    overlay_note_text(utf8Name);   /* glyphs of any script get into the font atlas */
}

extern "C" void hud_set_vitals(int player, const HudVitals *v)
{
    if (player < 0 || player > 3 || !v) return;
    lock();
    s_pl[player].known = 1;
    s_pl[player].v = *v;
    s_pl[player].haveVitals = 1;
    s_pl[player].vitalsAt = GetTickCount64();
    unlock();
}

extern "C" void hud_player_left(int player)
{
    if (player < 0 || player > 3) return;
    lock();
    memset(&s_pl[player], 0, sizeof s_pl[player]);
    unlock();
}

extern "C" const char *hud_player_name(int player)
{
    return player >= 0 && player <= 3 ? s_pl[player].name : "";
}

extern "C" int hud_capture_vitals(HudVitals *out)
{
    uint8_t *me = player0(), *st;
    memset(out, 0, sizeof *out);
    out->room = 0xFFFF;
    if (!me) return 0;
    __try {   /* also called from mp.c's local_frame, outside a GUARDED block */
        if (!(st = *(uint8_t **)(me + ACTOR_STATS))) return 0;
        out->hp     = *(int32_t *)(st + HUD_STATS_HP);
        out->hp_max = *(int32_t *)(st + HUD_STATS_HP_MAX);
        out->rp     = *(int32_t *)(st + HUD_STATS_RP_Q12) >> 12;
        out->rp_max = *(int32_t *)(st + HUD_STATS_RP_MAX);
        /* status conditions and the food buff (DESIGN.md section 15, "Status in the player list"): the bits
         * Actor_TickStatusConditionDamageAndIcon (+0xA5440) ticks and draws; the buff record's item id and
         * timer as Item_UseOnActor (+0xB4150) sets them and Actor_PreTickFrameCleanupAndDecay (+0x9FC90)
         * counts down (id cleared at 0) */
        out->ailments  = (uint8_t)(*(uint32_t *)(me + HUD_A_AILMENTS) & VX_AILMENTS);
        out->food_left = *(uint32_t *)(me + ACTOR_FOOD_TIMER);
        out->food_item = (uint16_t)(*(uint16_t *)(me + ACTOR_FOOD_BUFF) & 0x7FF);
        if (!out->food_left || !out->food_item) { out->food_left = 0; out->food_item = 0; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { memset(out, 0, sizeof *out); out->room = 0xFFFF; return 0; }
    out->room   = RF4V(uint16_t, RVA_g_currentRoomId);
    out->in_field = (uint8_t)in_field();
    return 1;
}

/* ------------------------------------------------------------------ toasts */

static void add_toast(const char *utf8, int warn)
{
    Toast *t;
    int i;
    if (!utf8 || !utf8[0]) return;
    lock();
    if (s_toastCount == TOASTS) {   /* full: the oldest plain message goes first, a warning only when all are warnings */
        for (i = 0; i < TOASTS - 1 && s_toast[i].warn; i++) {}
        memmove(&s_toast[i], &s_toast[i + 1], sizeof(Toast) * (TOASTS - 1 - i));
        s_toastCount--;
    }
    t = &s_toast[s_toastCount++];
    utf8_copy(t->text, sizeof t->text, utf8);
    t->at = GetTickCount64();
    t->ms = warn ? WARN_MS : TOAST_MS;
    t->warn = warn;
    unlock();
    overlay_note_text(utf8);
    mp_log(warn ? "warning toast: %s" : "toast: %s", utf8);
}

extern "C" void hud_toast(const char *utf8) { add_toast(utf8, 0); }
extern "C" void hud_warn(const char *utf8) { add_toast(utf8, 1); }

extern "C" void hud_warnf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1] = 0;
    add_toast(buf, 1);
}

extern "C" void hud_toastf(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    buf[sizeof buf - 1] = 0;
    hud_toast(buf);
}

static void expire_toasts(ULONGLONG now)
{
    int i, j = 0;
    lock();
    for (i = 0; i < s_toastCount; i++) if (now - s_toast[i].at <= s_toast[i].ms) s_toast[j++] = s_toast[i];   /* warnings outlive later messages */
    s_toastCount = j;
    unlock();
}

/* ------------------------------------------------------------------ map names */

static int map_names_ok(void)
{
    static const uint8_t loadStr[12] = { 0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18,0x57,0x48 };
    static const uint8_t memFree[12] = { 0x48,0x89,0x5C,0x24,0x08,0x48,0x89,0x54,0x24,0x10,0x57,0x48 };
    if (s_mapNamesOk < 0) {
        s_mapNamesOk = !memcmp(RF4(HUD_RVA_Text_LoadStringFromArchive), loadStr, 12)
                    && !memcmp(RF4(HUD_RVA_Memory_Free), memFree, 12);
        if (!s_mapNamesOk) mp_fault_disabled("hud", "map names in the player list", "unexpected code bytes; map names off (\"same map\"/\"elsewhere\")");
    }
    return s_mapNamesOk;
}

/* one location name through the game's own loader (same call as the minimap), game thread only */
static void load_map_name(int room)
{
    TextBuffer tb = { NULL, 0, 0 };
    char tmp[96], *at;
    s_mapTried[room] = 1;
    ((LoadStrFn)RF4(HUD_RVA_Text_LoadStringFromArchive))(&tb, HUD_ARCHIVE_LOCATION_NAMES, room + 1, 0);
    tmp[0] = 0;
    if (tb.ptr) {
        utf8_copy(tmp, sizeof tmp, tb.ptr);
        ((MemFreeFn)RF4(HUD_RVA_Memory_Free))(0, tb.ptr);
    }
    if ((at = strstr(tmp, "\xEF\xBC\xA0")) != NULL) *at = 0;   /* a fullwidth @ control token: keep the text before it */
    {
        size_t n = strlen(tmp);
        while (n && tmp[n - 1] == ' ') tmp[--n] = 0;
    }
    if (!tmp[0] || tmp[0] == '_') return;                       /* '_' = the minimap hides this name */
    s_mapName[room] = _strdup(tmp);
    overlay_note_text(tmp);
}

/* ------------------------------------------------------------------ food buff names */

static int item_names_ok(void)
{
    /* mov rax, [rip+g_itemDatabase]; mov rdx, [rax+88h] */
    static const uint8_t getName[12] = { 0x48,0x8B,0x05,0x99,0x66,0xE3,0x00,0x48,0x8B,0x90,0x88,0x00 };
    if (s_itemNamesOk < 0) {
        s_itemNamesOk = !memcmp(RF4(HUD_RVA_Item_GetNameString), getName, 12);
        if (!s_itemNamesOk) mp_fault_disabled("hud", "food buff names in the player list", "unexpected code bytes; food buff names off (\"item N\")");
    }
    return s_itemNamesOk;
}

/* one item name the way the item detail window gets it, game thread only (the database is loaded in the field) */
static void load_item_name(int id)
{
    typedef const char *(__fastcall *GetNameFn)(const uint16_t *slot);
    uint16_t rec[14];                                           /* a Save_Item_t: only the id word is read */
    const char *p;
    char tmp[64], *at;
    s_itemTried[id] = 1;
    memset(rec, 0, sizeof rec);
    rec[0] = (uint16_t)id;
    p = ((GetNameFn)RF4(HUD_RVA_Item_GetNameString))(rec);
    utf8_copy(tmp, sizeof tmp, p);
    if ((at = strstr(tmp, "\xEF\xBC\xA0")) != NULL) *at = 0;   /* a fullwidth @ control token */
    {
        size_t n = strlen(tmp);
        while (n && tmp[n - 1] == ' ') tmp[--n] = 0;
    }
    if (!tmp[0]) return;
    s_itemName[id] = _strdup(tmp);
    overlay_note_text(tmp);
}

static const char *map_name(int room, char *fallback, int n)
{
    if (room >= 0 && room < HUD_MAX_ROOMS && s_mapName[room]) return s_mapName[room];
    snprintf(fallback, n, "map %d", room);
    return fallback;
}

/* ------------------------------------------------------------------ tick */

extern "C" void hud_tick(void)
{
    int i;
    expire_toasts(GetTickCount64());
    if (s_isGuest) enforce_local_name();
    /* at most one name lookup per tick, only in the field (where the minimap loads them too) */
    if (options_get(OPT_SHOW_PLAYER_LIST) && map_names_ok() && in_field()) {
        for (i = 0; i < 4; i++) {
            int r = s_pl[i].haveVitals ? s_pl[i].v.room : -1;
            if (r >= 0 && r < HUD_MAX_ROOMS && !s_mapTried[r]) {
                __try { load_map_name(r); }
                __except (mp_fault_filter(GetExceptionInformation(), "hud", "map names in the player list", "map names off")) { s_mapNamesOk = 0; }
                break;
            }
        }
    }
    /* the other players' food buff names (the list's tooltip), also at most one per tick */
    if (options_get(OPT_SHOW_PLAYER_LIST) && item_names_ok() && in_field()) {
        for (i = 0; i < 4; i++) {
            int id = s_pl[i].haveVitals ? s_pl[i].v.food_item : 0;
            if (id > 0 && id < HUD_MAX_ITEMS && !s_itemTried[id]) {
                __try { load_item_name(id); }
                __except (mp_fault_filter(GetExceptionInformation(), "hud", "food buff names in the player list", "food buff names off")) { s_itemNamesOk = 0; }
                break;
            }
        }
    }
}

/* ------------------------------------------------------------------ projection */

typedef struct { float x, y, w, h; float aspect; } GameRect;

static int camera_matrices(float V[12], float P[16])
{
    uint8_t *cam = RF4V(uint8_t *, HUD_RVA_g_currentCameraSettings);
    if (!cam) return 0;
    __try {
        memcpy(V, cam + HUD_CAM3D_VIEW, 48);
        memcpy(P, cam + HUD_CAM3D_PROJ, 64);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

static GameRect game_rect(const float P[16])
{
    ImGuiIO &io = ImGui::GetIO();
    GameRect r;
    float a = (P && P[0] > 0 && P[5] > 0) ? P[5] / P[0] : 5.0f / 3.0f;
    if (!(a >= 1.0f && a <= 3.0f)) a = 5.0f / 3.0f;
    r.aspect = a;
    r.x = r.y = 0; r.w = io.DisplaySize.x; r.h = io.DisplaySize.y;
    if (!s_stretch && r.w > 0 && r.h > 0) {
        if (r.w / r.h > a) { float w = r.h * a; r.x = (r.w - w) * 0.5f; r.w = w; }
        else               { float h = r.w / a; r.y = (r.h - h) * 0.5f; r.h = h; }
    }
    return r;
}

/* render-space point -> window pixels; 0 = behind the camera */
static int project(const float V[12], const float P[16], const GameRect &r, const float p[3], float *sx, float *sy)
{
    float vx = p[0] * V[0] + p[1] * V[3] + p[2] * V[6] + V[9];
    float vy = p[0] * V[1] + p[1] * V[4] + p[2] * V[7] + V[10];
    float vz = p[0] * V[2] + p[1] * V[5] + p[2] * V[8] + V[11];
    float cx = vx * P[0] + vy * P[4] + vz * P[8]  + P[12];
    float cy = vx * P[1] + vy * P[5] + vz * P[9]  + P[13];
    float cw = vx * P[3] + vy * P[7] + vz * P[11] + P[15];
    if (!(cw > 1e-6f)) return 0;
    *sx = r.x + (0.5f - cx / cw * 0.5f) * r.w;          /* the shaders negate clip x (Rf4PolygonOffsetSetPosZ) */
    *sy = r.y + (0.5f - cy / cw * 0.5f) * r.h;
    return 1;
}

/* actor -> its feet point (scene node translation) and height scale; 0 = no node or not drawn */
static int actor_point(void *actor, float out[3], float *scaleY)
{
    __try {
        uint8_t *node = actor ? *(uint8_t **)((uint8_t *)actor + 0x18) : NULL;
        float s;
        if (!node || (*(uint32_t *)(node + HUD_NODE_FLAGS) & 1)) return 0;
        memcpy(out, node + HUD_NODE_TRANS, 12);
        s = *(float *)(node + HUD_NODE_SCALE + 4);
        *scaleY = (s > 0.3f && s < 3.0f) ? s : 1.0f;
        return _finite(out[0]) && _finite(out[1]) && _finite(out[2]);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

/* where a body is on screen, from its own skeleton */
typedef struct {
    float fx, fy;          /* feet (node origin) */
    float tagY;            /* bottom of the name tag: just above the top of the head */
    float topY, lowY;      /* topmost / lowest joint (debug) */
    float hx, hy;          /* head joint (debug) */
    int   head, bones;     /* head joint used / joints projected */
} Shape;

static int bone_screen(const float *m, const float V[12], const float P[16], const GameRect &r, float *x, float *y)
{
    float p[3] = { m[HUD_MTX_T / 4], m[HUD_MTX_T / 4 + 1], m[HUD_MTX_T / 4 + 2] };
    if (!_finite(p[0]) || !_finite(p[1]) || !_finite(p[2]) || fabsf(p[0]) > 1e6f || fabsf(p[1]) > 1e6f) return 0;
    return project(V, P, r, p, x, y);
}

/* Feet = node origin. Head: a Biped rig's Bip01_Head joint sits at the base of the head (the player
 * and villager models have no head-top bone), so the top of the hair is HUD_HEAD_K of the feet-to-joint
 * height above it; a rig without Bip01_Head (own-rig monsters) uses its topmost joint plus HUD_TOP_K.
 * No skeleton at all: tag_height render units above the feet (the old estimate). */
static int actor_shape(void *actor, const float V[12], const float P[16], const GameRect &r, Shape *s)
{
    float feet[3], sy = 1;
    memset(s, 0, sizeof *s);
    if (!actor_point(actor, feet, &sy) || !project(V, P, r, feet, &s->fx, &s->fy)) return 0;
    s->topY = s->lowY = s->fy;
    __try {
        uint8_t *a = (uint8_t *)actor, *model = *(uint8_t **)(a + HUD_A_MODEL), *sk = NULL, *slot;
        const float *mats = NULL;
        int n = 0, i;
        if (model) sk = *(uint8_t **)(model + HUD_M_SKELETON);
        if (sk) { n = *(uint16_t *)(sk + HUD_SK_COUNT); mats = *(const float **)(sk + HUD_SK_WORLD); }
        if (mats && n > 0 && n <= 512)
            for (i = 0; i < n; i++) {
                float x, y;
                if (!bone_screen(mats + 12 * i, V, P, r, &x, &y)) continue;
                if (!s->bones || y < s->topY) s->topY = y;
                if (!s->bones || y > s->lowY) s->lowY = y;
                s->bones++;
            }
        slot = *(uint8_t **)(a + HUD_A_SIGNAL_SLOT);
        if (slot && *(uint8_t *)(slot + HUD_SS_HEAD_OK) && bone_screen((const float *)(slot + HUD_SS_HEAD), V, P, r, &s->hx, &s->hy))
            s->head = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { s->bones = 0; s->head = 0; }
    if (s->head && s->fy - s->hy > 2.0f)
        s->tagY = s->hy - HUD_HEAD_K * (s->fy - s->hy);
    else if (s->bones && s->fy - s->topY > 2.0f)
        s->tagY = s->topY - HUD_TOP_K * (s->fy - s->topY);
    else {
        float h[3] = { feet[0], feet[1] - s_tagHeight * sy, feet[2] }, hx;
        s->head = 0;
        if (!project(V, P, r, h, &hx, &s->tagY)) return 0;
    }
    return _finite(s->tagY) != 0;
}

/* ------------------------------------------------------------------ drawing */

static ImU32 hp_color(float f)
{
    return f > 0.5f ? IM_COL32(90, 220, 90, 255) : f > 0.25f ? IM_COL32(240, 200, 60, 255) : IM_COL32(235, 70, 60, 255);
}

/* The HUD's text size: the overlay font (window height and the menu size) with the menu size taken
 * back out and this PC's HUD size put in. */
static float hud_px(void)
{
    return ImGui::GetFontSize() * options_ui(UI_HUD_SIZE) / (float)options_ui(UI_MENU_SIZE);
}

static void text_outlined(ImDrawList *dl, float size, ImVec2 pos, ImU32 col, const char *s)
{
    ImFont *f = ImGui::GetFont();
    ImU32 sh = IM_COL32(0, 0, 0, (col >> IM_COL32_A_SHIFT) * 200 / 255);
    dl->AddText(f, size, ImVec2(pos.x + 1, pos.y + 1), sh, s);
    dl->AddText(f, size, ImVec2(pos.x - 1, pos.y + 1), sh, s);
    dl->AddText(f, size, ImVec2(pos.x + 1, pos.y - 1), sh, s);
    dl->AddText(f, size, ImVec2(pos.x - 1, pos.y - 1), sh, s);
    dl->AddText(f, size, pos, col, s);
}

static void text_outlined_wrap(ImDrawList *dl, float size, ImVec2 pos, ImU32 col, const char *s, float wrap)
{
    ImFont *f = ImGui::GetFont();
    ImU32 sh = IM_COL32(0, 0, 0, (col >> IM_COL32_A_SHIFT) * 200 / 255);
    dl->AddText(f, size, ImVec2(pos.x + 1, pos.y + 1), sh, s, NULL, wrap);
    dl->AddText(f, size, ImVec2(pos.x - 1, pos.y + 1), sh, s, NULL, wrap);
    dl->AddText(f, size, ImVec2(pos.x + 1, pos.y - 1), sh, s, NULL, wrap);
    dl->AddText(f, size, ImVec2(pos.x - 1, pos.y - 1), sh, s, NULL, wrap);
    dl->AddText(f, size, pos, col, s, NULL, wrap);
}

static void bar(ImDrawList *dl, float x, float y, float w, float h, float f, ImU32 col)
{
    if (f < 0) f = 0;
    if (f > 1) f = 1;
    dl->AddRectFilled(ImVec2(x - 1, y - 1), ImVec2(x + w + 1, y + h + 1), IM_COL32(0, 0, 0, 170), 2.0f);
    if (f > 0) dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w * f, y + h), col, 2.0f);
}

/* ------------------------------------------------------------------ movable pieces
 * While the F9 panel is open (layout mode) the status line, the player list, the chat and the messages
 * (toasts) show a frame with their name and can be dragged with the mouse; where one is let go is kept in
 * rf4mp.ini [ui] (options_set_ui_pos: its anchor as fractions of the game image, uilayout.h). A piece with
 * nothing to show draws a sample while the panel is open. With the panel closed nothing here takes input.
 * Name tags and bubbles stay on their players. */
typedef struct { float x0, y0, x1, y1, ax, ay; int on; } Piece;
static Piece s_piece[UIP_COUNT];      /* this frame's box and anchor of each piece */
static int   s_layout;                /* this frame: the panel is open */
static int   s_drag = -1, s_hover = -1;
static float s_dragDx, s_dragDy, s_dragFx, s_dragFy;
static float s_chatBoxX, s_chatBoxY, s_chatBoxW;   /* where overlay.cpp puts the chat box */
static const char *const s_pieceName[UIP_COUNT] = { "Status", "Player list", "Chat", "Messages" };

/* a piece's anchor in window pixels: where it is being dragged, its saved place, or (defX, defY) */
static void piece_anchor(int which, const GameRect &r, float defX, float defY, float *ax, float *ay)
{
    float fx, fy;
    if (s_drag == which) { fx = s_dragFx; fy = s_dragFy; }
    else if (!options_ui_pos(which, &fx, &fy)) { *ax = defX; *ay = defY; return; }
    *ax = r.x + fx * r.w;
    *ay = r.y + fy * r.h;
}

/* a w x h piece whose pivot (px, py) sits on its anchor, kept on the image; remembered for dragging */
static ImVec2 piece_place(int which, const GameRect &r, float ax, float ay, float w, float h, float px, float py)
{
    Piece *p = &s_piece[which];
    float x, y;
    ui_place(ax, ay, w, h, px, py, r.x, r.y, r.w, r.h, &x, &y);
    p->x0 = x; p->y0 = y; p->x1 = x + w; p->y1 = y + h;
    p->ax = x + px * w; p->ay = y + py * h;   /* the anchor after keeping the piece on the image */
    p->on = 1;
    return ImVec2(x, y);
}

/* Layout mode, before the pieces are drawn: hover, grab, drag and drop (with last frame's boxes). The
 * panel keeps the mouse wherever ImGui wants it (over the panel, a combo open). */
static void layout_input(const GameRect &r)
{
    ImGuiIO &io = ImGui::GetIO();
    int i;
    s_hover = -1;
    if (s_drag >= 0 && (!s_layout || !ImGui::IsMouseDown(ImGuiMouseButton_Left))) {   /* let go (or the panel closed) */
        options_set_ui_pos(s_drag, s_dragFx, s_dragFy);
        s_drag = -1;
    }
    if (!s_layout) return;
    if (s_drag >= 0) {
        s_dragFx = ui_frac(io.MousePos.x - s_dragDx, r.x, r.w);
        s_dragFy = ui_frac(io.MousePos.y - s_dragDy, r.y, r.h);
        s_hover = s_drag;
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        return;
    }
    if (io.WantCaptureMouse || !ImGui::IsMousePosValid()) return;
    for (i = UIP_COUNT - 1; i >= 0; i--) {
        const Piece *p = &s_piece[i];
        if (p->on && io.MousePos.x >= p->x0 && io.MousePos.x < p->x1 && io.MousePos.y >= p->y0 && io.MousePos.y < p->y1) { s_hover = i; break; }
    }
    if (s_hover < 0) return;
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const Piece *p = &s_piece[s_hover];
        s_drag = s_hover;
        s_dragDx = io.MousePos.x - p->ax;
        s_dragDy = io.MousePos.y - p->ay;
        s_dragFx = ui_frac(p->ax, r.x, r.w);
        s_dragFy = ui_frac(p->ay, r.y, r.h);
    }
}

/* Layout mode, after the pieces: a frame and the name of each */
static void layout_frames(ImDrawList *dl)
{
    float size = hud_px() * 0.7f;
    int i;
    for (i = 0; i < UIP_COUNT; i++) {
        const Piece *p = &s_piece[i];
        int hot = i == s_hover || i == s_drag;
        ImU32 col = hot ? IM_COL32(255, 220, 90, 255) : IM_COL32(255, 220, 90, 170);
        float ly;
        if (!p->on) continue;
        dl->AddRectFilled(ImVec2(p->x0 - 3, p->y0 - 3), ImVec2(p->x1 + 3, p->y1 + 3), IM_COL32(255, 220, 90, hot ? 45 : 20), 4.0f);
        dl->AddRect(ImVec2(p->x0 - 3, p->y0 - 3), ImVec2(p->x1 + 3, p->y1 + 3), col, 4.0f, 0, hot ? 3.0f : 2.0f);
        ly = p->y0 - 5 - size >= 0 ? p->y0 - 5 - size : p->y1 + 5;   /* above the frame, or under it at the top */
        text_outlined(dl, size, ImVec2(floorf(p->x0), floorf(ly)), col, s_pieceName[i]);
    }
}

/* a sample of a piece that has nothing to show (layout mode): its name in a dim box */
static void sample_box(ImDrawList *dl, float size, ImVec2 tl, float w, float h, const char *text)
{
    ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    dl->AddRectFilled(tl, ImVec2(tl.x + w, tl.y + h), IM_COL32(0, 0, 0, 90), 4.0f);
    text_outlined(dl, size, ImVec2(floorf(tl.x + (w - ts.x) * 0.5f), floorf(tl.y + (h - ts.y) * 0.5f)), IM_COL32(235, 235, 235, 200), text);
}


/* ------------------------------------------------------------------ status chips
 * Another player's status conditions (and, in the list, its food buff) as small coloured tags in the
 * order of the game's own icon sheet (vitals.h). While the F9 panel is open a tag under the mouse shows
 * what it means. */
static const ImU32 s_condColor[VX_COUNT] = {
    IM_COL32(178, 102, 235, 235),   /* poison */
    IM_COL32(160, 165, 185, 235),   /* seal */
    IM_COL32(240, 210,  60, 235),   /* paralysis */
    IM_COL32(120, 150, 255, 235),   /* sleep */
    IM_COL32(240, 145,  60, 235),   /* fatigue */
    IM_COL32(110, 220, 240, 235),   /* cold */
    IM_COL32(235,  80,  70, 235),   /* faint */
};
#define HUD_FOOD_COLOR IM_COL32(120, 215, 110, 235)

static int vitals_fresh(int i)
{
    return s_pl[i].haveVitals && GetTickCount64() - s_pl[i].vitalsAt <= 5000;
}

static void chip_tooltip(float x0, float y0, float x1, float y1, int cond, int player)
{
    ImGuiIO &io = ImGui::GetIO();
    if (!s_layout || s_drag >= 0 || io.WantCaptureMouse || !ImGui::IsMousePosValid()) return;
    if (io.MousePos.x < x0 || io.MousePos.x >= x1 || io.MousePos.y < y0 || io.MousePos.y >= y1) return;
    if (cond >= 0) { ImGui::SetTooltip("%s: %s", k_vxConditions[cond].name, k_vxConditions[cond].what); return; }
    {
        char t[16], fb[24];
        int id = s_pl[player].v.food_item;
        const char *nm = id > 0 && id < HUD_MAX_ITEMS && s_itemName[id] ? s_itemName[id] : (snprintf(fb, sizeof fb, "item %d", id), fb);
        vx_food_time(s_pl[player].v.food_left, t, sizeof t);
        ImGui::SetTooltip("Food buff: %s\nabout %s left (counts down while the clock runs)", nm, t);
    }
}

/* the tags of one player from (x, y) (top-left), or only their width (draw = 0); food = also the buff */
static float status_chips(ImDrawList *dl, float size, float x, float y, int player, int food, int draw)
{
    const HudVitals *v = &s_pl[player].v;
    float pad = floorf(size * 0.25f + 1.0f), gap = floorf(size * 0.2f + 1.0f), w = 0.0f, h = size + 2.0f;
    int i;
    if (!vitals_fresh(player)) return 0.0f;
    for (i = -1; i < VX_COUNT; i++) {
        const char *tag = i < 0 ? "FOOD" : k_vxConditions[i].tag;
        ImU32 col = i < 0 ? HUD_FOOD_COLOR : s_condColor[i];
        float tw;
        if (i < 0 ? !(food && v->food_item) : !(v->ailments & k_vxConditions[i].bit)) continue;
        tw = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, tag).x + pad * 2.0f;
        if (w > 0.0f) w += gap;
        if (draw) {
            float cx = floorf(x + w);
            dl->AddRectFilled(ImVec2(cx, y), ImVec2(cx + tw, y + h), col, 3.0f);
            dl->AddRect(ImVec2(cx, y), ImVec2(cx + tw, y + h), IM_COL32(0, 0, 0, 160), 3.0f);
            dl->AddText(ImGui::GetFont(), size, ImVec2(cx + pad, y + 1.0f), IM_COL32(15, 15, 15, 255), tag);
            chip_tooltip(cx, y, cx + tw, y + h, i, player);
        }
        w += tw;
    }
    return w;
}

static const char *label_of(int i, char *buf, int n)
{
    if (s_pl[i].name[0]) return s_pl[i].name;
    snprintf(buf, n, "Player %d", i + 1);
    return buf;
}

/* the newest chat line of this player, if it is younger than CHAT_BUBBLE_MS; *alpha fades the end */
static int chat_bubble(int player, ChatLine *l, float *alpha)
{
    ULONGLONG now = GetTickCount64();
    int k;
    for (k = 0; k < CHAT_LINES && chat_get(k, l); k++) {
        ULONGLONG age = now - l->at;
        if (age >= CHAT_BUBBLE_MS) return 0;
        if (l->player != player) continue;
        *alpha = age > CHAT_BUBBLE_MS - TOAST_FADE ? (float)(CHAT_BUBBLE_MS - age) / TOAST_FADE : 1.0f;
        return 1;
    }
    return 0;
}

/* a speech bubble whose tail points down at (x, y) */
static void draw_bubble(ImDrawList *dl, float size, float x, float y, const char *text, float a)
{
    float wrap = size * 14.0f, pad = size * 0.35f, tail = size * 0.4f;
    ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, wrap, text);
    float bx = floorf(x - ts.x * 0.5f), by = floorf(y - tail - pad - ts.y);
    ImU32 bg = IM_COL32(250, 250, 245, (int)(225 * a));
    dl->AddRectFilled(ImVec2(bx - pad, by - pad), ImVec2(bx + ts.x + pad, by + ts.y + pad), bg, pad);
    dl->AddTriangleFilled(ImVec2(x - tail * 0.6f, y - tail), ImVec2(x + tail * 0.6f, y - tail), ImVec2(x, y), bg);
    dl->AddText(ImGui::GetFont(), size, ImVec2(bx, by), IM_COL32(25, 25, 30, (int)(255 * a)), text, NULL, wrap);
}

static void draw_tags(ImDrawList *dl, const float V[12], const float P[16], const GameRect &r)
{
    float size = hud_px() * 0.85f, k = r.h / 240.0f;
    int i;
    for (i = 0; i < 4; i++) {
        char lb[32];
        const char *name;
        float x, y;
        ImVec2 ts;
        Shape sh;
        void *a;
        if (!s_pl[i].known || !s_pl[i].slot) continue;
        for (int c = 0; c < COMP_MAX; c++) {   /* this player's companions (companions.c): a small HP bar over each */
            float f, bw = 20.0f * k, bh = k > 2.0f ? 1.5f * k : 3.0f;
            void *ca = companions_hp(s_pl[i].slot, c, &f);
            if (!ca || !actor_shape(ca, V, P, r, &sh)) continue;
            x = sh.fx;
            y = sh.tagY - 2.0f * k;
            if (x < r.x - 40 || x > r.x + r.w + 40 || y < r.y - 40 || y > r.y + r.h + 40) continue;
            bar(dl, x - bw * 0.5f, y - bh, bw, bh, f, hp_color(f));
        }
        a = puppet_actor(s_pl[i].slot);
        if (!a || !actor_shape(a, V, P, r, &sh)) continue;
        x = sh.fx;
        y = sh.tagY - 2.0f * k;                            /* a small gap above the hair */
        if (x < r.x - 40 || x > r.x + r.w + 40 || y < r.y - 40 || y > r.y + r.h + 40) continue;
        name = label_of(i, lb, sizeof lb);
        {   /* scenecast: the player is in a cutscene (PST_BUSY: any scene but a plain talk) */
            static char busy[4][48];
            int f = puppet_flags(s_pl[i].slot);
            if (f >= 0 && (f & PST_BUSY)) { _snprintf(busy[i], sizeof busy[i] - 1, "%s (cutscene)", name); busy[i][sizeof busy[i] - 1] = 0; name = busy[i]; }
        }
        ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, name);
        if (s_pl[i].haveVitals && s_pl[i].v.hp_max > 0) {
            float bw = 30.0f * k, bh = k > 2.0f ? 1.5f * k : 3.0f;
            bar(dl, x - bw * 0.5f, y - bh, bw, bh, (float)s_pl[i].v.hp / (float)s_pl[i].v.hp_max,
                hp_color((float)s_pl[i].v.hp / (float)s_pl[i].v.hp_max));
            y -= bh + 2.0f;
        }
        text_outlined(dl, size, ImVec2(floorf(x - ts.x * 0.5f), floorf(y - ts.y)), s_color[i], name);
        {   /* its status conditions (no food buff here), a row of small tags over the name */
            float cs = size * 0.7f, cw = status_chips(dl, cs, 0, 0, i, 0, 0);
            if (cw > 0.0f) {
                status_chips(dl, cs, floorf(x - cw * 0.5f), floorf(y - ts.y - cs - 4.0f), i, 0, 1);
                y -= cs + 4.0f;
            }
        }
        {   /* what this player said last (chat.c), over the tag */
            ChatLine l;
            float ba;
            if (chat_bubble(i, &l, &ba)) draw_bubble(dl, size, x, y - ts.y - 2.0f, l.text, ba);
        }
    }
}

/* What this player said last, over its own head (it has no name tag): where a tag would sit. */
static void draw_own_bubble(ImDrawList *dl, const float V[12], const float P[16], const GameRect &r)
{
    float size = hud_px() * 0.85f, k = r.h / 240.0f, ba, x, y;
    uint8_t *a = player0();
    ChatLine l;
    Shape sh;
    if (!a || !chat_bubble(mp_player_index(), &l, &ba) || !actor_shape(a, V, P, r, &sh)) return;
    x = sh.fx;
    y = sh.tagY - 2.0f * k;
    if (x < r.x - 40 || x > r.x + r.w + 40 || y < r.y - 40 || y > r.y + r.h + 40) return;
    draw_bubble(dl, size, x, y, l.text, ba);
}

/* Where the chat sits: its anchor is the chat box's upper-left corner (overlay.cpp draws the box there),
 * the log grows up from just above it. Default: lower left, the box at 81% of the height. The piece is
 * kept on the image with room for three log lines (not the log's live height: the box would jump while
 * lines come and go). Every frame, before the box is drawn. */
static void chat_place(const GameRect &r)
{
    float fs = ImGui::GetFontSize(), size = hud_px() * 0.8f, w = r.w * 0.45f, ax, ay;
    float boxH = ImGui::GetFrameHeight() + ImGui::GetStyle().WindowPadding.y * 2.0f, logH = 3.0f * (size + 8.0f) + r.h * 0.01f;
    ImVec2 tl;
    if (w < fs * 20) w = fs * 20;
    piece_anchor(UIP_CHAT, r, r.x + fs * 0.6f, r.y + r.h * 0.81f, &ax, &ay);
    tl = piece_place(UIP_CHAT, r, ax, ay, w, logH + boxH, 0.0f, logH / (logH + boxH));
    s_chatBoxX = tl.x; s_chatBoxY = tl.y + logH; s_chatBoxW = w;
}

extern "C" void hud_chat_box(float *x, float *y, float *w) { *x = s_chatBoxX; *y = s_chatBoxY; *w = s_chatBoxW; }

/* The chat log: the newest CHAT_LINES lines, ending just above the chat box (chat_place). A line shows
 * for CHAT_SHOW_MS; all of them while the box or the F9 panel is open. */
static void draw_chat(ImDrawList *dl, const GameRect &r)
{
    float size = hud_px() * 0.8f, wrap = r.w * 0.45f, x = s_chatBoxX + 6.0f, y = s_chatBoxY - r.h * 0.01f;
    ULONGLONG now = GetTickCount64();
    int open = overlay_chat_open() || s_layout, k;
    ChatLine l;
    if (wrap < size * 16) wrap = size * 16;
    if (s_layout) {   /* the box's place, and a sample when the log is empty */
        Piece *p = &s_piece[UIP_CHAT];
        sample_box(dl, size, ImVec2(s_chatBoxX, s_chatBoxY), s_chatBoxW, p->y1 - s_chatBoxY, "T opens the chat box here");
        if (!chat_count()) sample_box(dl, size, ImVec2(s_chatBoxX, y - size - 8.0f), size * 12.0f, size + 8.0f, "Chat messages");
    }
    for (k = 0; k < CHAT_LINES && chat_get(k, &l); k++) {
        char full[24 + CHAT_TEXT_BYTES + 4];
        ULONGLONG age = now - l.at;
        float a = 1.0f;
        ImVec2 ts;
        if (!open) {
            if (age >= CHAT_SHOW_MS) break;   /* the older ones are older still */
            if (age > CHAT_SHOW_MS - CHAT_FADE_MS) a = (float)(CHAT_SHOW_MS - age) / CHAT_FADE_MS;
        }
        snprintf(full, sizeof full, "%s: %s", l.name, l.text);
        ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, wrap, full);
        y -= ts.y + 4.0f;
        dl->AddRectFilled(ImVec2(x - 6, y - 2), ImVec2(x + ts.x + 6, y + ts.y + 2), IM_COL32(0, 0, 0, (int)(110 * a)), 4.0f);
        text_outlined_wrap(dl, size, ImVec2(floorf(x), floorf(y)), IM_COL32(255, 255, 255, (int)(255 * a)), full, wrap);
        {   /* the name in the player's colour, over the white copy */
            ImU32 c = (s_color[l.player & 3] & ~IM_COL32_A_MASK) | ((ImU32)(255 * a) << IM_COL32_A_SHIFT);
            char nm[28];
            snprintf(nm, sizeof nm, "%s:", l.name);
            dl->AddText(ImGui::GetFont(), size, ImVec2(floorf(x), floorf(y)), c, nm);
        }
    }
    if (s_layout && y - 2.0f < s_piece[UIP_CHAT].y0) s_piece[UIP_CHAT].y0 = y - 2.0f;   /* the frame takes in the whole log */
}

/* the log is up: in the field, or while a scene holds this player waiting (in bed, the festival lobby; chat.c) */
static int chat_wants_frame(void)
{
    ChatLine l;
    if (!chat_get(0, &l) || GetTickCount64() - l.at >= CHAT_SHOW_MS) return 0;
    return in_field() || chat_waiting();
}

extern "C" uint32_t hud_player_color(int player) { return s_color[player & 3]; }

/* show = the list is on and the world is visible; otherwise only the sample of layout mode */
static void draw_list(ImDrawList *dl, const GameRect &r, int show)
{
    /* one row per player: name and where they are, then HP with RP stacked under it; the dark box is
     * as wide as its widest row (sizes follow the font, not the window). Its anchor is the box's upper-left
     * corner; default: under the HP panel at hud_list_x / hud_list_y (logical px of the 400 x 240 image). */
    float k = r.h / 240.0f, size = hud_px() * 0.8f;
    float x, y, lineH = size + 4.0f, whereH = size * 0.85f + 3.0f, ax, ay;   /* whereH: the room, a line under the name */
    float bw = size * 5.0f, bh = (float)(int)(size * 0.18f + 1.0f), indent = size * 0.8f, wmax = 0.0f;
    uint16_t myRoom = RF4V(uint16_t, RVA_g_currentRoomId);
    int i, rows = 0;
    ULONGLONG now = GetTickCount64();
    char where[4][96];
    const char *names[4];
    char lbs[4][32];
    float h = 0.0f;
    for (i = 0; i < 4; i++) {
        char fb[24];
        float wn, ww;
        names[i] = NULL;
        if (!show || !s_pl[i].known) continue;
        names[i] = label_of(i, lbs[i], sizeof lbs[i]);
        if (!s_pl[i].haveVitals || now - s_pl[i].vitalsAt > 5000) snprintf(where[i], sizeof where[i], "...");
        else if (s_pl[i].v.room == 0xFFFF) snprintf(where[i], sizeof where[i], "at the title");
        else if (s_mapNamesOk == 1) snprintf(where[i], sizeof where[i], "%s", map_name(s_pl[i].v.room, fb, sizeof fb));
        else snprintf(where[i], sizeof where[i], "%s", s_pl[i].v.room == myRoom ? "here" : "elsewhere");   /* no map names */
        wn = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, names[i]).x;
        ww = ImGui::GetFont()->CalcTextSizeA(size * 0.85f, FLT_MAX, 0.0f, where[i]).x;
        {   /* status conditions and the food buff behind the name; the room has a line of its own under it */
            float cw = status_chips(dl, size * 0.7f, 0, 0, i, 1, 0);
            if (cw > 0.0f) wn += size * 0.5f + cw;
        }
        if (indent + wn > wmax) wmax = indent + wn;
        if (indent + ww > wmax) wmax = indent + ww;
        if (indent + bw > wmax) wmax = indent + bw;
        h += lineH + whereH;
        if (s_pl[i].haveVitals && s_pl[i].v.hp_max > 0) h += bh * 2.0f + 6.0f;
        rows++;
    }
    piece_anchor(UIP_LIST, r, r.x + s_listX * (r.w / 400.0f) - 6.0f, r.y + s_listY * k - 4.0f, &ax, &ay);
    if (!rows) {
        if (s_layout) sample_box(dl, size, piece_place(UIP_LIST, r, ax, ay, size * 9.0f, (lineH + whereH + bh * 2.0f + 6.0f) * 2.0f, 0, 0),
                                 size * 9.0f, (lineH + whereH + bh * 2.0f + 6.0f) * 2.0f, options_get(OPT_SHOW_PLAYER_LIST) ? "Player list" : "Player list (off)");
        return;
    }
    {
        ImVec2 tl = piece_place(UIP_LIST, r, ax, ay, wmax + 12.0f, h + 6.0f, 0, 0);
        x = tl.x + 6.0f; y = tl.y + 4.0f;
    }
    dl->AddRectFilled(ImVec2(x - 6, y - 4), ImVec2(x + wmax + 6, y + h + 2), IM_COL32(0, 0, 0, 90), 6.0f);
    for (i = 0; i < 4; i++) {
        if (!names[i]) continue;
        dl->AddCircleFilled(ImVec2(x + size * 0.3f, y + size * 0.55f), size * 0.28f, s_color[i]);
        text_outlined(dl, size, ImVec2(x + indent, y), s_color[i], names[i]);
        {   /* the status tags beside the name, the room on the line under it */
            float nx = x + indent + ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, names[i]).x + size * 0.5f;
            status_chips(dl, size * 0.7f, floorf(nx), floorf(y + size * 0.15f), i, 1, 1);
        }
        y += lineH;
        text_outlined(dl, size * 0.85f, ImVec2(x + indent, y - 2.0f), IM_COL32(230, 230, 230, 230), where[i]);
        y += whereH;
        if (s_pl[i].haveVitals && s_pl[i].v.hp_max > 0) {
            float f = (float)s_pl[i].v.hp / (float)s_pl[i].v.hp_max;
            bar(dl, x + indent, y, bw, bh, f, hp_color(f));
            if (s_pl[i].v.rp_max > 0)
                bar(dl, x + indent, y + bh + 2.0f, bw, bh, (float)s_pl[i].v.rp / (float)s_pl[i].v.rp_max,
                    IM_COL32(80, 160, 255, 255));
            y += bh * 2.0f + 6.0f;
        }
    }
}

/* The messages: centred under their anchor (the top centre of the stack; default 18% of the height) */
static void draw_toasts(ImDrawList *dl, const GameRect &r)
{
    float size = hud_px(), y, cx, ax, ay, w = 0.0f, h = 0.0f;
    ULONGLONG now = GetTickCount64();
    int i;
    ImVec2 tl;
    expire_toasts(now);   /* also here: with hud_tick switched off by its fault guard, a warning still goes */
    lock();
    for (i = 0; i < s_toastCount; i++) {   /* the stack's size, to keep it on the image */
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, s_toast[i].text);
        if (ts.x + 24.0f > w) w = ts.x + 24.0f;
        h += ts.y + 12.0f;
    }
    piece_anchor(UIP_TOASTS, r, r.x + r.w * 0.5f, r.y + r.h * 0.18f - 4.0f, &ax, &ay);
    if (!s_toastCount) {
        unlock();
        if (s_layout) {
            w = size * 16.0f; h = size + 8.0f;
            sample_box(dl, size, piece_place(UIP_TOASTS, r, ax, ay, w, h, 0.5f, 0.0f), w, h, "Messages (joins, leaves, notes)");
        }
        return;
    }
    tl = piece_place(UIP_TOASTS, r, ax, ay, w, h - 4.0f, 0.5f, 0.0f);
    cx = tl.x + w * 0.5f;
    y = tl.y + 4.0f;
    for (i = 0; i < s_toastCount; i++) {
        ULONGLONG age = now - s_toast[i].at;
        float a = age > s_toast[i].ms - TOAST_FADE ? (float)((double)s_toast[i].ms - (double)age) / TOAST_FADE : 1.0f;
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, s_toast[i].text);
        float x = cx - ts.x * 0.5f;
        if (a <= 0) continue;
        dl->AddRectFilled(ImVec2(x - 12, y - 4), ImVec2(x + ts.x + 12, y + ts.y + 4), IM_COL32(0, 0, 0, (int)(150 * a)), 8.0f);
        text_outlined(dl, size, ImVec2(floorf(x), floorf(y)),
                      s_toast[i].warn ? IM_COL32(255, 190, 60, (int)(255 * a)) : IM_COL32(255, 255, 255, (int)(255 * a)), s_toast[i].text);
        y += ts.y + 12;
    }
    unlock();
}

/* The connection status (mp_status_short); its anchor is the box's lower-left corner, by default the
 * lower-left corner of the game image. */
static void draw_status(ImDrawList *dl, const GameRect &r)
{
    char line[200];
    float size = hud_px() * 0.75f, pad = size * 0.4f, ax, ay;
    int on = options_get(OPT_SHOW_STATUS);
    ImVec2 ts, tl;
    float x, y;
    if (!on || !mp_status_short(line, sizeof line)) {
        if (!s_layout) return;
        snprintf(line, sizeof line, on ? "Connection status" : "Connection status (off)");
    } else overlay_note_text(line);
    ts = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, line);
    piece_anchor(UIP_STATUS, r, r.x + pad, r.y + r.h - pad * 1.5f, &ax, &ay);
    tl = piece_place(UIP_STATUS, r, ax, ay, ts.x + pad * 2.0f, ts.y + pad, 0.0f, 1.0f);
    x = floorf(tl.x + pad);
    y = floorf(tl.y + pad * 0.5f);
    dl->AddRectFilled(ImVec2(x - pad, y - pad * 0.5f), ImVec2(x + ts.x + pad, y + ts.y + pad * 0.5f), IM_COL32(0, 0, 0, 110), pad);
    text_outlined(dl, size, ImVec2(x, y), IM_COL32(235, 235, 235, 230), line);
}

static void draw_debug(ImDrawList *dl, const float V[12], const float P[16], const GameRect &r)
{
    static ULONGLONG lastLog;
    float p[3], sy = 1, x = 0, y = 0;
    uint8_t *me = player0();
    int ok = me && actor_point(me, p, &sy) && project(V, P, r, p, &x, &y);
    Shape sh = {};
    int shaped = me && actor_shape(me, V, P, r, &sh);
    dl->AddRect(ImVec2(r.x, r.y), ImVec2(r.x + r.w, r.y + r.h), IM_COL32(255, 0, 255, 200));
    {   /* green plus = centre of the assumed game image (where the camera axis lands) */
        float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
        dl->AddLine(ImVec2(cx - 6, cy), ImVec2(cx + 6, cy), IM_COL32(0, 255, 0, 255), 1);
        dl->AddLine(ImVec2(cx, cy - 6), ImVec2(cx, cy + 6), IM_COL32(0, 255, 0, 255), 1);
    }
    if (ok) {   /* red cross = the node origin (feet) */
        dl->AddLine(ImVec2(x - 8, y), ImVec2(x + 8, y), IM_COL32(255, 0, 0, 255), 2);
        dl->AddLine(ImVec2(x, y - 8), ImVec2(x, y + 8), IM_COL32(255, 0, 0, 255), 2);
    }
    if (shaped) {
        /* cyan dots = every joint of this player's skeleton: they must sit on the drawn body if the
         * image placement is right; orange = Bip01_Head; yellow circle = the tag anchor */
        __try {
            uint8_t *model = *(uint8_t **)(me + HUD_A_MODEL), *sk = model ? *(uint8_t **)(model + HUD_M_SKELETON) : NULL;
            const float *mats = sk ? *(const float **)(sk + HUD_SK_WORLD) : NULL;
            int n = sk ? *(uint16_t *)(sk + HUD_SK_COUNT) : 0, i;
            for (i = 0; mats && i < n && i < 512; i++) {
                float bx, by;
                if (bone_screen(mats + 12 * i, V, P, r, &bx, &by)) dl->AddCircleFilled(ImVec2(bx, by), 2.5f, IM_COL32(0, 230, 255, 220));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (sh.head) dl->AddCircleFilled(ImVec2(sh.hx, sh.hy), 4.0f, IM_COL32(255, 150, 0, 255));
        dl->AddCircle(ImVec2(sh.fx, sh.tagY), 6, IM_COL32(255, 255, 0, 255), 0, 2);
    }
    if (GetTickCount64() - lastLog > 5000) {
        lastLog = GetTickCount64();
        if (me) {
            float k = r.h / 240.0f;
            int32_t ax = 0, ay = 0, ah = 0;
            __try { ax = *(int32_t *)(me + ACTOR_X); ay = *(int32_t *)(me + ACTOR_Y); ah = *(int32_t *)(me + 0x50); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            mp_log("hud debug: actor x %.2f y %.2f h %.2f | node %s %.2f %.2f %.2f -> win %.1f %.1f | rect %.0f,%.0f %.0fx%.0f aspect %.4f (%s)",
                   ax / 4096.0, ay / 4096.0, ah / 4096.0,
                   ok ? "" : "(none)", ok ? p[0] : 0, ok ? p[1] : 0, ok ? p[2] : 0, x, y, r.x, r.y, r.w, r.h, r.aspect,
                   s_stretch ? "stretch" : "fit");
            if (shaped)
                mp_log("hud debug: skeleton %d joints | in logical px from the node: lowest joint %+.1f, topmost %+.1f, head %s%+.1f, tag %+.1f",
                       sh.bones, (sh.lowY - sh.fy) / k, (sh.topY - sh.fy) / k, sh.head ? "" : "(none) ",
                       sh.head ? (sh.hy - sh.fy) / k : 0.0f, (sh.tagY - sh.fy) / k);
            mp_log("hud debug: V %.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f | t %.2f %.2f %.2f",
                   V[0], V[1], V[2], V[3], V[4], V[5], V[6], V[7], V[8], V[9], V[10], V[11]);
            mp_log("hud debug: P %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f",
                   P[0], P[1], P[2], P[3], P[4], P[5], P[6], P[7], P[8], P[9], P[10], P[11], P[12], P[13], P[14], P[15]);
            __try {
                uint8_t *node = *(uint8_t **)(me + 0x18), *cs = (uint8_t *)RF4(HUD_RVA_CameraState);
                uint8_t *mt = RF4V(uint8_t *, RVA_g_currentMapTask), *wb = mt ? *(uint8_t **)(mt + TASK_WORK_BUFFER) : NULL;
                const float *R = node ? (const float *)(node + 32) : NULL, *S = node ? (const float *)(node + HUD_NODE_SCALE) : NULL;
                mp_log("hud debug: camera state %.2f %.2f | map scroll tile %d %d | actor tile %d %d depth %.2f",
                       *(int32_t *)(cs + 0x10) / 4096.0, *(int32_t *)(cs + 0x14) / 4096.0,
                       wb ? *(int32_t *)(wb + 44) : -1, wb ? *(int32_t *)(wb + 48) : -1,
                       *(int32_t *)(me + 0xCC), *(int32_t *)(me + 0xD0), *(int32_t *)(me + 0x60) / 4096.0);
                if (R) mp_log("hud debug: node rot %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | scale %.3f %.3f %.3f | flags %08X",
                              R[0], R[1], R[2], R[3], R[4], R[5], R[6], R[7], R[8], R[9], R[10], R[11], S[0], S[1], S[2],
                              *(uint32_t *)(node + HUD_NODE_FLAGS));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
    }
}

extern "C" int hud_wants_frame(void)
{
    int i, any = 0;
    char line[200];
    if (s_toastCount) return 1;
    if (s_debug && player0()) return 1;
    if (chat_wants_frame()) return 1;
    if (options_get(OPT_SHOW_STATUS) && mp_status_short(line, sizeof line)) return 1;
    for (i = 0; i < 4; i++) any |= s_pl[i].known;
    if (!any || !(options_get(OPT_SHOW_NAMES) || options_get(OPT_SHOW_PLAYER_LIST))) return 0;
    return world_visible();
}

extern "C" void hud_draw(void)
{
    ImDrawList *dl = ImGui::GetBackgroundDrawList();
    float V[12], P[16];
    int cam = camera_matrices(V, P);
    GameRect r = game_rect(cam ? P : NULL);
    int wv = world_visible(), list = wv && options_get(OPT_SHOW_PLAYER_LIST), i;
    s_layout = overlay_is_open();
    layout_input(r);                             /* the panel is open: drag the pieces (last frame's boxes) */
    for (i = 0; i < UIP_COUNT; i++) s_piece[i].on = 0;
    chat_place(r);                               /* where the chat box goes (overlay.cpp draws it after this) */
    s_piece[UIP_CHAT].on = s_layout;
    if (wv) {
        if (cam && options_get(OPT_SHOW_NAMES) && options_get(OPT_SHOW_PLAYERS)) draw_tags(dl, V, P, r);
        if (cam) draw_own_bubble(dl, V, P, r);   /* what I said, over my own head */
        if (cam && s_debug) draw_debug(dl, V, P, r);
    }
    if (list || s_layout) draw_list(dl, r, list);
    if (in_field() || overlay_chat_open() || chat_waiting() || s_layout) draw_chat(dl, r);
    draw_toasts(dl, r);
    draw_status(dl, r);
    if (s_layout) layout_frames(dl);
}
