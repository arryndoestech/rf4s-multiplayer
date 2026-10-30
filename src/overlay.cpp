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
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "imgui.h"
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"
#include <imm.h>                /* cjkchat: the IME (input contexts, composition and candidate windows) */
#include "fontpick_logic.h"     /* cjkchat: the font atlas logic */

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
#include "joinauth.h"   /* joinapprove: the host's join prompt, "Ask before a new player joins" */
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
int  apsession_prompt(int *count, char *what, int n, int *secsLeft);   /* apguard: unknown code waits for an answer */
void apsession_prompt_answer(int allow);
void natpanel_draw(void);                         /* join code, reply code, link kinds (natpanel.cpp) */
void natpanel_code_row(void);                     /* the host's join code with Copy, first in the Session tab */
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
static volatile LONG s_imeOn;             /* cjkchat: a text field of ours has the IME (typing: the IME and paste) */
static int ime_message(UINT m);

static LRESULT CALLBACK overlay_wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == WM_CLOSE) mp_on_quit();   /* the game thread pumps this window: leave the session now */
    if (s_ready && (s_open || s_chat) && ImGui_ImplWin32_WndProcHandler(h, m, wp, lp)) return 1;
    if (s_imeOn && ime_message(m)) return DefWindowProcW(h, m, wp, lp);   /* cjkchat: the system IME, not SDL's (fonts / typing below) */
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
 * cjkchat (2026-10-23): where the glyphs come from, batched rebuilds off the game thread.
 * The atlas holds a base font's Latin, Greek and Cyrillic, plus only the other characters that some drawn
 * text actually used (overlay_note_text: chat lines and their senders, names, toasts, map and item names,
 * panel rows, the text being typed). Base: Segoe UI (<Windows>\Fonts\segoeui.ttf), else the first of
 * Segoe UI / Tahoma / Arial / Lucida Grande that the font registry or GDI has (Wine and CrossOver have no
 * Segoe UI; Wine's own Tahoma is always there), else the game's Noto Sans CJK, else ImGui's built-in font
 * scaled. The other characters are merged in from these sources, earlier ones winning, each one only read
 * when one of its scripts is needed and only used for the characters its cmap has (fontpick_logic.h):
 *   the base font itself;
 *   the game's own "Noto Sans.ttc" (Noto Sans CJK: kana, kanji, hanzi, Hangul, CJK symbols), from a loose
 *   Bundle\<folder>\Noto Sans.ttc, else out of the .mbundle at the offset Bundle\Manifest.plist gives (read
 *   only); its face follows the UI language (Chinese Traditional / Hong Kong / Macau: TC, other Chinese:
 *   SC, Korean: KR, else JP). Every install has it, Windows or CrossOver, so CJK never needs a system font;
 *   the Windows fonts (Meiryo / MS Gothic, Microsoft YaHei / SimSun, Microsoft JhengHei / MingLiU, Malgun
 *   Gothic / Gulim, Leelawadee UI, Nirmala UI, Segoe UI Symbol);
 *   fonts by face name, through the font registry (HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Fonts:
 *   a file in the Fonts folder or a full path) or GDI's GetFontData (whatever font Wine loaded: macOS's own
 *   Hiragino / PingFang / Apple SD Gothic Neo under CrossOver, WenQuanYi / Noto CJK in a Linux prefix,
 *   Arial Unicode MS, DejaVu Sans, ...).
 * A character no source has is remembered (s_none) and drawn as ImGui's fallback glyph ('?'); it never
 * starts another search. A new character marks the atlas dirty; fp_rebuild_due batches the rebuilds (a
 * committed IME word, a chat line and its sender come together) and a worker thread makes the new atlas
 * (font files read, glyphs rasterised, the RGBA texture converted) while the game runs; the swap hook
 * installs it between two frames (one texture upload) and deletes the old one. The extra characters are
 * capped to what a GL texture holds (fp_glyph_budget; past it: '?'). Font files stay in memory while
 * rebuilds come and are freed FONT_KEEP_MS after the last one. Only the worker touches the font files
 * while it runs (s_build set); ImGui's allocation counters (DebugAllocHook) are bumped from that thread
 * too, a harmless race on debug statistics. */
#pragma comment(lib, "advapi32")   /* the font registry */
#define FONT_KEEP_MS   60000
#define FONT_FILE_MAX  (192u << 20)
#define FONT_BLOBS     40
#define FONT_SRC_MAX   40
#define FONT_TAG_TTCF  0x66637474u   /* 'ttcf' as GetFontData wants a table tag */
#define FONT_TAG_NAME  0x656D616Eu   /* 'name' */

static volatile LONG s_want[FP_WORDS];      /* characters some text needs */
static uint32_t      s_have[FP_WORDS];      /* characters the current atlas was built with (or tried) */
static uint32_t      s_none[FP_WORDS];      /* characters no font source has (from the last build) */
static volatile LONG s_fontDirty;           /* GetTickCount of the first new character since the last build start; 0 = none */
static volatile LONG s_lastNote;            /* GetTickCount of the newest new character */
static DWORD         s_lastBuild;           /* GetTickCount of the last installed atlas */
static float         s_fontPx = 20.0f;
static int           s_fontScaled;          /* no TTF at all: the built-in font scaled */
static int           s_fontFreePending;     /* the first build: free the CPU data after the first frame uploaded it */
static int           s_fontResize;          /* the size changed: rebuild at once */
static int           s_maxTex = 4096;       /* GL_MAX_TEXTURE_SIZE */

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

/* any thread (chat lines arrive on the network thread) */
extern "C" void overlay_note_text(const char *utf8)
{
    const unsigned char *s = (const unsigned char *)utf8;
    if (!s) return;
    while (*s) {
        int c = utf8_next(&s);
        if (c < 0x80 || c > 0xFFFF) continue;                    /* ASCII is always there; ImWchar is 16 bits */
        if (s_have[c >> 5] & (1u << (c & 31))) continue;
        if (!(s_want[c >> 5] & (1 << (c & 31)))) {
            LONG now = (LONG)(GetTickCount() | 1);
            InterlockedOr(&s_want[c >> 5], (LONG)(1u << (c & 31)));
            InterlockedExchange(&s_lastNote, now);
            InterlockedCompareExchange(&s_fontDirty, now, 0);
        }
    }
}

