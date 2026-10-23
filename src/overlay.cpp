/* overlay.cpp - the in-game options panel (Dear ImGui, third_party/imgui).
 *
 * RF4S renders through SDL2 with a core-profile OpenGL context (Muteki_main sets
 * SDL_GL_CONTEXT_PROFILE_MASK = core for GL 3+) and presents with SDL_GL_SwapWindow, which it
 * imports from SDL2.dll. The overlay hooks that import: just before the swap it draws the panel
 * with the OpenGL3 backend (which saves and restores all GL state it touches). Input: the game
 * window's WNDPROC is subclassed to feed ImGui (Win32 backend); while the panel is open, the
 * game's keyboard and mouse events are dropped in a hooked SDL_PollEvent and mp.c clears the pad
 * block, so the player does not move while you click. F9 opens and closes it (mp.c).
 * When the panel is closed, the hook draws only the HUD (hud.cpp: name tags, player list, toasts,
 * the chat log), and only when hud_wants_frame() says there is something to show; otherwise it just
 * calls the original.
 * While the panel is open the HUD's status line, player list, chat and messages can be dragged with the
 * mouse (hud.cpp layout mode; the "UI" tab resets them).
 * Chat (chat.c): T in the field (or waiting in bed / the festival lobby) opens a one-line chat box. The T key-down is swallowed in the
 * SDL_PollEvent hook (the game never sees it); while the box is open the keyboard events go to ImGui
 * only and mp.c clears the pad block, as for the panel. Enter sends, Escape cancels; the box then
 * keeps the keyboard until Enter, Escape and T are released, so the game does not see their key-up
 * (or a held key) as a press.
 * Bug report (bugreport.c, DESIGN.md section 16b): the swap hook first calls bugreport_frame(), which
 * reads Ctrl+F12 and, for a report, the game's back buffer before anything of the overlay is drawn;
 * the panel's "Bug report" tab has a note box and the button.
 * Controller (pad.cpp, DESIGN.md section 14 "Controller"): a combo opens the panel, pad_imgui_feed gives
 * ImGui the game's controller for navigation, pad_draw draws the emote wheel.
 * Session stats (stats.c, DESIGN.md section 15): the Session tab's button opens a table window beside the
 * panel; with show_session_stats on, it pops up alone when a session ends (draw_stats_window). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"

extern "C" {
#include "options.h"
#include "hpscale.h"   /* hpscale: HPS_PCT_MAX */
#include "lvlscale.h"   /* lvlscale: LVS_PCT_MAX */
#include "bossaggro.h" /* bossaggro: BA_SECS_MIN / BA_SECS_MAX */
#include "emotes.h"
#include "chat.h"
#include "overlay.h"
#include "hud.h"
#include "charmodel.h"
#include "fault.h"
#include "bugreport.h"
#include "pad.h"
#include "stats.h"
#include "noescape_logic.h"
void mp_log(const char *fmt, ...);
void *mp_hook_import(const char *dll, const char *func, void *dest);
void mp_on_quit(void);                         /* the game is closing: leave the session now */
int  mp_status(char *buf, int n);                 /* session summary for the panel */
int  events_chain_line(char *buf, int n);         /* events.c: the running town event's owner (2 = this player) */
void events_chain_release(void);                  /* events.c: this player gives its town event up */
int  events_busy_text(char *buf, int n);          /* events.c: "Player N is in an event" / a scene waiting here */
int  mp_player_row(int i, char *buf, int n);      /* 0 = no such player */
int  mp_join_line(char *buf, int n);              /* host: join address */
int  mp_forward_line(char *buf, int n);           /* host: port forwarding result */
int  mp_hint_line(char *buf, int n);              /* host: what to forward by hand */
int  mp_quickjoin_line(char *buf, int n);         /* guest at the title: what Story Mode does */
int  mp_scripts_line(char *buf, int n);           /* guest: whose scripts are running */
int  mp_files_line(char *buf, int n);             /* guest: whose shared files are in use */
int  apsession_status(char *buf, int n);          /* the Archipelago session's patches (apsession.c) */
void natpanel_draw(void);                         /* join code, reply code, link kinds (natpanel.cpp) */
void netstats_draw(void);                         /* netsave: per-peer connection quality (netsave_panel.cpp) */
void savenag_line_draw(void);                     /* netsave: host: "Last saved: ..." (netsave_panel.cpp) */
void savenag_draw(void);                          /* netsave: host: the save reminder setting (netsave_panel.cpp) */
int  mp_reconnect_available(void);                /* 1 guest of a host's world: Reconnect; 2 the boot join failed: Join */
int  mp_resync_available(void);                   /* guest synced in the world: the Resync button */
void mp_reconnect_now(void);
void mp_resync_now(void);
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

typedef void (*SwapFn)(void *window);
typedef int  (*PollFn)(void *event);
static SwapFn  s_origSwap;
static PollFn  s_origPoll;
static WNDPROC s_origWndProc;
static HWND    s_hwnd;
static int     s_ready, s_failed;
static volatile LONG s_open;
static volatile LONG s_chat;              /* 0 closed, 1 typing, 2 closed but Enter / Escape / T still down */
static char    s_chatBuf[CHAT_TEXT_BYTES];
static int     s_chatFocus;               /* frames to (re)focus the chat box's text field */
static int     s_chatUp;                  /* frames with the closing keys up (s_chat 2) */
static int     s_hadInput;                /* the last swap had the panel or the chat box open */

static LRESULT CALLBACK overlay_wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE) mp_on_quit();   /* the game thread pumps this window: leave the session now */
    if (s_ready && (s_open || s_chat) && ImGui_ImplWin32_WndProcHandler(h, m, wp, lp)) return 1;
    return CallWindowProcW(s_origWndProc, h, m, wp, lp);
}

