/* pad.cpp - controller support for the F9 panel and emotes (DESIGN.md section 14, "Controller").
 *
 * How RF4S reads a controller. SDL2 opens it: `Sdl_DispatchEvent` +0x3F2430 calls SDL_GameControllerOpen
 * on SDL_CONTROLLERDEVICEADDED (1619) and keeps the handle in its gamepad object (+160). Every frame
 * `Gamepad_Pump` +0x3F2CC0 (from `EventLoop_PumpEvents` +0x3E9980) reads each opened controller with
 * SDL_GameControllerGetButton (15 buttons: the pair table at +0x4AE0C0, SDL index -> key code
 * 0x100000 | n) and SDL_GameControllerGetAxis (axes 0..5); a button that changed becomes a key event
 * (`Gamepad_DispatchButton` +0x3E2990 -> `Input_OnKeyDown` / `Input_OnKeyUp` +0x322C30 / +0x323870:
 * g_pressedKeysSet and the keyDown listeners), an axis goes to `Gamepad_DispatchAxis`. The named actions
 * bound to the pressed keys become the game's button mask (`Gamepad_ReadAbstractControllerIntoNpad`
 * +0x3BF600, the only caller of `Input_IsActionPressed` +0x322940; `Input_PackNpadButtonsAndSticks`
 * +0x1C2C90), which the input tick +0x1C1780 that mp.c hooks turns into the pad block gameplay reads.
 *
 * This file replaces those two read imports. Each call goes through to SDL; the value is kept per
 * controller handle (what this file decides on), and the game is given that value, or "up" / 0 where
 * this file holds the controller back. No second handle and no SDL call of its own, so it works wherever
 * the game's own controller support works (also under Wine / CrossOver: the same SDL2.dll). Because the
 * game's own reads are what is held back, a held-back button reaches no part of the game (key set,
 * listeners, pad block), and a button let through later goes down through the game's own path. A plain
 * joystick without an SDL mapping goes through joystick events instead (cases 1536..1540) and is not
 * seen here.
 *
 * Held back: while the panel, the chat box or the wheel is open, every button and both sticks (the game
 * sees the controller let go); after one closes, each button still down until it is let go (so a button
 * held across the close is no press); a combo button while the combo may still form (pad_logic.h; a tap
 * is then given to the game as one read down, one up). Combos: rf4mp.ini [ui] pad_menu = back+start,
 * pad_emotes = l3+r3; "off" switches one off. The wheel and the panel's Emotes tab show the game's own
 * emote pictures (below, "emote pictures"). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "imgui.h"
#include "fontpick_logic.h"     /* fp_manifest_find: where a file lies in its .mbundle */
#include "emoteicon_logic.h"    /* emoteicons: .texture frames, BC7 */

extern "C" {
#include "pad.h"
#include "pad_logic.h"
#include "overlay.h"
#include "emotes.h"
#include "hud.h"
void  mp_log(const char *fmt, ...);
void *mp_hook_import(const char *dll, const char *func, void *dest);
int   mp_world_ready(void);
}
static void ei_start(void);   /* emoteicons, below */

#define PAD_SLOTS      4      /* controller handles kept */
#define PAD_STALE      30     /* frames without a read: that controller is gone (the game drops a removed one) */
#define PAD_WHEEL_DEAD 0.5f   /* stick deflection that picks a wheel slot */
#define PB_ALL         ((1u << PB_COUNT) - 1)

typedef uint8_t (*GetButtonFn)(void *gc, int button);
typedef int16_t (*GetAxisFn)(void *gc, int axis);
static GetButtonFn s_origButton;
static GetAxisFn   s_origAxis;

/* what SDL said, per handle (Gamepad_Pump runs on the game thread, like the tick and the swap) */
static struct { void *gc; volatile uint32_t buttons; volatile int16_t axis[6]; volatile uint32_t seen; } s_pads[PAD_SLOTS];
static volatile uint32_t s_frame = 1;
static volatile uint32_t s_block;              /* buttons the game reads as up */
static volatile LONG     s_inject;             /* buttons the game reads as down once (a replayed tap) */
static volatile int      s_blockAxes;          /* the game reads both sticks and the triggers as 0 */
static volatile DWORD    s_tickMs;             /* the last pad_tick: none for a second (switched off by a fault
                                                  guard, a mode without the tick) = nothing held back */

static uint32_t s_menuCombo, s_emoteCombo;     /* [ui] pad_menu / pad_emotes */
static char     s_menuLabel[48], s_emoteLabel[48];
static int      s_connected, s_told;
static uint32_t s_down;                        /* buttons down, all controllers */
static float    s_lx, s_ly, s_rx, s_ry, s_lt, s_rt;   /* -1..1 (y up +), triggers 0..1 */

static PadChord s_chord;
static uint32_t s_stuck;                       /* down when a window closed: hidden until let go */
static int      s_wasHidden, s_wasPanel;
static uint32_t s_panelIgnore, s_panelFeed, s_panelPrev;
static int      s_wheel, s_wheelSel;
static uint32_t s_wheelIgnore, s_wheelPrev;