/* ---- font files ---- */
typedef struct {
    char     key[64];   /* "file:...", "face:...", "game" */
    uint8_t *data;
    uint32_t size;
    int      face;      /* the face of a collection */
    int      state;     /* 0 not read (or freed), 1 in memory, 2 not there / not usable */
} FontBlob;
static FontBlob s_blob[FONT_BLOBS];
static int      s_blobCount;

static uint8_t *read_file_w(const wchar_t *path, uint64_t off, uint32_t want, uint32_t *n)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz, at;
    uint8_t *d = NULL;
    DWORD got = 0;
    uint32_t total = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        if (!want && (uint64_t)sz.QuadPart <= FONT_FILE_MAX) want = (uint32_t)sz.QuadPart;
        at.QuadPart = (LONGLONG)off;
        if (want && want <= FONT_FILE_MAX && off <= (uint64_t)sz.QuadPart && (uint64_t)sz.QuadPart - off >= want
            && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && (d = (uint8_t *)malloc(want)) != NULL) {
            while (total < want && ReadFile(h, d + total, want - total, &got, NULL) && got) total += got;
            if (total != want) { free(d); d = NULL; }
            else *n = want;
        }
    }
    CloseHandle(h);
    return d;
}

static void fonts_dir_w(wchar_t *out, int n, const wchar_t *file)
{
    UINT k = GetWindowsDirectoryW(out, (UINT)n);
    if (!k || k >= (UINT)n) out[0] = 0;
    wcscat_s(out, n, L"\\Fonts\\");
    wcscat_s(out, n, file);
}

/* the font registry: value names like "MS Gothic & MS UI Gothic & MS PGothic (TrueType)", the data a file
 * name in the Fonts folder or a full path (Wine also lists its own fonts and, as a path, the host's).
 * *index = the part the face was (a collection's faces are usually in that order). */
static int reg_font_path(const char *face, wchar_t *out, int n, int *index)
{
    HKEY k;
    wchar_t wface[64], name[256], data[MAX_PATH];
    DWORD i, nl, dl, type;
    int found = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, face, -1, wface, 64)) return 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    for (i = 0; !found && i < 4096; i++) {
        LONG r;
        wchar_t *s, *paren;
        int part = 0;
        nl = 256; dl = sizeof data - sizeof(wchar_t);
        r = RegEnumValueW(k, i, name, &nl, NULL, &type, (BYTE *)data, &dl);
        if (r == ERROR_NO_MORE_ITEMS) break;
        if (r != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || !dl) continue;
        data[dl / sizeof(wchar_t)] = 0;
        if ((paren = wcsstr(name, L" (")) != NULL) *paren = 0;
        for (s = name;; part++) {
            wchar_t *amp = wcsstr(s, L" & ");
            if (amp) *amp = 0;
            if (!_wcsicmp(s, wface)) { found = 1; *index = part; break; }
            if (!amp) break;
            s = amp + 3;
        }
    }
    RegCloseKey(k);
    if (!found) return 0;
    if (data[0] == L'/') { wcscpy_s(out, n, L"\\\\?\\unix"); wcscat_s(out, n, data); }   /* a host path (Wine) */
    else if (wcschr(data, L'\\') || wcschr(data, L':')) wcscpy_s(out, n, data);
    else fonts_dir_w(out, n, data);
    return 1;
}

/* the font GDI gives for a face name (any font Wine or Windows loaded), the whole collection when it is
 * one, *index = the face GDI picked (by its 'name' table) */
static uint8_t *gdi_font_data(const char *face, uint32_t *n, int *index)
{
    LOGFONTW lf;
    HDC dc;
    HFONT f, old;
    DWORD sz;
    uint8_t *d = NULL;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = -32;
    lf.lfCharSet = DEFAULT_CHARSET;
    if (!MultiByteToWideChar(CP_UTF8, 0, face, -1, lf.lfFaceName, LF_FACESIZE)) return NULL;
    if (!(dc = CreateCompatibleDC(NULL))) return NULL;
    if (!(f = CreateFontIndirectW(&lf))) { DeleteDC(dc); return NULL; }
    old = (HFONT)SelectObject(dc, f);
    *index = 0;
    sz = GetFontData(dc, FONT_TAG_TTCF, 0, NULL, 0);
    if (sz != GDI_ERROR && sz > 12 && sz <= FONT_FILE_MAX) {   /* a collection: the whole file */
        if ((d = (uint8_t *)malloc(sz)) != NULL && GetFontData(dc, FONT_TAG_TTCF, 0, d, sz) == sz) {
            DWORD nl = GetFontData(dc, FONT_TAG_NAME, 0, NULL, 0);
            uint8_t *nm = nl != GDI_ERROR && nl && nl < (16u << 20) ? (uint8_t *)malloc(nl) : NULL;
            if (nm && GetFontData(dc, FONT_TAG_NAME, 0, nm, nl) == nl) {
                int k = fp_face_by_name(d, sz, nm, nl);
                if (k >= 0) *index = k;
            }
            free(nm);
        } else { free(d); d = NULL; }
    } else {
        sz = GetFontData(dc, 0, 0, NULL, 0);
        if (sz != GDI_ERROR && sz > 12 && sz <= FONT_FILE_MAX && (d = (uint8_t *)malloc(sz)) != NULL && GetFontData(dc, 0, 0, d, sz) != sz) { free(d); d = NULL; }
    }
    SelectObject(dc, old);
    DeleteObject(f);
    DeleteDC(dc);
    if (d) *n = sz;
    return d;
}

/* the game's Noto Sans CJK collection: a loose Bundle\<folder>\Noto Sans.ttc (the folder that sorts first by
 * bytes, as the game's own loose-file index picks), else out of the .mbundle the manifest names. Read only. */