/* GL_MAJOR_VERSION / GL_MINOR_VERSION through opengl32's GL 1.1 export */
static const char *glsl_version(void)
{
    typedef void (WINAPI *GetIntFn)(unsigned, int *);
    HMODULE gl = GetModuleHandleA("opengl32.dll");
    GetIntFn getInt = gl ? (GetIntFn)GetProcAddress(gl, "glGetIntegerv") : NULL;
    int major = 0, minor = 0;
    if (getInt) { getInt(0x821B, &major); getInt(0x821C, &minor); }
    mp_log("overlay: OpenGL %d.%d", major, minor);
    return (major > 3 || (major == 3 && minor >= 2)) ? "#version 150" : "#version 130";
}

/* ------------------------------------------------------------------ fonts
 * The atlas holds Segoe UI's Latin, Greek and Cyrillic, plus only the other characters that some
 * drawn text actually used (overlay_note_text): those are merged in from the Windows fonts that cover
 * their script (Meiryo / MS Gothic for kana and kanji, Microsoft YaHei / JhengHei for the remaining
 * hanzi, Malgun Gothic for Hangul, Leelawadee UI for Thai, Nirmala UI for Indic scripts, Segoe UI and
 * Segoe UI Symbol for the rest). A new character marks the atlas dirty; it is rebuilt before the next
 * frame. The font files and the CPU copy of the texture are freed after each build, so the cost is the
 * glyphs in use (a 48 px CJK glyph is about 2.5 KB of texture). */
static volatile LONG s_want[0x10000 / 32];   /* characters some text needs */
static uint32_t      s_have[0x10000 / 32];   /* characters the current atlas was built with (or tried) */
static volatile LONG s_fontDirty;
static float         s_fontPx = 20.0f;
static int           s_fontScaled;           /* no TTF at all: the built-in font scaled */
static int           s_fontFreePending;      /* the first build: free the CPU data after the first frame uploaded it */

static int utf8_next(const unsigned char **ps)
{
    const unsigned char *s = *ps;
    int c = s[0], n, i;
    if (c < 0x80) { *ps = s + 1; return c; }
    n = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (n < 0) { *ps = s + 1; return -1; }
    c &= 0x3F >> n;
    for (i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *ps = s + i; return -1; }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *ps = s + n + 1;
    return c;
}

extern "C" void overlay_note_text(const char *utf8)
{
    const unsigned char *s = (const unsigned char *)utf8;
    if (!s) return;
    while (*s) {
        int c = utf8_next(&s);
        if (c < 0x80 || c > 0xFFFF) continue;                    /* ASCII is always there; ImWchar is 16 bits */
        if (s_have[c >> 5] & (1u << (c & 31))) continue;
        if (!(s_want[c >> 5] & (1 << (c & 31)))) {
            InterlockedOr(&s_want[c >> 5], (LONG)(1u << (c & 31)));
            InterlockedExchange(&s_fontDirty, 1);
        }
    }
}

static int font_path(char *out, int n, const char *file)
{
    GetWindowsDirectoryA(out, n);
    strcat_s(out, n, "\\Fonts\\");
    strcat_s(out, n, file);
    return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
}

static int in_ranges(int c, const ImWchar *r)
{
    for (; r[0]; r += 2) if (c >= r[0] && c <= r[1]) return 1;
    return 0;
}

/* upload = the GL objects exist (a rebuild between frames); the first build is uploaded by the
 * backend's first NewFrame (ImGui_ImplOpenGL3_CreateDeviceObjects) and freed after that frame */
/* Free the font files after the atlas is built. ImFontAtlas::ClearInputData also drops the custom
 * rects (the mouse-cursor and line shapes, which stay valid in the uploaded texture), and the panel's
 * own cursor then asserts in ImFontAtlasGetMouseCursorTexData: keep them across the call. */
static void free_font_inputs(void)
{
    ImFontAtlas *a = ImGui::GetIO().Fonts;
    ImVector<ImFontAtlasCustomRect> rects = a->CustomRects;
    int cursors = a->PackIdMouseCursors, lines = a->PackIdLines;
    a->ClearInputData();
    a->CustomRects = rects;
    a->PackIdMouseCursors = cursors;
    a->PackIdLines = lines;
    a->ClearTexData();
}