static int slot_of(void *gc)
{
    int i, old = 0;
    for (i = 0; i < PAD_SLOTS; i++) if (s_pads[i].gc == gc) return i;
    for (i = 0; i < PAD_SLOTS; i++) {   /* a new handle: a free slot, else the one read longest ago */
        if (!s_pads[i].gc) { old = i; break; }
        if ((int32_t)(s_pads[i].seen - s_pads[old].seen) < 0) old = i;
    }
    s_pads[old].gc = gc;
    s_pads[old].buttons = 0;
    memset((void *)s_pads[old].axis, 0, sizeof s_pads[old].axis);
    return old;
}

static uint8_t button_hook(void *gc, int b)
{
    uint8_t v = s_origButton(gc, b);
    if (gc && b >= 0 && b < PB_COUNT) {   /* the pair table also asks for index 20 (touchpad, read as Back): left alone */
        uint32_t bit = 1u << b;
        int i = slot_of(gc);
        if (v) s_pads[i].buttons |= bit;
        else s_pads[i].buttons &= ~bit;
        s_pads[i].seen = s_frame;
        if (GetTickCount() - s_tickMs > 1000) return v;
        if (s_inject & bit) { InterlockedAnd(&s_inject, ~(LONG)bit); return 1; }   /* one read down, the next one up */
        if (s_block & bit) return 0;
    }
    return v;
}

static int16_t axis_hook(void *gc, int a)
{
    int16_t v = s_origAxis(gc, a);
    if (gc && a >= 0 && a < 6) {
        int i = slot_of(gc);
        s_pads[i].axis[a] = v;
        s_pads[i].seen = s_frame;
        if (s_blockAxes && GetTickCount() - s_tickMs <= 1000) return 0;
    }
    return v;
}

static void read_combo(const char *ini, const char *key, const char *def, uint32_t *mask, char *label, int n)
{
    char v[64];
    GetPrivateProfileStringA("ui", key, def, v, sizeof v, ini);
    *mask = pad_combo_parse(v);
    if (!*mask && _stricmp(v, "off") && _stricmp(v, "none") && strcmp(v, "0")) {
        mp_log("pad: [ui] %s=%s not understood (two to four of a b x y back start l3 r3 lb rb up down left right, joined by +); using %s", key, v, def);
        *mask = pad_combo_parse(def);
    }
    pad_combo_label(*mask, label, n);
}

extern "C" void pad_install(void)
{
    char ini[MAX_PATH], *slash;
    GetModuleFileNameA(NULL, ini, sizeof ini);
    if ((slash = strrchr(ini, '\\'))) *slash = 0;
    strcat_s(ini, sizeof ini, "\\rf4mp.ini");
    read_combo(ini, "pad_menu", "back+start", &s_menuCombo, s_menuLabel, sizeof s_menuLabel);
    read_combo(ini, "pad_emotes", "l3+r3", &s_emoteCombo, s_emoteLabel, sizeof s_emoteLabel);
    if (s_emoteCombo && s_emoteCombo == s_menuCombo) {
        mp_log("pad: [ui] pad_emotes is the same as pad_menu; the emote wheel has no combo");
        s_emoteCombo = 0;
        s_emoteLabel[0] = 0;
    }
    s_origButton = (GetButtonFn)mp_hook_import("SDL2.dll", "SDL_GameControllerGetButton", (void *)button_hook);
    s_origAxis = (GetAxisFn)mp_hook_import("SDL2.dll", "SDL_GameControllerGetAxis", (void *)axis_hook);
    if (!s_origButton || !s_origAxis) {   /* both or neither */
        mp_log("pad: SDL controller imports not found; no controller support");
        if (s_origButton) mp_hook_import("SDL2.dll", "SDL_GameControllerGetButton", (void *)s_origButton);
        if (s_origAxis) mp_hook_import("SDL2.dll", "SDL_GameControllerGetAxis", (void *)s_origAxis);
        s_origButton = NULL;
        s_origAxis = NULL;
        return;
    }
    mp_log("pad: controller combos: menu %s, emote wheel %s", s_menuCombo ? s_menuLabel : "off", s_emoteCombo ? s_emoteLabel : "off");
    ei_start();   /* emoteicons: the emote pictures, read and decoded off the game thread */
}

