/* overlay.cpp - the in-game options panel (Dear ImGui, third_party/imgui).
 *
 * RF4S renders through SDL2 with a core-profile OpenGL context (Muteki_main sets
 * SDL_GL_CONTEXT_PROFILE_MASK = core for GL 3+) and presents with SDL_GL_SwapWindow, which it
 * imports from SDL2.dll. The overlay hooks that import: just before the swap it draws the panel
 * with the OpenGL3 backend (which saves and restores all GL state it touches). Input: the game
 * window's WNDPROC is subclassed to feed ImGui (Win32 backend); while the panel is open, the
 * game's keyboard and mouse events are dropped in a hooked SDL_PollEvent and mp.c clears the pad
 * block, so the player does not move while you click. F9 opens and closes it (mp.c).
 * When the panel is closed, the hook draws only the HUD (hud.cpp: name tags, player list, toasts),
 * and only when hud_wants_frame() says there is something to show; otherwise it just calls the
 * original. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <ctype.h>
#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"

extern "C" {
#include "options.h"
#include "overlay.h"
#include "hud.h"
#include "charmodel.h"
void mp_log(const char *fmt, ...);
void *mp_hook_import(const char *dll, const char *func, void *dest);
int  mp_status(char *buf, int n);                 /* session summary for the panel */
int  mp_player_row(int i, char *buf, int n);      /* 0 = no such player */
int  mp_join_line(char *buf, int n);              /* host: join address */
int  mp_forward_line(char *buf, int n);           /* host: port forwarding result */
int  mp_hint_line(char *buf, int n);              /* host: what to forward by hand */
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

static LRESULT CALLBACK overlay_wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (s_ready && s_open && ImGui_ImplWin32_WndProcHandler(h, m, wp, lp)) return 1;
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
    ImGui::StyleColorsDark();
    {   /* a real font at the window's size (the built-in one is a 13 px bitmap) */
        RECT rc;
        char path[MAX_PATH];
        float px;
        GetClientRect(s_hwnd, &rc);
        px = 20.0f * (rc.bottom > 720 ? (float)rc.bottom / 720.0f : 1.0f);
        GetWindowsDirectoryA(path, MAX_PATH);
        strcat_s(path, sizeof path, "\\Fonts\\segoeui.ttf");
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES || !io.Fonts->AddFontFromFileTTF(path, px))
            io.FontGlobalScale = px / 13.0f;
        ImGui::GetStyle().ScaleAllSizes(px / 20.0f);
        ImGui::GetStyle().WindowRounding = 8.0f * px / 20.0f;
    }
    if (!ImGui_ImplWin32_InitForOpenGL(s_hwnd) || !ImGui_ImplOpenGL3_Init(glsl_version())) {
        s_failed = 1;
        mp_log("overlay: ImGui backend init failed; panel disabled");
        return 0;
    }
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

/* "My character" (charmodel.c): the model this PC's player wears; the others see it too */
static void draw_character_combo(void)
{
    static char filter[32];
    int n = charmodel_count(), cur = charmodel_get(), i, lastKind = -1;
    if (n <= 0) { ImGui::TextDisabled("My character: available once a save is loaded"); return; }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (ImGui::BeginCombo("My character", charmodel_name_of(cur), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::IsWindowAppearing()) { filter[0] = 0; ImGui::SetKeyboardFocusHere(); }
        ImGui::InputTextWithHint("##charfilter", "search", filter, sizeof filter);
        for (i = 0; i < n; i++) {
            int id = charmodel_id(i), kind = charmodel_kind(i);
            bool sel = id == cur;
            const char *name = charmodel_name(i);
            if (i && !name_matches(name, filter)) continue;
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

static void draw_panel(void)
{
    ImGuiIO &io = ImGui::GetIO();
    char line[256];
    int i, guest = 0;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    if (!ImGui::Begin("Multiplayer (F9)", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) { ImGui::End(); return; }
    guest = mp_status(line, sizeof line);
    ImGui::TextUnformatted(line);
    if (mp_join_line(line, sizeof line)) ImGui::TextUnformatted(line);
    if (mp_forward_line(line, sizeof line)) ImGui::TextDisabled("%s", line);
    if (mp_hint_line(line, sizeof line)) { ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30); ImGui::TextDisabled("%s", line); ImGui::PopTextWrapPos(); }
    for (i = 0; i < 4; i++) if (mp_player_row(i, line, sizeof line)) ImGui::BulletText("%s", line);
    ImGui::Separator();
    ImGui::TextDisabled(guest ? "Session (set by the host)" : "Session (sent to every player)");
    for (i = 0; i < OPT_COUNT; i++) {
        bool v;
        if (!options_is_session(i)) continue;
        v = options_get(i) != 0;
        ImGui::BeginDisabled(guest != 0);
        if (ImGui::Checkbox(options_label(i), &v)) options_set(i, v);
        ImGui::EndDisabled();
    }
    ImGui::Separator();
    ImGui::TextDisabled("This PC");
    for (i = 0; i < OPT_COUNT; i++) {
        bool v;
        if (options_is_session(i)) continue;
        v = options_get(i) != 0;
        if (ImGui::Checkbox(options_label(i), &v)) options_set(i, v);
    }
    draw_character_combo();
    ImGui::Spacing();
    if (ImGui::Button("Close")) s_open = 0;
    ImGui::End();
}

static void swap_hook(void *window)
{
    /* the panel, or the HUD (name tags, player list, toasts; hud.cpp). hud_wants_frame() is a few
     * memory reads, so with nothing to show the hook still does nothing but call the original. */
    int panel = s_open != 0;
    if ((panel || (!s_failed && hud_wants_frame())) && init_once()) {
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::GetIO().MouseDrawCursor = panel;  /* the game hides the OS cursor; only the panel needs one */
        ImGui::NewFrame();
        hud_draw();                              /* background draw list: under the panel */
        if (panel) draw_panel();

        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
    s_origSwap(window);
}

/* SDL_Event.type: keyboard 0x300..0x303 (down, up, editing, text), mouse 0x400..0x403 */
static int poll_hook(void *event)
{
    for (;;) {
        int r = s_origPoll(event);
        uint32_t type;
        if (!r || !event || !s_open) return r;
        type = *(uint32_t *)event;
        if ((type >= 0x300 && type <= 0x303) || (type >= 0x400 && type <= 0x403)) continue;   /* the panel has them */
        return r;
    }
}

extern "C" void overlay_install(void)
{
    s_origSwap = (SwapFn)mp_hook_import("SDL2.dll", "SDL_GL_SwapWindow", (void *)swap_hook);
    s_origPoll = (PollFn)mp_hook_import("SDL2.dll", "SDL_PollEvent", (void *)poll_hook);
    if (!s_origSwap || !s_origPoll) mp_log("overlay: SDL imports not found; the in-game panel is off");
}

extern "C" void overlay_toggle(void)
{
    if (!s_origSwap || s_failed) return;
    s_open = !s_open;
}

extern "C" int overlay_is_open(void) { return s_open != 0; }