static void build_fonts(int upload)
{
    static const ImWchar baseExtra[] = { 0x0100, 0x024F, 0x0370, 0x03FF, 0x2000, 0x206F, 0x20A0, 0x20CF, 0x2100, 0x214F, 0x2190, 0x21FF, 0 };
    static const ImWchar cjk[]    = { 0x3000, 0x30FF, 0x31F0, 0x31FF, 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xF900, 0xFAFF, 0xFF00, 0xFFEF, 0 };
    static const ImWchar hanzi[]  = { 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xF900, 0xFAFF, 0 };
    static const ImWchar hangul[] = { 0x1100, 0x11FF, 0x3130, 0x318F, 0xA960, 0xA97F, 0xAC00, 0xD7FF, 0 };
    static const ImWchar thai[]   = { 0x0E00, 0x0EFF, 0x1780, 0x17FF, 0 };
    static const ImWchar indic[]  = { 0x0900, 0x0DFF, 0 };
    static const struct { const char *file, *alt; const ImWchar *when; } merge[] = {
        { "segoeui.ttf",  NULL,           NULL   },   /* NULL = any extra character (Arabic, Hebrew, Armenian, ...) */
        { "meiryo.ttc",   "msgothic.ttc", cjk    },
        { "msyh.ttc",     "simsun.ttc",   hanzi  },
        { "msjh.ttc",     "mingliub.ttc", hanzi  },
        { "malgun.ttf",   "gulim.ttc",    hangul },
        { "LeelawUI.ttf", "leelawad.ttf", thai   },
        { "Nirmala.ttf",  "mangal.ttf",   indic  },
        { "seguisym.ttf", NULL,           NULL   },
    };
    static ImVector<ImWchar> baseRanges, extraRanges;
    ImGuiIO &io = ImGui::GetIO();
    ImFontGlyphRangesBuilder bb, eb;
    char path[MAX_PATH];
    uint32_t want[0x10000 / 32];
    int c, i, nExtra = 0, nFonts = 0;
    ImFont *font;

    for (i = 0; i < 0x10000 / 32; i++) want[i] = (uint32_t)s_want[i];
    InterlockedExchange(&s_fontDirty, 0);
    bb.AddRanges(io.Fonts->GetGlyphRangesDefault());
    bb.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
    bb.AddRanges(baseExtra);
    baseRanges.clear(); bb.BuildRanges(&baseRanges);
    for (c = 0x80; c < 0x10000; c++)
        if ((want[c >> 5] & (1u << (c & 31))) && !in_ranges(c, baseRanges.Data)) { eb.AddChar((ImWchar)c); nExtra++; }
    extraRanges.clear(); eb.BuildRanges(&extraRanges);

    io.Fonts->Clear();
    s_fontScaled = 0;
    font = font_path(path, sizeof path, "segoeui.ttf") ? io.Fonts->AddFontFromFileTTF(path, s_fontPx, NULL, baseRanges.Data) : NULL;
    if (!font) {
        io.Fonts->AddFontDefault();
        s_fontScaled = 1;
    } else if (nExtra) {
        for (i = 0; i < (int)(sizeof merge / sizeof merge[0]); i++) {
            int use = !merge[i].when, k;
            ImFontConfig cfg;
            for (k = 0; !use && k < extraRanges.Size - 1 && extraRanges[k]; k += 2) {
                int a = extraRanges[k], b = extraRanges[k + 1];
                for (c = a; c <= b && !use; c++) use = in_ranges(c, merge[i].when);
            }
            if (!use) continue;
            if (!font_path(path, sizeof path, merge[i].file) && !(merge[i].alt && font_path(path, sizeof path, merge[i].alt))) continue;
            cfg.MergeMode = true;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            cfg.PixelSnapH = true;
            if (io.Fonts->AddFontFromFileTTF(path, s_fontPx, &cfg, extraRanges.Data)) nFonts++;   /* earlier sources win */
        }
    }
    io.FontGlobalScale = s_fontScaled ? s_fontPx / 13.0f : 1.0f;
    io.Fonts->Build();
    if (upload) {
        ImGui_ImplOpenGL3_DestroyFontsTexture();
        ImGui_ImplOpenGL3_CreateFontsTexture();
        free_font_inputs();   /* the font files and the CPU copy: the GL texture has it */
    } else s_fontFreePending = 2;   /* counted down by swap_hook: freed one frame after the upload */
    for (i = 0; i < 0x10000 / 32; i++) s_have[i] |= want[i];   /* tried: never rebuilt for a glyph no font has */
    for (i = 0; i + 1 < baseRanges.Size && baseRanges[i]; i += 2)   /* the base ranges never trigger a rebuild */
        for (c = baseRanges[i]; c <= baseRanges[i + 1]; c++) s_have[c >> 5] |= 1u << (c & 31);
    mp_log("overlay: font atlas %d px, %d extra characters from %d more fonts", (int)s_fontPx, nExtra, nFonts);
}

/* The UI size: 20 px at 720 lines (more on a taller window), times this PC's menu size. It is
 * re-read every frame, so a window that grows after the overlay started (fullscreen, a resize) or a
 * new menu size takes effect on the next frame. */
static float target_px(void)
{
    RECT rc;
    float h = GetClientRect(s_hwnd, &rc) ? (float)rc.bottom : 720.0f;
    return floorf(20.0f * (h > 720.0f ? h / 720.0f : 1.0f) * options_ui(UI_MENU_SIZE) / 100.0f + 0.5f);
}

static void apply_style(float px)
{
    ImGuiStyle &st = ImGui::GetStyle();
    st = ImGuiStyle();
    ImGui::StyleColorsDark();
    st.ScaleAllSizes(px / 20.0f);
    st.WindowRounding = 8.0f * px / 20.0f;
    s_fontPx = px;
}

static int init_once(void)
{
    typedef HDC (WINAPI *CurDcFn)(void);
    HMODULE gl = GetModuleHandleA("opengl32.dll");   /* the game's; this DLL does not link it */
    CurDcFn curDc = gl ? (CurDcFn)GetProcAddress(gl, "wglGetCurrentDC") : NULL;
    HDC dc;
    if (s_ready || s_failed) return s_ready;
    dc = curDc ? curDc() : NULL;
    s_hwnd = dc ? WindowFromDC(dc) : NULL;
    if (!s_hwnd) { s_failed = 1; mp_log("overlay: no GL window; panel disabled"); return 0; }
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;                 /* nothing written next to the game */
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    apply_style(target_px());
    if (!ImGui_ImplWin32_InitForOpenGL(s_hwnd) || !ImGui_ImplOpenGL3_Init(glsl_version())) {
        s_failed = 1;
        mp_log("overlay: ImGui backend init failed; panel disabled");
        return 0;
    }
    build_fonts(0);
    s_origWndProc = (WNDPROC)SetWindowLongPtrW(s_hwnd, GWLP_WNDPROC, (LONG_PTR)overlay_wndproc);
    s_ready = 1;
    mp_log("overlay: ready");
    return 1;
}

/* case-insensitive substring */
static int name_matches(const char *name, const char *filter)
{
    size_t n = strlen(filter), i;
    if (!n) return 1;
    for (; *name; name++) {
        for (i = 0; i < n && name[i]; i++)
            if (tolower((unsigned char)name[i]) != tolower((unsigned char)filter[i])) break;
        if (i == n) return 1;
    }
    return 0;
}