static int game_in_front(void)
{
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static float stick(int16_t v) { return v < -32767 ? -1.0f : (float)v / 32767.0f; }

static void gather(void)
{
    int i, best = -1;
    float bestMag = -1.0f;
    s_down = 0;
    s_connected = 0;
    for (i = 0; i < PAD_SLOTS; i++) {
        float x, y;
        if (!s_pads[i].gc || s_frame - s_pads[i].seen > PAD_STALE) continue;
        s_connected = 1;
        s_down |= s_pads[i].buttons;
        x = stick(s_pads[i].axis[0]);
        y = stick(s_pads[i].axis[1]);
        if (x * x + y * y > bestMag) { bestMag = x * x + y * y; best = i; }
    }
    if (best < 0) { s_lx = s_ly = s_rx = s_ry = s_lt = s_rt = 0; return; }
    s_lx = stick(s_pads[best].axis[0]);
    s_ly = -stick(s_pads[best].axis[1]);   /* SDL: down + */
    s_rx = stick(s_pads[best].axis[2]);
    s_ry = -stick(s_pads[best].axis[3]);
    s_lt = stick(s_pads[best].axis[4]);
    s_rt = stick(s_pads[best].axis[5]);
}

static void wheel_tick(void)
{
    uint32_t f = pad_feed(&s_wheelIgnore, s_down), rose = f & ~s_wheelPrev;
    int n = emotes_quick_count(), k = pad_wheel_pick(s_lx, s_ly, n, PAD_WHEEL_DEAD);
    s_wheelPrev = f;
    if (k >= 0) s_wheelSel = k;   /* the stick back in the middle keeps the pick */
    if (rose & ((1u << PB_RIGHT) | (1u << PB_DOWN))) s_wheelSel = pad_wheel_step(s_wheelSel, 1, n);
    if (rose & ((1u << PB_LEFT) | (1u << PB_UP))) s_wheelSel = pad_wheel_step(s_wheelSel, -1, n);
    if (rose & (1u << PB_A)) {
        if (s_wheelSel >= 0) emotes_play(emotes_quick_icon(s_wheelSel));
        s_wheel = 0;
    } else if (rose & (1u << PB_B)) s_wheel = 0;
}

/* Every frame from the input tick (after the frame's controller reads). menuOk: the combo may open the
 * panel (as F9 may there); emoteOk: the wheel may open (where Ctrl+1..9 work, emotes.c). */
extern "C" void pad_tick(int menuOk, int emoteOk)
{
    uint32_t combos[2] = { 0, 0 };
    int panel, fired, hold = 0, swallowed = 0, hidden;
    if (!s_origButton) return;
    s_frame++;
    s_tickMs = GetTickCount();
    gather();
    panel = overlay_is_open();
    if (!s_connected) {   /* nothing to read: nothing held back */
        memset(&s_chord, 0, sizeof s_chord);
        s_stuck = 0;
        s_wheel = 0;
        s_wasHidden = 0;
        s_wasPanel = panel;
        s_panelFeed = 0;
        s_block = 0;
        s_blockAxes = 0;
        InterlockedExchange(&s_inject, 0);
        return;
    }
    if (!s_told) {
        s_told = 1;
        mp_log("pad: a controller is in use");
        if (s_menuCombo && s_emoteCombo) hud_toastf("Controller: %s opens the multiplayer menu, %s the emote wheel", s_menuLabel, s_emoteLabel);
        else if (s_menuCombo) hud_toastf("Controller: %s opens the multiplayer menu", s_menuLabel);
    }

    /* the panel: buttons held when it opened count once let go; Start closes it */
    if (panel && !s_wasPanel) { s_panelIgnore = s_down; s_panelPrev = 0; }
    s_wasPanel = panel;
    s_panelFeed = panel ? pad_feed(&s_panelIgnore, s_down) : 0;
    if (panel) {
        uint32_t rose = s_panelFeed & ~s_panelPrev;
        s_panelPrev = s_panelFeed;
        if (rose & (1u << PB_START)) overlay_toggle();
    }
    if (s_wheel && (overlay_wants_input() || !mp_world_ready())) s_wheel = 0;   /* F9, T or a load: the wheel goes */
    else if (s_wheel) wheel_tick();

    s_stuck &= s_down;
    if (game_in_front() && !overlay_wants_input() && !s_wheel) {
        if (menuOk) combos[0] = s_menuCombo;
        if (emoteOk && mp_world_ready()) combos[1] = s_emoteCombo;
    }
    fired = pad_chord_step(&s_chord, s_down, combos, 2, &hold, &swallowed);
    if (fired == 0) overlay_toggle();
    if (fired == 1) { s_wheel = 1; s_wheelSel = -1; s_wheelIgnore = s_down; s_wheelPrev = 0; }

    /* what the game reads until the next tick */
    hidden = overlay_wants_input() || s_wheel;
    if (hidden) pad_chord_hidden(&s_chord);
    else if (s_wasHidden) s_stuck = s_down;   /* just closed: a button still down is no press */
    s_wasHidden = hidden;
    if (s_chord.tap) InterlockedOr(&s_inject, (LONG)s_chord.tap);
    s_block = hidden ? PB_ALL : s_stuck | pad_chord_block(&s_chord, combos, 2);
    s_blockAxes = hidden;
}

extern "C" int pad_connected(void) { return s_origButton && s_connected; }
extern "C" int pad_wants_frame(void) { return s_wheel; }

/* ImGui's gamepad keys (the Win32 backend's XInput reading is compiled out: build.bat) */
extern "C" void pad_imgui_feed(int panelOpen)
{
    ImGuiIO &io = ImGui::GetIO();
    int on = panelOpen && pad_connected();
    uint32_t f = on ? s_panelFeed : 0;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    if (pad_connected()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    static const struct { ImGuiKey k; int b; } map[] = {
        { ImGuiKey_GamepadStart, PB_START }, { ImGuiKey_GamepadBack, PB_BACK },
        { ImGuiKey_GamepadFaceLeft, PB_X }, { ImGuiKey_GamepadFaceRight, PB_B },
        { ImGuiKey_GamepadFaceUp, PB_Y }, { ImGuiKey_GamepadFaceDown, PB_A },
        { ImGuiKey_GamepadDpadLeft, PB_LEFT }, { ImGuiKey_GamepadDpadRight, PB_RIGHT },
        { ImGuiKey_GamepadDpadUp, PB_UP }, { ImGuiKey_GamepadDpadDown, PB_DOWN },
        { ImGuiKey_GamepadL1, PB_LB }, { ImGuiKey_GamepadR1, PB_RB },
        { ImGuiKey_GamepadL3, PB_LS }, { ImGuiKey_GamepadR3, PB_RS },
    };
    for (int i = 0; i < (int)(sizeof map / sizeof map[0]); i++) io.AddKeyEvent(map[i].k, (f & (1u << map[i].b)) != 0);
    /* sticks and triggers scaled as the Win32 backend scales XInput's (dead zone 7849 / 32767, trigger 30 / 255) */
    struct { ImGuiKey k; float v, dead; } an[] = {
        { ImGuiKey_GamepadLStickLeft, -s_lx, 0.24f }, { ImGuiKey_GamepadLStickRight, s_lx, 0.24f },
        { ImGuiKey_GamepadLStickUp, s_ly, 0.24f },    { ImGuiKey_GamepadLStickDown, -s_ly, 0.24f },
        { ImGuiKey_GamepadRStickLeft, -s_rx, 0.24f }, { ImGuiKey_GamepadRStickRight, s_rx, 0.24f },
        { ImGuiKey_GamepadRStickUp, s_ry, 0.24f },    { ImGuiKey_GamepadRStickDown, -s_ry, 0.24f },
        { ImGuiKey_GamepadL2, s_lt, 0.12f },          { ImGuiKey_GamepadR2, s_rt, 0.12f },
    };
    for (int i = 0; i < (int)(sizeof an / sizeof an[0]); i++) {
        float v = on ? (an[i].v - an[i].dead) / (1.0f - an[i].dead) : 0.0f;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        io.AddKeyAnalogEvent(an[i].k, v > 0.10f, v);
    }
}

/* ------------------------------------------------------------------ emote pictures
 * emoteicons (2026-10-23): the wheel and the F9 panel's Emotes tab show each emote as a still picture of
 * the game's own balloon icon. Where they come from: ShowActorEmote (+0xA52E0) fires action 143,
 * ActionConstructor_EmotionIcon (+0xC6920), whose switch on the icon sets the action's archive id (+4;
 * g_fileArchivePathTable +0x57AD30, 256-byte UTF-16 rows) to an rom:/effect/tex/emo_*.bntx sheet; in RF4S
 * that is the flat file emo_*.texture (BC7) in bundleMain.mbundle. One frame per icon (the first, or the
 * one that shows the whole icon: the lit bulb, all three dots, the big Z), never animated. A worker thread
 * reads them once (a loose Bundle\<folder>\<file> first, as the game's own loose-file index, else where
 * Bundle\Manifest.plist says; read only), decodes them (emoteicon_logic.h: BC7 on the CPU) into one RGBA
 * atlas, and the first frame drawn after that uploads it as one GL texture (GL 1.1 calls through the
 * game's opengl32, no extension). Anything missing: that emote keeps its text label (logged once). */
#define EI_CELL   160    /* atlas cell: a frame up to EI_FRAME_MAX square in the middle, room around it */
#define EI_FRAME_MAX 128
#define EI_COLS   4

static const struct { int icon; const char *file; int frame; int arc; } s_pics[] = {
    /* icon (op 211), file, frame, archive id (+0xC6920's switch) */
    { 6, "emo_exclamation.texture", 0, 2134 }, { 7, "emo_question.texture", 0, 2143 },
    { 1, "emo_heart.texture", 0, 2138 },       { 27, "emo_heart.texture", 0, 2138 },
    { 4, "emo_glad00.texture", 0, 2136 },      { 5, "emo_glad01.texture", 0, 2137 },
    { 9, "emo_sweat00.texture", 0, 2182 },     { 10, "emo_anger00.texture", 0, 2129 },
    { 11, "emo_shy.texture", 0, 2144 },        { 14, "emo_light.texture", 1, 2141 },
    { 15, "emo_silent_a.texture", 2, 2172 },   { 13, "emo_state_sleep05.texture", 0, 2178 },
    { 24, "emo_sleep.texture", 4, 2173 },      { 3, "emo_bad.texture", 0, 2131 },
    { 23, "emo_bad.texture", 0, 2131 },        { 2, "emo_bone.texture", 0, 2132 },
    { 12, "emo_kabu.texture", 0, 2140 },       { 25, "emo_treasure.texture", 0, 2184 },
};
#define N_PICS ((int)(sizeof s_pics / sizeof s_pics[0]))
/* icon 8 (!?) is the ! sheet plus a second action 143 with the ? sheet (the case 8 chain): drawn as both */

enum { EI_IDLE, EI_LOADING, EI_DECODED, EI_READY, EI_FAILED };
static volatile LONG s_eiState;
static uint8_t *s_eiPixels;                    /* the atlas until it is uploaded */
static int      s_eiW, s_eiH, s_eiCount, s_eiTries;
static struct { float u0, v0, u1, v1; int ok; } s_eiUv[N_PICS];
static char     s_eiWhy[256];                  /* the worker's summary, logged by the GL thread */
static unsigned s_eiTex;

static uint8_t *ei_read(const wchar_t *path, uint64_t off, uint32_t size, uint32_t *n)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz, at;
    uint8_t *d = NULL;
    DWORD got = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!size && GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (16 << 20)) size = (uint32_t)sz.QuadPart;
    at.QuadPart = (LONGLONG)off;
    if (size && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && (d = (uint8_t *)malloc(size)) != NULL
        && (!ReadFile(h, d, size, &got, NULL) || got != size)) { free(d); d = NULL; }
    CloseHandle(h);
    if (d) *n = size;
    return d;
}