static uint8_t *game_font_data(uint32_t *n)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH], best[MAX_PATH] = L"", bestDir[MAX_PATH] = L"", *slash;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    uint8_t *d = NULL, *m;
    uint32_t mn = 0;
    DWORD k = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!k || k >= MAX_PATH || !(slash = wcsrchr(dir, L'\\'))) return NULL;
    wcscpy_s(slash, MAX_PATH - (slash - dir), L"\\Bundle");
    swprintf_s(path, MAX_PATH, L"%s\\*", dir);
    if ((h = FindFirstFileW(path, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            wchar_t p[MAX_PATH];
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            swprintf_s(p, MAX_PATH, L"%s\\%s\\Noto Sans.ttc", dir, fd.cFileName);
            if (GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) continue;
            if (!best[0] || wcscmp(fd.cFileName, bestDir) < 0) { wcscpy_s(best, MAX_PATH, p); wcscpy_s(bestDir, MAX_PATH, fd.cFileName); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (best[0] && (d = read_file_w(best, 0, 0, n)) != NULL) return d;
    swprintf_s(path, MAX_PATH, L"%s\\Manifest.plist", dir);
    if ((m = read_file_w(path, 0, 0, &mn)) != NULL) {
        char bundle[96];
        uint64_t off = 0, size = 0;
        if (fp_manifest_find(m, mn, "Noto Sans.ttc", bundle, sizeof bundle, &off, &size) && size > 12 && size <= FONT_FILE_MAX) {
            wchar_t wb[96];
            if (MultiByteToWideChar(CP_UTF8, 0, bundle, -1, wb, 96)) {
                swprintf_s(path, MAX_PATH, L"%s\\%s", dir, wb);
                d = read_file_w(path, off, (uint32_t)size, n);
            }
        }
        free(m);
    }
    return d;
}

/* the game font's face for this PC: 0 JP, 1 KR, 2 SC, 3 TC (the order of the faces in Noto Sans.ttc) */
static int game_font_face(void)
{
    LANGID l = GetUserDefaultUILanguage();
    int sub = SUBLANGID(l);
    if (PRIMARYLANGID(l) == LANG_CHINESE)
        return sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU ? 3 : 2;
    return PRIMARYLANGID(l) == LANG_KOREAN ? 1 : 0;
}

enum { FK_FILE, FK_FACE, FK_GAME };
typedef struct { int kind; const char *a, *b; const ImWchar *when; } FontSrc;   /* when NULL = any character */

/* the source's font file, read once (worker thread or the first build; never while s_build runs elsewhere) */
static FontBlob *blob_get(const FontSrc *src)
{
    char key[64];
    FontBlob *b = NULL;
    FpFont ff;
    int i, idx = 0;
    snprintf(key, sizeof key, "%s%s", src->kind == FK_FILE ? "file:" : src->kind == FK_FACE ? "face:" : "game", src->a ? src->a : "");
    for (i = 0; i < s_blobCount; i++) if (!strcmp(s_blob[i].key, key)) { b = &s_blob[i]; break; }
    if (!b) {
        if (s_blobCount == FONT_BLOBS) return NULL;
        b = &s_blob[s_blobCount++];
        memset(b, 0, sizeof *b);
        strcpy_s(b->key, sizeof b->key, key);
    }
    if (b->state) return b->state == 1 ? b : NULL;
    if (src->kind == FK_FILE) {
        wchar_t w[64], path[MAX_PATH];
        const char *names[2] = { src->a, src->b };
        for (i = 0; i < 2 && !b->data; i++)
            if (names[i] && MultiByteToWideChar(CP_UTF8, 0, names[i], -1, w, 64)) { fonts_dir_w(path, MAX_PATH, w); b->data = read_file_w(path, 0, 0, &b->size); }
    } else if (src->kind == FK_FACE) {
        wchar_t path[MAX_PATH];
        if (reg_font_path(src->a, path, MAX_PATH, &idx)) b->data = read_file_w(path, 0, 0, &b->size);
        if (b->data && idx >= fp_face_count(b->data, b->size)) idx = 0;
        if (!b->data) b->data = gdi_font_data(src->a, &b->size, &idx);
    } else {
        b->data = game_font_data(&b->size);
        idx = game_font_face();
        if (b->data && idx >= fp_face_count(b->data, b->size)) idx = 0;
    }
    b->face = idx;
    if (b->data && !fp_open(&ff, b->data, b->size, idx)) { free(b->data); b->data = NULL; }
    for (i = 0; b->data && i < s_blobCount; i++) {   /* GDI substitutes a missing face: the same font twice is no use */
        FontBlob *o = &s_blob[i];
        if (o != b && o->state == 1 && o->size == b->size && o->face == b->face && !memcmp(o->data, b->data, b->size < 4096 ? b->size : 4096)) { free(b->data); b->data = NULL; }
    }
    b->state = b->data ? 1 : 2;
    return b->state == 1 ? b : NULL;
}

static int blobs_loaded(void)
{
    int i;
    for (i = 0; i < s_blobCount; i++) if (s_blob[i].state == 1) return 1;
    return 0;
}

static void blobs_free(void)   /* "not there" stays known */
{
    int i;
    for (i = 0; i < s_blobCount; i++)
        if (s_blob[i].state == 1) { free(s_blob[i].data); s_blob[i].data = NULL; s_blob[i].size = 0; s_blob[i].state = 0; }
}

/* ---- one atlas ---- */
typedef struct FontBuild {
    ImFontAtlas *atlas;
    float px;
    int scaled, nExtra, nWanted, nFonts, nNone, ms;
    uint32_t want[FP_WORDS];          /* the characters asked for (a snapshot of s_want) */
    uint32_t none[FP_WORDS];          /* in: known to be in no font; out: plus the ones no source had */
    ImVector<ImWchar> baseRanges, ranges[FONT_SRC_MAX];
    char used[200];                   /* the sources used, for the log */
    volatile LONG done;               /* 0 building, 1 done, 2 failed, 3 crashed (the atlas is leaked) */
} FontBuild;
static FontBuild *s_build;            /* the worker's (game thread owns the pointer) */
static FontBuild *s_firstBuild;       /* the first build's, kept until its inputs are freed */

static void used_add(FontBuild *b, const char *what)
{
    size_t n = strlen(b->used);
    if (n + strlen(what) + 3 < sizeof b->used) snprintf(b->used + n, sizeof b->used - n, "%s%s", n ? ", " : "", what);
}

static void font_build_run(FontBuild *b)
{
    static const ImWchar baseExtra[] = { 0x0100, 0x024F, 0x0370, 0x03FF, 0x2000, 0x206F, 0x20A0, 0x20CF, 0x2100, 0x214F, 0x2190, 0x21FF, 0 };
    static const ImWchar cjk[]    = { 0x2E80, 0x2FDF, 0x3000, 0x30FF, 0x3190, 0x31FF, 0x3200, 0x33FF, 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xF900, 0xFAFF, 0xFE30, 0xFE4F, 0xFF00, 0xFFEF, 0 };
    static const ImWchar cjkAll[] = { 0x1100, 0x11FF, 0x2000, 0x2BFF, 0x2E80, 0x9FFF, 0xA960, 0xA97F, 0xAC00, 0xD7FF, 0xF900, 0xFAFF, 0xFE30, 0xFE4F, 0xFF00, 0xFFEF, 0 };
    static const ImWchar hanzi[]  = { 0x3400, 0x4DBF, 0x4E00, 0x9FFF, 0xF900, 0xFAFF, 0 };
    static const ImWchar hangul[] = { 0x1100, 0x11FF, 0x3130, 0x318F, 0xA960, 0xA97F, 0xAC00, 0xD7FF, 0 };
    static const ImWchar thai[]   = { 0x0E00, 0x0EFF, 0x1780, 0x17FF, 0 };
    static const ImWchar indic[]  = { 0x0900, 0x0DFF, 0 };
    static const FontSrc baseSrc[] = {
        { FK_FILE, "segoeui.ttf", NULL, NULL }, { FK_FACE, "Segoe UI", NULL, NULL }, { FK_FACE, "Tahoma", NULL, NULL },
        { FK_FACE, "Arial", NULL, NULL }, { FK_FACE, "Lucida Grande", NULL, NULL }, { FK_GAME, NULL, NULL, NULL },
    };
    static const FontSrc mergeSrc[] = {
        { FK_GAME, NULL,           NULL,           cjkAll },   /* the game's Noto Sans CJK: on every install */
        { FK_FILE, "meiryo.ttc",   "msgothic.ttc", cjk    },
        { FK_FILE, "msyh.ttc",     "simsun.ttc",   hanzi  },
        { FK_FILE, "msjh.ttc",     "mingliub.ttc", hanzi  },
        { FK_FILE, "malgun.ttf",   "gulim.ttc",    hangul },
        { FK_FILE, "LeelawUI.ttf", "leelawad.ttf", thai   },
        { FK_FILE, "Nirmala.ttf",  "mangal.ttf",   indic  },
        { FK_FILE, "seguisym.ttf", NULL,           NULL   },
        { FK_FACE, "Hiragino Sans",             NULL, cjk    },   /* macOS fonts as CrossOver / Wine show them */
        { FK_FACE, "Hiragino Kaku Gothic ProN", NULL, cjk    },
        { FK_FACE, "PingFang SC",               NULL, cjk    },
        { FK_FACE, "PingFang TC",               NULL, cjk    },
        { FK_FACE, "Apple SD Gothic Neo",       NULL, hangul },
        { FK_FACE, "Noto Sans CJK JP",          NULL, cjkAll },   /* Linux prefixes */
        { FK_FACE, "Source Han Sans",           NULL, cjkAll },
        { FK_FACE, "WenQuanYi Micro Hei",       NULL, cjkAll },
        { FK_FACE, "WenQuanYi Zen Hei",         NULL, cjkAll },
        { FK_FACE, "Droid Sans Fallback",       NULL, cjkAll },
        { FK_FACE, "Thonburi",                  NULL, thai   },
        { FK_FACE, "Tahoma",                    NULL, NULL   },   /* Wine's own */
        { FK_FACE, "Arial Unicode MS",          NULL, NULL   },
        { FK_FACE, "DejaVu Sans",               NULL, NULL   },
        { FK_FACE, "Apple Symbols",             NULL, NULL   },
        { FK_FACE, "Segoe UI Symbol",           NULL, NULL   },
    };
    ImFontGlyphRangesBuilder bb;
    ImFontAtlas *a;
    FontBlob *base = NULL;
    uint16_t *ext;
    uint8_t *covered;
    int i, k, budget, left;
    float mergePx;
    DWORD t0 = GetTickCount();
    unsigned char *pix;
    int tw, th;

    a = b->atlas = IM_NEW(ImFontAtlas)();
    bb.AddRanges(a->GetGlyphRangesDefault());
    bb.AddRanges(a->GetGlyphRangesCyrillic());
    bb.AddRanges(baseExtra);
    bb.BuildRanges(&b->baseRanges);
    budget = fp_glyph_budget(b->px, s_maxTex);
    ext = (uint16_t *)malloc(sizeof(uint16_t) * (budget > 0 ? budget : 1));
    covered = (uint8_t *)calloc(budget > 0 ? budget : 1, 1);
    if (!ext || !covered) { free(ext); free(covered); InterlockedExchange(&b->done, 2); return; }
    b->nWanted = fp_extras(b->want, b->none, (const uint16_t *)b->baseRanges.Data, ext, budget, &b->nExtra);
    for (i = 0; i < (int)(sizeof baseSrc / sizeof baseSrc[0]) && !base; i++) {   /* the base: a font with Latin */
        FontBlob *f = blob_get(&baseSrc[i]);
        FpFont ff;
        ImFontConfig cfg;
        if (!f || !fp_open(&ff, f->data, f->size, f->face) || !fp_has(&ff, 'A') || !fp_has(&ff, 'a') || !fp_has(&ff, '0')) continue;
        cfg.FontDataOwnedByAtlas = false;   /* ImGui copies it; the copy goes with the build's inputs */
        cfg.FontNo = f->face;
        if (a->AddFontFromMemoryTTF(f->data, (int)f->size, b->px, &cfg, b->baseRanges.Data)) { base = f; used_add(b, f->key); }
    }
    if (!base) { a->AddFontDefault(); b->scaled = 1; used_add(b, "built-in"); }
    mergePx = b->scaled ? 13.0f : b->px;   /* the built-in font is scaled by FontGlobalScale: so are its merges */

    left = b->nExtra;
    for (k = -1; left > 0 && k < (int)(sizeof mergeSrc / sizeof mergeSrc[0]) && k + 1 < FONT_SRC_MAX; k++) {
        const FontSrc *src = k < 0 ? NULL : &mergeSrc[k];
        ImFontGlyphRangesBuilder rb;
        FontBlob *f;
        FpFont ff;
        int got = 0, j;
        if (k < 0 && !base) continue;       /* first the base font itself, for anything */
        if (src) {                          /* read it only when one of its scripts is still missing */
            for (j = 0; j < b->nExtra && !got; j++) got = !covered[j] && (!src->when || fp_in_ranges(ext[j], (const uint16_t *)src->when));
            if (!got) continue;
            got = 0;
        }
        f = src ? blob_get(src) : base;
        if (!f || !fp_open(&ff, f->data, f->size, f->face)) continue;
        for (j = 0; j < b->nExtra; j++) {
            if (covered[j] || (src && src->when && !fp_in_ranges(ext[j], (const uint16_t *)src->when)) || !fp_has(&ff, ext[j])) continue;
            covered[j] = 1; rb.AddChar((ImWchar)ext[j]); got++; left--;
        }
        if (!got) continue;
        rb.BuildRanges(&b->ranges[k + 1]);
        {
            ImFontConfig cfg;
            cfg.MergeMode = true;
            cfg.OversampleH = 1;
            cfg.OversampleV = 1;
            cfg.PixelSnapH = true;
            cfg.FontDataOwnedByAtlas = false;
            cfg.FontNo = f->face;
            if (a->AddFontFromMemoryTTF(f->data, (int)f->size, mergePx, &cfg, b->ranges[k + 1].Data)) { b->nFonts++; if (src) used_add(b, f->key); }
        }
    }
    for (i = 0; i < b->nExtra; i++)
        if (!covered[i]) { b->none[ext[i] >> 5] |= 1u << (ext[i] & 31); b->nNone++; }
    free(ext);
    free(covered);
    if (!a->Build() || a->TexWidth > s_maxTex || a->TexHeight > s_maxTex) { InterlockedExchange(&b->done, 2); return; }
    a->GetTexDataAsRGBA32(&pix, &tw, &th);   /* the RGBA copy here, not on the game thread */
    b->ms = (int)(GetTickCount() - t0);
    InterlockedExchange(&b->done, 1);
}

static DWORD WINAPI font_thread(void *p)
{
    FontBuild *b = (FontBuild *)p;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    __try { font_build_run(b); }
    __except (EXCEPTION_EXECUTE_HANDLER) { InterlockedExchange(&b->done, 3); }   /* a broken font file: keep the atlas we have */
    return 0;
}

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

static FontBuild *font_build_new(void)
{
    FontBuild *b = IM_NEW(FontBuild)();
    int i;
    b->px = s_fontPx;
    InterlockedExchange(&s_fontDirty, 0);   /* characters noted from now on start the next one */
    for (i = 0; i < FP_WORDS; i++) { b->want[i] = (uint32_t)s_want[i]; b->none[i] = s_none[i]; }
    return b;
}

/* the build's atlas becomes io.Fonts; upload = the GL objects exist (between frames), else the backend's
 * first NewFrame uploads it */
static void font_take(FontBuild *b, int upload)
{
    ImGuiIO &io = ImGui::GetIO();
    ImFontAtlas *old = io.Fonts;
    int i, c;
    if (upload) ImGui_ImplOpenGL3_DestroyFontsTexture();
    io.Fonts = b->atlas;
    b->atlas = NULL;
    s_fontScaled = b->scaled;
    io.FontGlobalScale = s_fontScaled ? s_fontPx / 13.0f : 1.0f;
    if (upload) {
        ImGui_ImplOpenGL3_CreateFontsTexture();
        free_font_inputs();   /* the font copies and the CPU texture: the GL texture has it */
    }
    if (old) IM_DELETE(old);
    for (i = 0; i < FP_WORDS; i++) { s_have[i] |= b->want[i]; s_none[i] = b->none[i]; }   /* tried: never rebuilt for a glyph no font has */
    for (i = 0; i + 1 < b->baseRanges.Size && b->baseRanges[i]; i += 2)   /* the base ranges never trigger a rebuild */
        for (c = b->baseRanges[i]; c <= b->baseRanges[i + 1]; c++) s_have[c >> 5] |= 1u << (c & 31);
    s_lastBuild = GetTickCount() | 1;
    mp_log("overlay: font atlas %d px, %dx%d, %d extra characters (%d wanted, %d in no font) from %d more fonts in %d ms; %s",
           (int)s_fontPx, io.Fonts->TexWidth, io.Fonts->TexHeight, b->nExtra - b->nNone, b->nWanted, b->nNone, b->nFonts, b->ms, b->used);
}

static void font_drop(FontBuild *b)
{
    if (b->atlas && b->done != 3) IM_DELETE(b->atlas);   /* a crashed build's atlas may be half made: leaked */
    IM_DELETE(b);
}

/* the first atlas, on the game thread before the first frame */
static void fonts_first(void)
{
    FontBuild *b = font_build_new();
    font_build_run(b);
    if (b->done != 1) {   /* only a GL limit below the base font could do this */
        mp_log("overlay: font atlas failed; the built-in font is used");
        if (b->atlas) IM_DELETE(b->atlas);
        b->atlas = IM_NEW(ImFontAtlas)();
        b->atlas->AddFontDefault();
        b->atlas->Build();
        b->scaled = 1;
    }
    font_take(b, 0);
    s_fontFreePending = 2;   /* counted down by swap_hook: freed one frame after the upload */
    s_firstBuild = b;
}

/* between frames (swap_hook, before NewFrame): install a finished atlas, start the next one when the
 * size changed or new characters settled, free the font files when no rebuild came for a while */
static void fonts_frame(void)
{
    DWORD now = GetTickCount();
    if (s_build) {
        LONG d = s_build->done;
        if (!d) return;
        if (d == 1 && s_build->px == s_fontPx) font_take(s_build, 1);
        else {
            if (d == 1) s_fontResize = 1;   /* made for the old size */
            else {   /* failed: its characters count as tried, or every frame would try again */
                int i;
                for (i = 0; i < FP_WORDS; i++) s_have[i] |= s_build->want[i];
                mp_log("overlay: font atlas rebuild %s; the characters added since stay '?'", d == 3 ? "crashed in a font file" : "failed (texture limit)");
            }
            s_lastBuild = now | 1;
        }
        font_drop(s_build);
        s_build = NULL;
    }
    if (s_fontResize || fp_rebuild_due(now, (uint32_t)s_fontDirty, (uint32_t)s_lastNote, s_lastBuild)) {
        FontBuild *b = font_build_new();
        HANDLE t;
        s_fontResize = 0;
        s_build = b;
        t = CreateThread(NULL, 0, font_thread, b, 0, NULL);
        if (t) CloseHandle(t);
        else font_thread(b);   /* no thread: build here */
        return;
    }
    if (s_lastBuild && now - s_lastBuild > FONT_KEEP_MS && blobs_loaded()) blobs_free();
}

/* ------------------------------------------------------------------ typing: the IME and paste
 * cjkchat (2026-10-23). The game switches the IME off for its window on every event pump:
 * EventLoop_PumpEvents (+0x3E9980) asks Input_NeedsTextInput (+0x322C00: the byte at +0x551D15, set to 1
 * by MageApplication_ctor through Input_SetMouseEnabled +0x324A50) and, with no MUTextField focused
 * (Input_GetActiveTextFocus +0x321960), calls SDL_StopTextInput (the call at +0x3E9B79; SDL_StartTextInput
 * at +0x3E9B38 and SDL_SetTextInputRect at +0x3E9B64 only for the game's own text fields). SDL 2.0.16's
 * Windows StopTextInput takes the window's input context away (ImmAssociateContext(hwnd, NULL)), so a
 * Japanese / Chinese / Korean IME could not even be switched on in the chat box: only directly typed
 * characters arrived. While a text field of ours has the keyboard (the chat box, a panel text field), the
 * hooked SDL_StopTextInput import does nothing, the window gets its default input context back
 * (ImmAssociateContextEx IACE_DEFAULT), and the WM_IME_* messages skip SDL's window procedure for
 * DefWindowProcW: the system IME (Microsoft IME, Pinyin, ...; under Wine / CrossOver the macOS input method
 * through winemac.drv) draws its own composition and candidate windows at ImGui's text cursor
 * (Platform_SetImeDataFn: ImmSetCompositionWindow, ImmSetCandidateWindow), and the committed text arrives as
 * WM_IME_CHAR -> WM_CHAR, which the Win32 backend gives ImGui as UTF-16. SDL's text input stays stopped, so
 * no SDL_TEXTINPUT reaches the game. When our field lets go, an open composition is cancelled and the
 * context taken away again, as the game's next pump would. (The game also sets SDL_IME_SHOW_UI = 1 in
 * Muteki_main, the call at +0x3EB8F7; SDL's own IME code is never active for the chat box, so it does not
 * matter here.) */
#pragma comment(lib, "imm32")
typedef void (*VoidFn)(void);
static VoidFn s_origStopText;
static int s_imeAssoc;                      /* we gave the window its input context back */
static ImGuiPlatformImeData s_imeData;      /* where ImGui's text cursor is */
static const char *(*s_origGetClip)(ImGuiContext *);
static int s_pasteBytes = -1, s_pasteChars = -1, s_pasteOneLine;   /* the field being drawn: room left (-1 = no limit) */

static void stop_text_hook(void)
{
    if (s_imeOn) return;   /* our field has the IME: the game's per-pump stop would take it away */
    s_origStopText();
}

static int ime_message(UINT m)
{
    return (m >= WM_IME_STARTCOMPOSITION && m <= WM_IME_COMPOSITION) || (m >= WM_IME_SETCONTEXT && m <= WM_IME_KEYUP);
}

static void ime_place(void)
{
    HIMC h;
    if (!s_imeOn || !s_hwnd || !s_imeData.WantVisible || !(h = ImmGetContext(s_hwnd))) return;
    {
        LONG x = (LONG)s_imeData.InputPos.x, y = (LONG)s_imeData.InputPos.y, lh = (LONG)(s_imeData.InputLineHeight + 0.5f);
        COMPOSITIONFORM cf;
        CANDIDATEFORM cand;
        memset(&cf, 0, sizeof cf);
        cf.dwStyle = CFS_FORCE_POSITION;
        cf.ptCurrentPos.x = x; cf.ptCurrentPos.y = y;
        ImmSetCompositionWindow(h, &cf);
        memset(&cand, 0, sizeof cand);
        cand.dwIndex = 0;
        cand.dwStyle = CFS_EXCLUDE;   /* below the line, or above it when there is no room (the box is low on the screen) */
        cand.ptCurrentPos.x = x; cand.ptCurrentPos.y = y + lh;
        cand.rcArea.left = x; cand.rcArea.top = y; cand.rcArea.right = x + lh; cand.rcArea.bottom = y + lh;
        ImmSetCandidateWindow(h, &cand);
    }
    ImmReleaseContext(s_hwnd, h);
}

static void ime_set_data(ImGuiContext *, ImGuiViewport *, ImGuiPlatformImeData *d)
{
    s_imeData = *d;
    ime_place();
}

/* swap_hook, before NewFrame: want = the chat box is open, or the panel's text field has the keyboard */
static void ime_frame(int want)
{
    HIMC h;
    if (want == (s_imeOn != 0) || !s_hwnd) return;
    if (want) {
        InterlockedExchange(&s_imeOn, 1);
        if ((h = ImmGetContext(s_hwnd)) != NULL) ImmReleaseContext(s_hwnd, h);
        else {   /* taken by the game's SDL_StopTextInput: give it back */
            static int logged;
            s_imeAssoc = ImmAssociateContextEx(s_hwnd, NULL, IACE_DEFAULT) != FALSE;
            if (!logged++) mp_log("overlay: IME: the game window had no input context; restored for the chat box (%s)", s_imeAssoc ? "ok" : "failed");
        }
        ime_place();
        return;
    }
    if ((h = ImmGetContext(s_hwnd)) != NULL) {   /* a word still being composed is not typed into the game */
        ImmNotifyIME(h, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        ImmReleaseContext(s_hwnd, h);
    }
    if (s_imeAssoc) ImmAssociateContext(s_hwnd, NULL);   /* as the game's next SDL_StopTextInput would */
    s_imeAssoc = 0;
    InterlockedExchange(&s_imeOn, 0);
}

/* Ctrl+V: ImGui 1.91 drops a paste that does not fit the buffer whole; cut it to the room left (whole
 * characters), and in a one-line field line breaks and tabs become spaces (ImGui would drop them and
 * join the words) */
static const char *clip_get(ImGuiContext *ctx)
{
    static ImVector<char> buf;
    const char *t = s_origGetClip ? s_origGetClip(ctx) : NULL;
    int i, o = 0, n;
    if (!t || (s_pasteBytes < 0 && !s_pasteOneLine)) return t;
    n = (int)strlen(t);
    buf.resize(n + 1);
    for (i = 0; i < n; i++) {
        char c = t[i];
        if (s_pasteOneLine && (c == '\r' || c == '\n' || c == '\t')) {
            if (c == '\r' && t[i + 1] == '\n') i++;
            c = ' ';
        }
        buf[o++] = c;
    }
    buf[o] = 0;
    if (s_pasteBytes >= 0) buf[fp_utf8_fit(buf.Data, s_pasteBytes, s_pasteChars)] = 0;
    return buf.Data;
}

/* the room the next text field has for a paste (bytes, characters; -1 = no limit) */
static void paste_room(const char *cur, int bytes, int chars, int oneLine)
{
    int used = cur ? (int)strlen(cur) : 0;
    s_pasteBytes = bytes < 0 ? -1 : bytes > used ? bytes - used : 0;
    s_pasteChars = chars < 0 ? -1 : chars > fp_utf8_chars(cur) ? chars - fp_utf8_chars(cur) : 0;
    s_pasteOneLine = oneLine;
}
static void paste_room_clear(void) { s_pasteBytes = -1; s_pasteChars = -1; s_pasteOneLine = 0; }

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
    {   /* cjkchat: the atlas cap, the IME position and the paste cut */
        typedef void (WINAPI *GetIntFn)(unsigned, int *);
        GetIntFn getInt = gl ? (GetIntFn)GetProcAddress(gl, "glGetIntegerv") : NULL;
        int maxTex = 0;
        ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
        if (getInt) getInt(0x0D33, &maxTex);   /* GL_MAX_TEXTURE_SIZE */
        if (maxTex >= 1024) s_maxTex = maxTex;
        pio.Platform_SetImeDataFn = ime_set_data;
        s_origGetClip = pio.Platform_GetClipboardTextFn;
        pio.Platform_GetClipboardTextFn = clip_get;
    }
    fonts_first();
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

/* "Gender" (charmodel.c, DESIGN.md section 6): male or female. A guest plays its own in the
 * host's world (switched now when it is there, else when it joins); the host keeps its save's. */
static void draw_gender_combo(int guest)
{
    static const char *const names[3] = { "As saved (new: the host's)", "Male", "Female" };
    int now = charmodel_gender_now(), pref = charmodel_gender_pref(), live = charmodel_gender_live(), i;
    if (!guest) {
        if (now < 0) return;
        ImGui::TextDisabled("Gender: %s (your save's)", now ? "Female" : "Male");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Each guest picks a gender for itself here.\nTo look like the other one, pick it under Model.");
        return;
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    if (ImGui::BeginCombo("Gender", live && now >= 0 ? names[1 + now] : pref >= 0 ? names[1 + pref] : "Your character's own")) {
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
    n = charmodel_outfit_count();
    if (n > 0) {
        int outfit = charmodel_outfit_get();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        if (ImGui::BeginCombo("Outfit", charmodel_outfit_name(outfit))) {
            for (i = 0; i < n; i++) {
                bool selected = i == outfit;
                if (ImGui::Selectable(charmodel_outfit_name(i), selected)) charmodel_outfit_set(i);
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Choose this character's outfit independently of your player's outfit.");
    }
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
        paste_room(s_chatBuf, CHAT_TEXT_BYTES - 1, CHAT_MAX_CHARS, 1);   /* cjkchat: a long paste is cut, not dropped */
        send = ImGui::InputTextWithHint("##chatline", "Say something (Enter sends, Escape cancels)", s_chatBuf, sizeof s_chatBuf,
                                        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit, chat_limit_cb);
        paste_room_clear();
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
    paste_room(buf, CHAT_TEXT_BYTES - 1, CHAT_MAX_CHARS, 1);   /* cjkchat */
    if (ImGui::InputText("##chatpanel", buf, sizeof buf, ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackEdit, chat_limit_cb)) {
        chat_send(buf); buf[0] = 0;
        ImGui::SetKeyboardFocusHere(-1);
    }
    paste_room_clear();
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
    paste_room(note, (int)sizeof note - 1, -1, 0);   /* cjkchat */
    ImGui::InputTextMultiline("##reportnote", note, sizeof note, ImVec2(fs * 28, ImGui::GetTextLineHeight() * 4.5f));
    paste_room_clear();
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
    natpanel_code_row();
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
        if (options_tip(i) && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", options_tip(i));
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
            if (options_tip(i) && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", options_tip(i));
        }
        savenag_draw();   /* netsave: host: the save reminder */
        if (joinauth_is_host()) {   /* joinapprove: the host's approval of new players ([mp] ask_join) */
            bool ask = joinauth_ask() != 0;
            if (ImGui::Checkbox("Ask before a new player joins", &ask)) joinauth_set_ask(ask);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("A player who has not joined during this run waits until you accept it (60 s, then it is declined).\n"
                                  "Players you let in once join again without asking until you close the game.");
            ImGui::TextDisabled(joinauth_has_password() ? "Session password: set (players need the same one)"
                                                        : "Session password: none (set one under Advanced in the launcher)");
        }
        ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Emotes")) {
        int n = emotes_count();
        ImGui::TextDisabled("Shown over your character; the other players see it. Ctrl+1..9: ! ? heart note sweat anger blush bulb ...");
        for (i = 0; i < n; i++) {
            if (i % 5) ImGui::SameLine();
            if (pad_emote_button(emotes_icon(i), emotes_name(i), ImGui::GetFontSize() * 6)) emotes_play(emotes_icon(i));   /* emoteicons: the picture */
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

/* joinapprove: the host's "X wants to join" prompt (joinauth.c; DESIGN.md section 3 "Join approval and the
 * session password"). Shown whenever a guest waits, F9 open or not, so a host in the middle of a fight sees
 * it without the game stopping; it takes no input until the panel is open (F9 or the controller's combo):
 * then Accept / Decline with the mouse, Y / N on the keyboard, or the controller's navigation. Nobody
 * answering declines it after 60 s (joinauth_tick). The oldest request shows first. */
static void draw_join_prompt(int panel)
{
    static unsigned s_focused;
    ImGuiIO &io = ImGui::GetIO();
    JoinPrompt p;
    ImGuiWindowFlags fl = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (!joinauth_prompt(&p)) { s_focused = 0; return; }
    overlay_note_text(p.name);
    if (!panel) fl |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.08f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.94f);
    if (panel && s_focused != p.serial) { ImGui::SetNextWindowFocus(); s_focused = p.serial; }   /* the controller's navigation lands here */
    if (!panel) s_focused = 0;
    if (!ImGui::Begin("Join request##joinauth", NULL, fl)) { ImGui::End(); return; }
    ImGui::Text("%s (%s) wants to join.", p.name, p.addr);
    if (p.more > 0) ImGui::TextDisabled("%d more waiting after this one.", p.more);
    if (panel) {
        bool keys = !io.WantTextInput;   /* not while typing in a text field (the chat tab) */
        if (ImGui::Button("Accept (Y)") || (keys && ImGui::IsKeyPressed(ImGuiKey_Y, false))) joinauth_prompt_answer(p.serial, 1);
        ImGui::SameLine();
        if (ImGui::Button("Decline (N)") || (keys && ImGui::IsKeyPressed(ImGuiKey_N, false))) joinauth_prompt_answer(p.serial, 0);
        ImGui::TextDisabled("Declined by itself in %d s.", p.secsLeft);
    } else
        ImGui::TextDisabled("Press F9 to answer (declined by itself in %d s).", p.secsLeft);
    ImGui::End();
}

/* apguard: the host's Archipelago session holds code this mod does not know (apsession.c). Shown like the
 * join prompt, F9 open or not; answered only with the panel open. Deny is the default and comes by itself
 * after 60 s: a host could use such code to run anything on this PC. */
static void draw_ap_prompt(int panel)
{
    static int s_focusedAp;
    ImGuiIO &io = ImGui::GetIO();
    int count = 0, secs = 0;
    char what[96];
    ImGuiWindowFlags fl = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (!apsession_prompt(&count, what, sizeof what, &secs)) { s_focusedAp = 0; return; }
    if (!panel) fl |= ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.22f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.96f);
    if (panel && !s_focusedAp) { ImGui::SetNextWindowFocus(); s_focusedAp = 1; }
    if (!panel) s_focusedAp = 0;
    if (!ImGui::Begin("Archipelago: unknown code##apguard", NULL, fl)) { ImGui::End(); return; }
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "The host's Archipelago session wants to change %d part%s of the game's code that this mod does not know.",
                       count, count == 1 ? "" : "s");
    ImGui::TextUnformatted("This can be used to run malware on your PC. Allow it only if you trust this host and its Archipelago version.");
    ImGui::TextDisabled("First one: %s", what);
    ImGui::PopTextWrapPos();
    if (panel) {
        if (ImGui::Button("Deny")) apsession_prompt_answer(0);
        ImGui::SameLine();
        if (ImGui::Button("Allow for this session")) apsession_prompt_answer(1);
        ImGui::TextDisabled("Denied by itself in %d s. The known Archipelago patches work either way.", secs);
    } else
        ImGui::TextDisabled("Press F9 to answer (denied by itself in %d s).", secs);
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
    if (s_ready) ime_frame(chat || (panel && ImGui::GetIO().WantTextInput));   /* cjkchat: our text field has the IME (also with nothing drawn) */
    input = s_open || s_chat;   /* ImGui is fed the window's messages (overlay_wndproc) */
    fresh = input && !s_hadInput;
    s_hadInput = input;
    if ((panel || chat || (!s_failed && (hud_wants_frame() || pad_wants_frame() || joinauth_prompt(NULL) || apsession_prompt(NULL, NULL, 0, NULL)))) && init_once()) {
        if (fresh) {
            /* fed again after a pause: a key released while nothing was fed (Shift let go after Enter,
             * a key held across the panel's close) would stay down in ImGui, and messages queued but
             * never processed would be replayed. Start from a clean keyboard. */
            ImGui::GetIO().ClearEventsQueue();
            ImGui::GetIO().ClearInputKeys();
        }
        if (s_fontFreePending && --s_fontFreePending == 0) {   /* the previous frame uploaded the first atlas */
            free_font_inputs();
            if (s_firstBuild) { font_drop(s_firstBuild); s_firstBuild = NULL; }
        } else if (!s_fontFreePending) {
            float px = target_px();
            if (px != s_fontPx) { apply_style(px); s_fontResize = 1; }   /* new size: restyle now, the atlas follows */
            fonts_frame();                                                /* cjkchat: batched, built off the game thread, installed here */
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
        draw_join_prompt(panel && !s_statsOnly);   /* joinapprove: a guest waits for the host's answer */
        draw_ap_prompt(panel && !s_statsOnly);     /* apguard: unknown Archipelago code waits for this player's answer */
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
    /* cjkchat: the game's per-pump SDL_StopTextInput (EventLoop_PumpEvents, the call at +0x3E9B79) must not
     * take the IME away from the chat box (fonts / typing above) */
    if (s_origSwap && s_origPoll) s_origStopText = (VoidFn)mp_hook_import("SDL2.dll", "SDL_StopTextInput", (void *)stop_text_hook);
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