/* "Character" (charmodel.c, DESIGN.md section 6 "Frey or Lest"): Lest or Frey. A guest plays its own in the
 * host's world (switched now when it is there, else when it joins); the host keeps its save's. */
static void draw_gender_combo(int guest)
{
    static const char *const names[3] = { "As saved (new: the host's)", "Lest", "Frey" };
    int now = charmodel_gender_now(), pref = charmodel_gender_pref(), live = charmodel_gender_live(), i;
    if (!guest) {
        if (now < 0) return;
        ImGui::TextDisabled("Character: %s (your save's)", now ? "Frey" : "Lest");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Each guest picks Lest or Frey for itself here.\nTo look like the other one, pick it under Model.");
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (ImGui::BeginCombo("Character", live && now >= 0 ? names[1 + now] : pref >= 0 ? names[1 + pref] : "Your character's own")) {
        for (i = 0; i < 2; i++) {   /* no "as saved" entry: until one is picked, the character keeps its own */
            bool sel = live && now >= 0 ? i == now : i == pref;
            if (ImGui::Selectable(names[1 + i], sel)) charmodel_set_gender(i);
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(live ? "Your main character in the host's world: body, voice, portrait and the lines that\n"
                                 "name you. Changes after the current scene. The host's save keeps its own."
                               : "Your main character in the host's world, set when you join.\n"
                                 "Until you pick one, your character keeps its own (a new one starts as the host's).");
}

/* "Model" (charmodel.c): the model this PC's player wears; the others see it too */
static void draw_character_combo(void)
{
    static char filter[32];
    int n = charmodel_count(), cur = charmodel_get(), i, lastKind = -1;
    if (n <= 0) { ImGui::TextDisabled("Model: available once a save is loaded"); return; }
    {   /* names come from the game's text (any language): their glyphs, once per list */
        static int noted;
        if (noted != n) { for (i = 0; i < n; i++) overlay_note_text(charmodel_name(i)); noted = n; }
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (ImGui::BeginCombo("Model", charmodel_name_of(cur), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::IsWindowAppearing()) { filter[0] = 0; ImGui::SetKeyboardFocusHere(); }
        ImGui::InputTextWithHint("##charfilter", "search", filter, sizeof filter);
        for (i = 0; i < n; i++) {
            int id = charmodel_id(i), kind = charmodel_kind(i);
            bool sel = id == cur;
            const char *name = charmodel_name(i);
            if (i && (!name_matches(name, filter) || (charmodel_hidden(i) && !sel))) continue;
            if (kind != lastKind && kind) {
                ImGui::SeparatorText(kind == 1 ? "People" : "Monsters (own moves)");
                lastKind = kind;
            }
            ImGui::PushID(i);
            if (ImGui::Selectable(name, sel)) charmodel_set(id);
            if (sel) ImGui::SetItemDefaultFocus();
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Only how you look: your moves, reach and hits stay your own.\nThe other players see it too.");
}

/* bossaggro: the interval of "Bosses switch their target between the players" (OPT_BOSS_THREAT), under its
 * checkbox while it is on; the host sets it (applied when the slider is let go), a guest sees it */
static void draw_boss_threat(int guest)
{
    static int edit, editing;
    if (!options_get(OPT_BOSS_THREAT)) return;
    if (!editing) edit = options_value(OPTV_BOSS_THREAT_SECS);
    ImGui::Indent();
    ImGui::BeginDisabled(guest != 0);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    ImGui::SliderInt(options_value_label(OPTV_BOSS_THREAT_SECS), &edit, BA_SECS_MIN, BA_SECS_MAX, "about %d s", ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemActivated()) editing = 1;
    if (ImGui::IsItemDeactivated()) { options_set_value(OPTV_BOSS_THREAT_SECS, edit); editing = 0; }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("How often a boss may pick a new target among the players and companions in the fight.\n"
                          "Players who hit it a lot and players close to it are picked more often; a fainted player never.");
    ImGui::Unindent();
}

/* "UI" tab: this PC's menu and HUD sizes. A size is applied when the slider is let go (the menu
 * size rebuilds the font), and kept in rf4mp.ini [ui]. */
/* hpscale: the two factors of "Monsters and bosses get more HP with more players" (OPT_HP_SCALE), under
 * its checkbox while it is on; the host sets them (applied when a slider is let go), a guest sees them */
static void draw_hp_scale(int guest)
{
    static int edit[OPTV_COUNT], editing = -1;
    int i;
    if (!options_get(OPT_HP_SCALE)) return;
    ImGui::Indent();
    for (i = OPTV_HP_MONSTER; i <= OPTV_HP_BOSS; i++) {   /* only the two HP factors (not OPTV_NO_ESCAPE / OPTV_BOSS_THREAT_SECS) */
        if (editing != i) edit[i] = options_value(i);
        ImGui::BeginDisabled(guest != 0);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        ImGui::SliderInt(options_value_label(i), &edit[i], 0, HPS_PCT_MAX, "+%d%%", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActivated()) editing = i;
        if (ImGui::IsItemDeactivated()) { options_set_value(i, edit[i]); editing = -1; }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Max HP added for each player beyond the first (steps of 10%%). Applies to monsters that appear\n"
                              "from now on; companions and barn monsters are never scaled.");
    }
    ImGui::Unindent();
}

/* lvlscale: the two factors of "Monsters and bosses gain levels with more players" (OPT_LVL_SCALE), under its
 * checkbox while it is on; the host sets them (applied when a slider is let go), a guest sees them */
static void draw_lvl_scale(int guest)
{
    static int edit[OPTV_COUNT], editing = -1;
    int i;
    if (!options_get(OPT_LVL_SCALE)) return;
    ImGui::Indent();
    for (i = OPTV_LVL_MONSTER; i <= OPTV_LVL_BOSS; i++) {
        if (editing != i) edit[i] = options_value(i);
        ImGui::BeginDisabled(guest != 0);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        ImGui::SliderInt(options_value_label(i), &edit[i], 0, LVS_PCT_MAX, "+%d%% of the level", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActivated()) editing = i;
        if (ImGui::IsItemDeactivated()) { options_set_value(i, edit[i]); editing = -1; }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Levels added for each player beyond the first, as a share of the monster's level (steps of 5%%,\n"
                              "at least one level): more HP, harder hits, more XP. Applies to monsters that appear from now on;\n"
                              "taming is not made harder, and a tamed monster gets its own level back.");
    }
    ImGui::Unindent();
}

/* noescape: "Disable Escape" (OPTV_NO_ESCAPE), three values in a combo under the session options; the
 * host picks (applied at once), a guest sees the host's value greyed out */
static void draw_no_escape(int guest)
{
    int v = ne_clamp(options_value(OPTV_NO_ESCAPE)), k;
    ImGui::BeginDisabled(guest != 0);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    if (ImGui::BeginCombo(options_value_label(OPTV_NO_ESCAPE), ne_value_name(v))) {
        for (k = 0; k < NE_COUNT; k++)
            if (ImGui::Selectable(ne_value_name(k), k == v)) options_set_value(OPTV_NO_ESCAPE, k);
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("The Escape spell, for every player:\n"
                          "Off: works as in the game.\n"
                          "Boss battles: refused while a boss fight runs in that player's room.\n"
                          "Always: refused everywhere while others share the world.");
}

static void draw_ui_tab(void)
{
    static const char *const label[UI_COUNT] = { "Menu size", "HUD text size" };
    static const char *const tip[UI_COUNT] = {
        "This window. 100% follows the game window's height.",
        "Name tags, the player list, messages and the status line." };
    static int edit[UI_COUNT], editing = -1;
    int i;
    for (i = 0; i < UI_COUNT; i++) {
        if (editing != i) edit[i] = options_ui(i);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
        ImGui::SliderInt(label[i], &edit[i], 50, 250, "%d%%", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemActivated()) editing = i;
        if (ImGui::IsItemDeactivated()) { options_set_ui(i, edit[i]); editing = -1; }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tip[i]);
    }
    if (ImGui::Button("Reset sizes")) for (i = 0; i < UI_COUNT; i++) options_set_ui(i, 100);
    ImGui::TextDisabled("Ctrl+click a slider to type a value.");
    ImGui::Separator();
    /* hud.cpp: while this panel is open the pieces show frames and follow the mouse; kept in [ui] *_pos */
    ImGui::TextUnformatted("While this window is open, drag the status line, the player list,");
    ImGui::TextUnformatted("the chat and the messages with the mouse to move them.");
    if (ImGui::Button("Reset positions")) options_reset_ui_pos();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Everything back to its first place.");
}

/* At most CHAT_MAX_CHARS characters: whatever is typed past that is cut again. */
static int chat_limit_cb(ImGuiInputTextCallbackData *d)
{
    int chars = 0, i = 0;
    while (i < d->BufTextLen) {
        unsigned char c = (unsigned char)d->Buf[i];
        int n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
        if (chars == CHAT_MAX_CHARS) { d->DeleteChars(i, d->BufTextLen - i); break; }
        i += n; chars++;
    }
    return 0;
}

static void chat_close(void)
{
    s_chatBuf[0] = 0;
    s_chatUp = 0;
    InterlockedExchange(&s_chat, 2);
}

/* The chat box: under the chat log, where hud.cpp placed the chat this frame (lower left unless moved) */
static void draw_chat_box(void)
{
    float x, y, w;
    hud_chat_box(&x, &y, &w);
    ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.75f);
    if (ImGui::Begin("##chatbox", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings
                     | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav)) {
        int send;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { chat_close(); ImGui::End(); return; }
        if (s_chatFocus > 0 || !ImGui::IsAnyItemActive()) { ImGui::SetWindowFocus(); ImGui::SetKeyboardFocusHere(); if (s_chatFocus > 0) s_chatFocus--; }
        ImGui::SetNextItemWidth(-1);
        send = ImGui::InputTextWithHint("##chatline", "Say something (Enter sends, Escape cancels)", s_chatBuf, sizeof s_chatBuf,
                                        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit, chat_limit_cb);
        overlay_note_text(s_chatBuf);
        if (send) { chat_send(s_chatBuf); chat_close(); }
    }
    ImGui::End();
}

/* "Chat" tab: the whole history (CHAT_HISTORY lines), oldest first, and a line to send from */
static void draw_chat_tab(void)
{
    static char buf[CHAT_TEXT_BYTES];
    static uint32_t seen;
    float fs = ImGui::GetFontSize();
    int n = chat_count(), i;
    if (!chat_active()) ImGui::TextDisabled("Nobody else is here: what you write stays in your own log.");
    else ImGui::TextDisabled("T opens the chat box (in the field, in bed waiting for the others, in the festival lobby).\nEvery other player sees your messages.");
    if (ImGui::BeginChild("##chatlog", ImVec2(fs * 30, fs * 14), ImGuiChildFlags_Borders)) {
        ImGui::PushTextWrapPos(0.0f);
        for (i = n - 1; i >= 0; i--) {
            ChatLine l;
            if (!chat_get(i, &l)) continue;
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(hud_player_color(l.player)), "%s:", l.name);
            ImGui::SameLine();
            ImGui::TextUnformatted(l.text);
        }
        ImGui::PopTextWrapPos();
        if (seen != chat_serial()) { seen = chat_serial(); ImGui::SetScrollHereY(1.0f); }
    }
    ImGui::EndChild();
    ImGui::BeginDisabled(false);
    ImGui::SetNextItemWidth(fs * 24);
    if (ImGui::InputText("##chatpanel", buf, sizeof buf, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit, chat_limit_cb)) {
        chat_send(buf); buf[0] = 0;
        ImGui::SetKeyboardFocusHere(-1);
    }
    overlay_note_text(buf);
    ImGui::SameLine();
    if (ImGui::Button("Send")) { chat_send(buf); buf[0] = 0; }
    ImGui::EndDisabled();
}

/* "Bug report" tab: an optional note and the button (Ctrl+F12 does the same without a note) */
static void draw_report_tab(void)
{
    static char note[512];
    char line[400];
    float fs = ImGui::GetFontSize();
    int busy = bugreport_status(line, sizeof line);
    ImGui::PushTextWrapPos(fs * 28);
    ImGui::TextDisabled("Saves a zip with your logs, crash reports, rf4mp.ini and a screenshot in rf4mp\reports in the game folder. "
                        "Ctrl+F12 makes one at any time. Send it with a few words on what happened.");
    ImGui::PopTextWrapPos();
    ImGui::TextUnformatted("What happened? (optional)");
    ImGui::InputTextMultiline("##reportnote", note, sizeof note, ImVec2(fs * 28, ImGui::GetTextLineHeight() * 4.5f));
    overlay_note_text(note);
    ImGui::BeginDisabled(busy != 0);
    if (ImGui::Button("Make bug report")) { bugreport_request(note); note[0] = 0; }
    ImGui::EndDisabled();
    if (line[0]) { overlay_note_text(line); ImGui::PushTextWrapPos(fs * 28); ImGui::TextDisabled("%s", line); ImGui::PopTextWrapPos(); }
}

/* ------------------------------------------------------------------ session stats (stats.c) */
/* The "Session stats" window: one column per player of the session (this one or the last), one row per
 * counter. Opened by the F9 panel's button (beside the panel), or by itself when a session ends here with
 * "Show session stats when a session ends" on (stats_take_popup): then alone, with the panel's input
 * (mouse cursor, the game's keys held back) until Close / Escape / F9. */
static volatile LONG s_stats;       /* the window is shown (needs s_open: the input) */
static volatile LONG s_statsOnly;   /* opened by itself: the panel is not drawn */

static void stats_close(void)
{
    if (s_statsOnly) s_open = 0;
    s_stats = 0;
    s_statsOnly = 0;
}

static void draw_stats_window(void)
{
    ImGuiIO &io = ImGui::GetIO();
    char buf[96];
    int idx[4], n, i, k;
    bool open = true;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    if (s_statsOnly) ImGui::SetNextWindowFocus();
    if (!ImGui::Begin("Session stats", &open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        if (!open) stats_close();
        return;
    }
    if (!stats_have()) ImGui::TextDisabled("No session yet: the numbers start when you host or join.");
    else {
        ImGui::TextDisabled(stats_running() ? "This session so far (each player's own numbers, sent every few seconds)."
                                            : "The last session (each player's own numbers).");
        n = stats_columns(idx);
        if (n > 0 && ImGui::BeginTable("##stats", n + 1, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("");
            for (i = 0; i < n; i++) {
                stats_header(idx[i], buf, sizeof buf);
                overlay_note_text(buf);
                ImGui::TableSetupColumn(buf);
            }
            ImGui::TableHeadersRow();
            for (k = 0; k < stats_rows(); k++) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(stats_label(k));
                for (i = 0; i < n; i++) {
                    ImGui::TableSetColumnIndex(i + 1);
                    stats_cell(idx[i], k, buf, sizeof buf);
                    ImGui::TextUnformatted(buf);
                }
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled("\"-\": no numbers from that player yet (an older mod version sends none).");
    }
    if (ImGui::Button("Close") || (s_statsOnly && ImGui::IsKeyPressed(ImGuiKey_Escape))) open = false;
    ImGui::End();
    if (!open) stats_close();
}

static void draw_panel(void)
{
    ImGuiIO &io = ImGui::GetIO();
    char line[256];
    int i, guest = 0;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    if (!ImGui::Begin("Multiplayer (F9)", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) { ImGui::End(); return; }
    if (!ImGui::BeginTabBar("tabs")) { ImGui::End(); return; }
    /* The session is split over three tabs (2026-10-23, the user found one tab too crowded): Session (who plays,
     * this player's character, stats, what went wrong, resync), Connection (how to join, the links, the files a
     * guest got), Options (what the host decides). */
    guest = mp_status(line, sizeof line);
    if (ImGui::BeginTabItem("Session")) {
    overlay_note_text(line);
    ImGui::TextUnformatted(line);
    for (i = 0; i < 4; i++) if (mp_player_row(i, line, sizeof line)) { overlay_note_text(line); ImGui::BulletText("%s", line); }
    savenag_line_draw();   /* netsave: host: when this world was last saved */
    if (events_busy_text(line, sizeof line)) ImGui::TextDisabled("%s", line);
    if (ImGui::Button("Session stats")) { s_stats = 1; s_statsOnly = 0; }   /* stats.c: the table beside the panel */
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Monsters defeated, items shipped, fish caught... for every player of this session (or the last one).");
    if (mp_fault_header(line, sizeof line)) {   /* what switched itself off (mp.c fault guards), and why */
        int k, n = mp_fault_count();
        ImGui::Spacing();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34);
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "%s", line);
        for (k = 0; k < n; k++) {
            int sev = mp_fault_line(k, line, sizeof line);
            if (!sev) continue;
            overlay_note_text(line);
            if (sev == 2) ImGui::BulletText("%s", line);
            else { ImGui::Bullet(); ImGui::TextDisabled("%s", line); }
        }
        ImGui::PopTextWrapPos();
    }
    if (int own = events_chain_line(line, sizeof line)) {   /* town events belong to their starter (DESIGN.md section 13) */
        ImGui::TextUnformatted(line);
        if (own == 2) {
            ImGui::SameLine();
            if (ImGui::Button("Release my event")) events_chain_release();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("The other players may then play the next steps of your town event.");
        }
    }
    if (int rc = mp_reconnect_available()) {   /* guest: get the host's world again, or the whole link */
        ImGui::Spacing();
        if (rc == 2) {   /* the join at startup failed: join from the title (mp.c late_frame) */
            if (ImGui::Button("Join the host")) mp_reconnect_now();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Connect to the host in rf4mp.ini now; once its files are checked, Story Mode enters its world.");
        } else {
        ImGui::BeginDisabled(!mp_resync_available());
        if (ImGui::Button("Resync world")) mp_resync_now();
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("The host sends the whole world again; you stay where you are.");
        ImGui::SameLine();
        if (ImGui::Button("Reconnect")) mp_reconnect_now();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Leave, go back to the title and join the host again (then press Story Mode).");
        }
    }
    ImGui::Spacing();
    draw_gender_combo(guest);   /* Lest or Frey: a guest's own (charmodel.c) */
    draw_character_combo();   /* the others see it, so it is with the session */
    ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Connection")) {   /* joining, the links, what a guest got from the host */
    mp_status(line, sizeof line);
    overlay_note_text(line);
    ImGui::TextUnformatted(line);
    if (mp_join_line(line, sizeof line)) ImGui::TextUnformatted(line);
    if (mp_forward_line(line, sizeof line)) ImGui::TextDisabled("%s", line);
    if (mp_hint_line(line, sizeof line)) { ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30); ImGui::TextDisabled("%s", line); ImGui::PopTextWrapPos(); }
    natpanel_draw();
    if (mp_quickjoin_line(line, sizeof line)) { overlay_note_text(line); ImGui::TextUnformatted(line); }
    if (mp_scripts_line(line, sizeof line)) ImGui::TextDisabled("%s", line);
    if (mp_files_line(line, sizeof line)) ImGui::TextDisabled("%s", line);
    if (apsession_status(line, sizeof line)) ImGui::TextDisabled("%s", line);
    netstats_draw();       /* netsave: connection quality per link */
    ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Options")) {   /* the session options: the host's, sent to every player */
    ImGui::TextDisabled(guest ? "Set by the host" : "Sent to every player");
    for (i = 0; i < OPT_COUNT; i++) {
        bool v;
        if (!options_is_session(i) || options_hidden(i)) continue;
        v = options_get(i) != 0;
        ImGui::BeginDisabled(guest != 0);
        if (ImGui::Checkbox(options_label(i), &v)) options_set(i, v);
        ImGui::EndDisabled();
        if (i == OPT_HP_SCALE) draw_hp_scale(guest);   /* hpscale: its factors */
        if (i == OPT_BOSS_THREAT) draw_boss_threat(guest);   /* bossaggro: its interval */
        if (i == OPT_LVL_SCALE) draw_lvl_scale(guest);   /* lvlscale: its factors */
    }
    draw_no_escape(guest);   /* noescape: a three-way session value */
    ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("This PC")) {
        for (i = 0; i < OPT_COUNT; i++) {
            bool v;
            if (options_is_session(i) || options_hidden(i)) continue;
            v = options_get(i) != 0;
            if (ImGui::Checkbox(options_label(i), &v)) options_set(i, v);
        }
        savenag_draw();   /* netsave: host: the save reminder */
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Emotes")) {
        int n = emotes_count();
        ImGui::TextDisabled("Shown over your character; the other players see it. Ctrl+1..9: ! ? heart note sweat anger blush bulb ...");
        for (i = 0; i < n; i++) {
            if (i % 5) ImGui::SameLine();
            if (ImGui::Button(emotes_name(i), ImVec2(ImGui::GetFontSize() * 6, 0))) emotes_play(emotes_icon(i));
        }
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Chat")) {
        draw_chat_tab();
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("UI")) {
        draw_ui_tab();
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Bug report")) {
        draw_report_tab();
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
    ImGui::Spacing();
    pad_panel_hint();   /* controller: how to move and close (pad.cpp; only with a controller) */
    if (ImGui::Button("Close")) s_open = 0;
    ImGui::End();
}

static void swap_hook(void *window)
{
    /* the panel, or the HUD (name tags, player list, toasts; hud.cpp). hud_wants_frame() is a few
     * memory reads, so with nothing to show the hook still does nothing but call the original. */
    int panel, chat, input, fresh;
    bugreport_frame();
    if (!s_open) { s_stats = 0; s_statsOnly = 0; }   /* the session stats window lives on the panel's input */
    if (s_origSwap && !s_failed && stats_take_popup()) {   /* a session ended here with the option on (stats.c) */
        if (s_chat == 1) chat_close();
        if (!s_open) { s_open = 1; s_statsOnly = 1; }
        s_stats = 1;
    }
    panel = s_open != 0;   /* Ctrl+F12 and the screenshot: the game image, before the overlay draws */
    if (s_chat == 2) {   /* closed: keep the keyboard until Enter, Escape and T are up for a few frames */
        int down = (GetAsyncKeyState(VK_RETURN) | GetAsyncKeyState(VK_ESCAPE) | GetAsyncKeyState('T')) & 0x8000;
        s_chatUp = down ? 0 : s_chatUp + 1;
        if (s_chatUp >= 3) InterlockedExchange(&s_chat, 0);
    }
    chat = s_chat == 1 && !panel;
    if (chat && !init_once()) { InterlockedExchange(&s_chat, 0); chat = 0; }   /* no ImGui: no box (it would hold the keyboard for good) */
    if (panel && !init_once()) { s_open = 0; panel = 0; }   /* same for the panel (F9 cannot close it once s_failed is set) */
    input = s_open || s_chat;   /* ImGui is fed the window's messages (overlay_wndproc) */
    fresh = input && !s_hadInput;
    s_hadInput = input;
    if ((panel || chat || (!s_failed && (hud_wants_frame() || pad_wants_frame()))) && init_once()) {
        if (fresh) {
            /* fed again after a pause: a key released while nothing was fed (Shift let go after Enter,
             * a key held across the panel's close) would stay down in ImGui, and messages queued but
             * never processed would be replayed. Start from a clean keyboard. */
            ImGui::GetIO().ClearEventsQueue();
            ImGui::GetIO().ClearInputKeys();
        }
        if (s_fontFreePending && --s_fontFreePending == 0) {   /* the previous frame uploaded the first atlas */
            free_font_inputs();
            s_fontFreePending = 0;
        } else if (!s_fontFreePending) {
            float px = target_px();
            if (px != s_fontPx) { apply_style(px); build_fonts(1); }    /* new size: restyle and rebuild */
            else if (s_fontDirty) build_fonts(1);                       /* new characters: rebuild between frames */
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplWin32_NewFrame();
        pad_imgui_feed(panel);                   /* controller navigation in the panel (pad.cpp) */
        ImGui::GetIO().MouseDrawCursor = panel;  /* the game hides the OS cursor; only the panel needs one */
        ImGui::NewFrame();
        hud_draw();                              /* background draw list: under the panel */
        if (chat) draw_chat_box();
        if (panel && !s_statsOnly) draw_panel();
        if (panel && s_stats) draw_stats_window();
        pad_draw();                              /* the controller's emote wheel (pad.cpp) */

        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
    s_origSwap(window);
}

/* SDL_Event.type: keyboard 0x300..0x303 (down, up, editing, text), mouse 0x400..0x403.
 * SDL_KeyboardEvent: u8 repeat +13, keysym.scancode +16 (SDL_SCANCODE_T = 23), keysym.mod u16 +24
 * (Ctrl 0xC0, Alt 0x300, GUI 0xC00). */
/* Keys and mouse buttons the game saw go down. The game keeps held keys from the events themselves
 * (Sdl_DispatchEvent +0x3F2430 -> Input_OnKeyDown / Input_OnKeyUp +0x322C30 / +0x323870: g_pressedKeysSet,
 * g_inputButtonMask), so a key-up swallowed while the chat box or the panel had the keyboard left that
 * key held for good (W held when T opened the chat: the player kept walking after Enter). Their
 * key-ups go through; every other event stays swallowed. SDL_KeyboardEvent: +12 state, +13 repeat,
 * +16 scancode; SDL_MouseButtonEvent: +16 button. */
static uint8_t s_gameKey[512], s_gameButton[8];

static int poll_hook(void *event)
{
    for (;;) {
        int r = s_origPoll(event);
        uint32_t type;
        int sc = 0, bt = 0;
        if (!r || !event) return r;
        type = *(uint32_t *)event;
        if (type == 0x100) mp_on_quit();   /* SDL_QUIT: the window is closing; say goodbye while all is alive */
        if (type == 0x300 || type == 0x301) { sc = *(int32_t *)((uint8_t *)event + 16); if (sc < 0 || sc >= 512) sc = 0; }
        if (type == 0x401 || type == 0x402) { bt = ((uint8_t *)event)[16]; if (bt >= 8) bt = 0; }
        if (s_open || s_chat) {
            if (type == 0x301 && sc && s_gameKey[sc]) { s_gameKey[sc] = 0; return r; }        /* its release: the game's */
            if (type == 0x402 && s_open && bt && s_gameButton[bt]) { s_gameButton[bt] = 0; return r; }
        }
        if (s_open) {
            if ((type >= 0x300 && type <= 0x303) || (type >= 0x400 && type <= 0x403)) continue;   /* the panel has them */
            return r;
        }
        if (s_chat) {
            if (type >= 0x300 && type <= 0x303) continue;   /* the chat box has the keyboard (the mouse stays the game's) */
            if (type == 0x401 && bt) s_gameButton[bt] = 1;
            if (type == 0x402 && bt) s_gameButton[bt] = 0;
            return r;
        }
        if (type == 0x300 && s_origSwap && !s_failed && !((uint8_t *)event)[13]   /* no swap hook: nothing would draw or close the box */ && *(int32_t *)((uint8_t *)event + 16) == 23
            && !(*(uint16_t *)((uint8_t *)event + 24) & 0xFC0) && chat_input_free()) {
            s_chatBuf[0] = 0;
            s_chatFocus = 2;
            InterlockedExchange(&s_chat, 1);   /* T opens the chat box; the game never sees this key-down */
            continue;
        }
        if (type == 0x300 && sc) s_gameKey[sc] = 1;
        if (type == 0x301 && sc) s_gameKey[sc] = 0;
        if (type == 0x401 && bt) s_gameButton[bt] = 1;
        if (type == 0x402 && bt) s_gameButton[bt] = 0;
        return r;
    }
}

extern "C" void overlay_install(void)
{
    s_origSwap = (SwapFn)mp_hook_import("SDL2.dll", "SDL_GL_SwapWindow", (void *)swap_hook);
    s_origPoll = (PollFn)mp_hook_import("SDL2.dll", "SDL_PollEvent", (void *)poll_hook);
    if (!s_origSwap || !s_origPoll) mp_log("overlay: SDL imports not found; the in-game panel is off");
    else pad_install();   /* controller support (pad.cpp): nothing to draw or close it without the swap hook */
}

extern "C" void overlay_toggle(void)
{
    if (!s_origSwap || s_failed) return;
    if (s_statsOnly) { stats_close(); return; }   /* F9 over the session stats window alone: closes it */
    s_open = !s_open;
    if (s_open && s_chat == 1) chat_close();   /* the panel takes over (its "Chat" tab has a line too) */
}

extern "C" int overlay_is_open(void) { return s_open != 0 && !s_statsOnly; }   /* the panel (not the session stats window alone) */
extern "C" int overlay_chat_open(void) { return s_chat == 1; }
extern "C" int overlay_wants_input(void) { return s_open || s_chat; }