/* one game file: Bundle\<folder>\<file> (the folder that sorts first), else its bytes in the .mbundle */
static uint8_t *ei_game_file(const wchar_t *bundleDir, const char *file, uint8_t **man, uint32_t *manN, uint32_t *n)
{
    wchar_t path[MAX_PATH], wf[64], best[MAX_PATH] = L"", bestDir[MAX_PATH] = L"";
    WIN32_FIND_DATAW fd;
    HANDLE h;
    char bundle[96];
    uint64_t off = 0, size = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, file, -1, wf, 64)) return NULL;
    swprintf_s(path, MAX_PATH, L"%s\\*", bundleDir);
    if ((h = FindFirstFileW(path, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            wchar_t p[MAX_PATH];
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            swprintf_s(p, MAX_PATH, L"%s\\%s\\%s", bundleDir, fd.cFileName, wf);
            if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) continue;
            if (!best[0] || wcscmp(fd.cFileName, bestDir) < 0) { wcscpy_s(best, MAX_PATH, p); wcscpy_s(bestDir, MAX_PATH, fd.cFileName); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (best[0]) return ei_read(best, 0, 0, n);
    if (!*man) {
        swprintf_s(path, MAX_PATH, L"%s\\Manifest.plist", bundleDir);
        *man = ei_read(path, 0, 0, manN);
        if (!*man) return NULL;
    }
    if (fp_manifest_find(*man, *manN, file, bundle, sizeof bundle, &off, &size) && size > 0x30 && size <= (4u << 20)) {
        wchar_t wb[96];
        if (!MultiByteToWideChar(CP_UTF8, 0, bundle, -1, wb, 96)) return NULL;
        swprintf_s(path, MAX_PATH, L"%s\\%s", bundleDir, wb);
        return ei_read(path, off, (uint32_t)size, n);
    }
    return NULL;
}

static DWORD WINAPI ei_thread(LPVOID)
{
    wchar_t dir[MAX_PATH], *slash;
    uint8_t *man = NULL, *frame = NULL;
    uint32_t manN = 0;
    int i, j, cells = 0, cellOf[N_PICS], rows, got = 0;
    char missing[160] = "";
    DWORD t0 = GetTickCount();
    DWORD k = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!k || k >= MAX_PATH || !(slash = wcsrchr(dir, L'\\'))) { strcpy_s(s_eiWhy, sizeof s_eiWhy, "no game folder"); InterlockedExchange(&s_eiState, EI_FAILED); return 0; }
    wcscpy_s(slash, MAX_PATH - (slash - dir), L"\\Bundle");
    for (i = 0; i < N_PICS; i++) {   /* one cell per file and frame */
        cellOf[i] = -1;
        for (j = 0; j < i; j++) if (!strcmp(s_pics[j].file, s_pics[i].file) && s_pics[j].frame == s_pics[i].frame) cellOf[i] = cellOf[j];
        if (cellOf[i] < 0) cellOf[i] = cells++;
    }
    rows = (cells + EI_COLS - 1) / EI_COLS;
    s_eiW = EI_COLS * EI_CELL;
    s_eiH = rows * EI_CELL;
    s_eiPixels = (uint8_t *)calloc((size_t)s_eiW * s_eiH, 4);
    frame = (uint8_t *)malloc((size_t)EI_FRAME_MAX * EI_FRAME_MAX * 4);
    for (i = 0; s_eiPixels && frame && i < N_PICS; i++) {
        uint8_t *d;
        uint32_t n = 0;
        EiFrame f;
        float x0, y0, side;
        int c = cellOf[i], cx = (c % EI_COLS) * EI_CELL, cy = (c / EI_COLS) * EI_CELL, ox, oy, y, fw, fh;
        for (j = 0; j < i; j++) if (cellOf[j] == c) break;
        if (j < i) { s_eiUv[i] = s_eiUv[j]; got += s_eiUv[i].ok; continue; }   /* the same frame again */
        d = ei_game_file(dir, s_pics[i].file, &man, &manN, &n);
        if (!d || !ei_frame(d, n, s_pics[i].frame, &f) || f.w > EI_FRAME_MAX || f.h > EI_FRAME_MAX) {
            if (strlen(missing) + strlen(s_pics[i].file) + 2 < sizeof missing) { strcat_s(missing, sizeof missing, " "); strcat_s(missing, sizeof missing, s_pics[i].file); }
            free(d);
            continue;
        }
        __try {
            ei_decode_upright(d, &f, frame);   /* upright: f.h wide, f.w tall */
        } __except (EXCEPTION_EXECUTE_HANDLER) { free(d); continue; }
        free(d);
        fw = (int)f.h;
        fh = (int)f.w;
        if (!ei_content_square(frame, fw, fh, &x0, &y0, &side)) continue;
        ei_bleed(frame, fw, fh, 2);
        ox = (EI_CELL - fw) / 2;   /* the frame in the middle of its cell */
        oy = (EI_CELL - fh) / 2;
        for (y = 0; y < fh; y++) memcpy(s_eiPixels + 4 * ((size_t)(cy + oy + y) * s_eiW + cx + ox), frame + 4 * (size_t)y * fw, 4 * (size_t)fw);
        x0 += (float)ox;
        y0 += (float)oy;
        if (side > EI_CELL - 2.0f) side = EI_CELL - 2.0f;   /* the square stays inside its cell */
        if (x0 < 1.0f) x0 = 1.0f;
        if (y0 < 1.0f) y0 = 1.0f;
        if (x0 + side > EI_CELL - 1.0f) x0 = EI_CELL - 1.0f - side;
        if (y0 + side > EI_CELL - 1.0f) y0 = EI_CELL - 1.0f - side;
        s_eiUv[i].u0 = (cx + x0) / s_eiW;
        s_eiUv[i].v0 = (cy + y0) / s_eiH;
        s_eiUv[i].u1 = (cx + x0 + side) / s_eiW;
        s_eiUv[i].v1 = (cy + y0 + side) / s_eiH;
        s_eiUv[i].ok = 1;
        got++;
    }
    free(frame);
    free(man);
    s_eiCount = got;
    sprintf_s(s_eiWhy, sizeof s_eiWhy, "%d of %d emote pictures in %lu ms%s%s", got, N_PICS, GetTickCount() - t0,
              missing[0] ? "; not loaded (text label instead):" : "", missing);
    InterlockedExchange(&s_eiState, got && s_eiPixels ? EI_DECODED : EI_FAILED);
    return 0;
}

static void ei_start(void)
{
    HANDLE t;
    if (InterlockedCompareExchange(&s_eiState, EI_LOADING, EI_IDLE) != EI_IDLE) return;
    t = CreateThread(NULL, 0, ei_thread, NULL, 0, NULL);
    if (!t) { strcpy_s(s_eiWhy, sizeof s_eiWhy, "no worker thread"); InterlockedExchange(&s_eiState, EI_FAILED); return; }
    SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
    CloseHandle(t);
}

/* GL thread (the swap hook's ImGui frame): uploads the atlas once it is decoded; 1 = pictures can be drawn */
static int ei_ready(void)
{
    typedef void (WINAPI *GenFn)(int, unsigned *);
    typedef void (WINAPI *BindFn)(unsigned, unsigned);
    typedef void (WINAPI *ParamFn)(unsigned, unsigned, int);
    typedef void (WINAPI *ImageFn)(unsigned, int, int, int, int, int, unsigned, unsigned, const void *);
    typedef void (WINAPI *GetIntFn)(unsigned, int *);
    typedef void (WINAPI *StoreFn)(unsigned, int);
    typedef unsigned (WINAPI *ErrFn)(void);
    typedef void (WINAPI *DelFn)(int, const unsigned *);
    static const unsigned store[4] = { 0x0CF5, 0x0CF2, 0x0CF3, 0x0CF4 };   /* UNPACK_ALIGNMENT, _ROW_LENGTH, _SKIP_ROWS, _SKIP_PIXELS */
    HMODULE gl;
    GenFn gen; BindFn bind; ParamFn param; ImageFn image; GetIntFn getInt; StoreFn pstore; ErrFn err; DelFn del;
    int old = 0, pbo = 0, saved[4], i;
    LONG st = s_eiState;
    if (st == EI_READY) return 1;
    if (st == EI_IDLE) ei_start();
    if (st != EI_DECODED) {
        if (st == EI_FAILED && s_eiWhy[0]) { mp_log("emote pictures: %s", s_eiWhy); s_eiWhy[0] = 0; }
        return 0;
    }
    gl = GetModuleHandleA("opengl32.dll");   /* the game's; this DLL does not link it */
    gen = gl ? (GenFn)GetProcAddress(gl, "glGenTextures") : NULL;
    bind = gl ? (BindFn)GetProcAddress(gl, "glBindTexture") : NULL;
    param = gl ? (ParamFn)GetProcAddress(gl, "glTexParameteri") : NULL;
    image = gl ? (ImageFn)GetProcAddress(gl, "glTexImage2D") : NULL;
    getInt = gl ? (GetIntFn)GetProcAddress(gl, "glGetIntegerv") : NULL;
    pstore = gl ? (StoreFn)GetProcAddress(gl, "glPixelStorei") : NULL;
    err = gl ? (ErrFn)GetProcAddress(gl, "glGetError") : NULL;
    del = gl ? (DelFn)GetProcAddress(gl, "glDeleteTextures") : NULL;
    if (!gen || !bind || !param || !image || !getInt || !pstore || !err || !del) {
        mp_log("emote pictures: opengl32 functions not found; text labels");
        InterlockedExchange(&s_eiState, EI_FAILED);
        return 0;
    }
    getInt(0x88EF, &pbo);   /* GL_PIXEL_UNPACK_BUFFER_BINDING: the pixels would be read from that buffer */
    if (pbo) {
        if (++s_eiTries > 600) { mp_log("emote pictures: a pixel unpack buffer stays bound; text labels"); InterlockedExchange(&s_eiState, EI_FAILED); }
        return 0;
    }
    for (i = 0; i < 16 && err(); i++) {}   /* earlier errors are not ours */
    getInt(0x8069, &old);   /* GL_TEXTURE_BINDING_2D */
    for (i = 0; i < 4; i++) { getInt(store[i], &saved[i]); pstore(store[i], i ? 0 : 4); }
    gen(1, &s_eiTex);
    bind(0x0DE1, s_eiTex);
    param(0x0DE1, 0x2801, 0x2601);   /* MIN_FILTER LINEAR (no mipmaps) */
    param(0x0DE1, 0x2800, 0x2601);   /* MAG_FILTER LINEAR */
    param(0x0DE1, 0x2802, 0x812F);   /* WRAP_S CLAMP_TO_EDGE */
    param(0x0DE1, 0x2803, 0x812F);
    image(0x0DE1, 0, 0x8058, s_eiW, s_eiH, 0, 0x1908, 0x1401, s_eiPixels);   /* RGBA8 <- RGBA, UNSIGNED_BYTE */
    i = (int)err();
    bind(0x0DE1, (unsigned)old);
    for (int k = 0; k < 4; k++) pstore(store[k], saved[k]);
    free(s_eiPixels);
    s_eiPixels = NULL;
    if (i || !s_eiTex) {
        mp_log("emote pictures: texture upload failed (GL error 0x%X); text labels", i);
        if (s_eiTex) del(1, &s_eiTex);
        s_eiTex = 0;
        InterlockedExchange(&s_eiState, EI_FAILED);
        return 0;
    }
    mp_log("emote pictures: %s; atlas %dx%d", s_eiWhy, s_eiW, s_eiH);
    InterlockedExchange(&s_eiState, EI_READY);
    return 1;
}

static int ei_index(int icon)
{
    for (int i = 0; i < N_PICS; i++) if (s_pics[i].icon == icon) return s_eiUv[i].ok ? i : -1;
    return -1;
}

static int ei_has(int icon)
{
    if (!ei_ready()) return 0;
    return icon == 8 ? ei_index(6) >= 0 && ei_index(7) >= 0 : ei_index(icon) >= 0;
}

/* the icon's picture, a square of `side` centred on c; 0 = none (draw text instead) */
static int ei_draw(ImDrawList *dl, int icon, ImVec2 c, float side)
{
    int k;
    if (!ei_has(icon)) return 0;
    if (icon == 8) {   /* !? : the two side by side */
        ei_draw(dl, 6, ImVec2(c.x - side * 0.22f, c.y), side * 0.75f);
        return ei_draw(dl, 7, ImVec2(c.x + side * 0.22f, c.y), side * 0.75f);
    }
    k = ei_index(icon);
    dl->AddImage((ImTextureID)(uintptr_t)s_eiTex, ImVec2(c.x - side * 0.5f, c.y - side * 0.5f), ImVec2(c.x + side * 0.5f, c.y + side * 0.5f),
                 ImVec2(s_eiUv[k].u0, s_eiUv[k].v0), ImVec2(s_eiUv[k].u1, s_eiUv[k].v1));
    return 1;
}

/* the F9 panel's Emotes tab: a button w wide with the picture over its name; the plain text button
 * when there is no picture */
extern "C" int pad_emote_button(int icon, const char *label, float w)
{
    float fs = ImGui::GetFontSize(), img = fs * 1.9f;
    ImVec2 a, b, ts;
    ImDrawList *dl;
    bool hit;
    if (!ei_has(icon)) return ImGui::Button(label, ImVec2(w, 0));
    ImGui::PushID(label);
    hit = ImGui::Button("##emote", ImVec2(w, img + fs + ImGui::GetStyle().FramePadding.y * 2));
    ImGui::PopID();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", label);
    a = ImGui::GetItemRectMin();
    b = ImGui::GetItemRectMax();
    dl = ImGui::GetWindowDrawList();
    ei_draw(dl, icon, ImVec2((a.x + b.x) * 0.5f, a.y + ImGui::GetStyle().FramePadding.y + img * 0.5f), img);
    ts = ImGui::CalcTextSize(label);
    dl->PushClipRect(a, b, true);
    dl->AddText(ImVec2((a.x + b.x - ts.x) * 0.5f > a.x + 2 ? (a.x + b.x - ts.x) * 0.5f : a.x + 2, b.y - ImGui::GetStyle().FramePadding.y - fs),
                ImGui::GetColorU32(ImGuiCol_Text), label);
    dl->PopClipRect();
    return hit;
}

/* The emote wheel: the nine Ctrl+1..9 emotes around the middle of the screen, slot 0 at the top; each
 * one's picture (still), the picked one on a gold disc with its name in the middle; text without pictures */
extern "C" void pad_draw(void)
{
    ImGuiIO &io = ImGui::GetIO();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    float fs = ImGui::GetFontSize(), r = fs * 6.5f, cx = io.DisplaySize.x * 0.5f, cy = io.DisplaySize.y * 0.5f;
    int n = emotes_quick_count(), i;
    const char *hint = "A: show   B: cancel";
    ImVec2 hs;
    if (!s_wheel || n <= 0) return;
    dl->AddCircleFilled(ImVec2(cx, cy), r * 1.35f, IM_COL32(20, 20, 28, 190), 64);
    dl->AddCircle(ImVec2(cx, cy), r * 1.35f, IM_COL32(255, 255, 255, 90), 64, 2.0f);
    for (i = 0; i < n; i++) {
        float a = 6.2831853f * (float)i / (float)n;
        ImVec2 p(cx + sinf(a) * r, cy - cosf(a) * r);
        const char *name = emotes_icon_name(emotes_quick_icon(i));
        ImVec2 ts = ImGui::CalcTextSize(name);
        int sel = i == s_wheelSel;
        dl->AddCircleFilled(p, fs * 1.55f, sel ? IM_COL32(240, 190, 60, 235) : IM_COL32(60, 60, 75, 220), 32);
        if (!ei_draw(dl, emotes_quick_icon(i), p, fs * 2.4f))
            dl->AddText(ImVec2(p.x - ts.x * 0.5f, p.y - ts.y * 0.5f), sel ? IM_COL32(20, 20, 20, 255) : IM_COL32(255, 255, 255, 255), name);
    }
    if (s_wheelSel >= 0 && ei_has(emotes_quick_icon(s_wheelSel))) {   /* the picked one's name in the middle */
        const char *name = emotes_icon_name(emotes_quick_icon(s_wheelSel));
        ImVec2 ts = ImGui::CalcTextSize(name);
        dl->AddText(ImVec2(cx - ts.x * 0.5f, cy + fs * 0.6f), IM_COL32(255, 255, 255, 235), name);
    }
    if (s_wheelSel >= 0) {
        float a = 6.2831853f * (float)s_wheelSel / (float)n;
        dl->AddLine(ImVec2(cx, cy), ImVec2(cx + sinf(a) * r * 0.6f, cy - cosf(a) * r * 0.6f), IM_COL32(240, 190, 60, 200), 3.0f);
    }
    hs = ImGui::CalcTextSize(hint);
    dl->AddText(ImVec2(cx - hs.x * 0.5f, cy + r * 1.35f + fs * 0.4f), IM_COL32(255, 255, 255, 230), hint);
}

/* the panel's controller lines, only while a controller is in use */
extern "C" void pad_panel_hint(void)
{
    if (!pad_connected()) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34);
    if (s_menuCombo)
        ImGui::TextDisabled("Controller: Start or %s closes this. D-pad or left stick moves, A selects, B goes back.", s_menuLabel);
    else
        ImGui::TextDisabled("Controller: Start closes this. D-pad or left stick moves, A selects, B goes back.");
    if (s_emoteCombo) ImGui::TextDisabled("%s in the game: the emote wheel (stick or D-pad picks, A shows, B cancels).", s_emoteLabel);
    ImGui::PopTextWrapPos();
}
