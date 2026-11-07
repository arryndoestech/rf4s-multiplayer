/* The launcher window (DESIGN.md section 3 "Launcher window"): what a player chose in rf4mp.ini [mp] by
 * hand before, in a small window shown when rf4mp.exe starts without a mode (launcher.c decides).
 *
 * Plain Win32 + GDI, no libraries and no resources but the manifest, so it runs the same under Wine: a
 * window class of its own that paints the header band, the field boxes and the button bar, with
 * standard EDIT / STATIC children and owner-drawn BUTTON children (mode cards, chips, the UPnP check,
 * the Advanced expander, the buttons). Everything newer than Windows 7 is looked up at run time and has
 * a fallback: GetDpiForWindow / AdjustWindowRectExForDpi (per-monitor DPI, else the system DPI),
 * DwmSetWindowAttribute (dark title bar, caption colour), the Segoe Fluent Icons / Segoe MDL2 Assets
 * glyphs (else GDI-drawn icons), Segoe UI (else the system message font, Tahoma under Wine).
 *
 * Only the fields the chosen mode uses show (lc_fields, offline-tested), and the window re-lays itself
 * out to fit them. The settings logic is launcher_cfg.h: this file only moves values between the
 * controls, the ini and the environment. Start writes the chosen mode's keys into rf4mp.ini (or, for an
 * extra guest game on this PC, only variables) and closes the window; launcher.c then starts RF4S.exe
 * as before, which inherits the variables. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "launcherui.h"
#include "launcher_cfg.h"

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

#define LUI_CLASS  L"RF4MPLauncher"
#define LUI_VIEW   L"RF4MPLauncherView"   /* the viewport (Ui.view) */
#define LUI_STYLE  (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN)
#define LUI_REGKEY L"Software\\rf4mp\\Launcher"   /* HKCU: the Advanced expander's state (not the ini) */

typedef struct {
    COLORREF bg, surface, field, hover, border, borderHot, text, muted;
    COLORREF accent, accentHot, accentDown, accentLine, onAccent, tint, header, onHeader, onHeaderMuted, bar;
} Pal;

typedef struct {
    const wchar_t *gameDir, *exeDir;
    const char *label;
    wchar_t ini[MAX_PATH];
    LcSettings saved;           /* as read from the ini when the window opened */
    LcSettings chosen;          /* filled by Start */
    int slotShown;              /* the extra-game choice the name / host fields were last adjusted for */
    int mode, gender, slot, upnp, ignorever, aptrust;   /* the owner-drawn controls' state */
    int fixLimit, fixTitle, fixMaze;           /* rf4mp.ini [fixes] frame_limiter / return_to_title_fix / maze_minimap_fix
                                                  (under Advanced in every mode; one set shared by all modes) */
    int advanced, advancedAtOpen;
    HWND wnd, hot;              /* hot: the owner-drawn control under the mouse */
    HWND view;                  /* the viewport: the strip between the header band and the button bar, parent of
                                   the cards, the fields, Advanced and the hint; scrolls when the window would be
                                   taller than the screen (Windows clips its children to it) */
    HWND mk;                    /* create_children: the parent the next control gets */
    int dpi, dark, hc, iconFont, placed, result, done;
    wchar_t face[LF_FACESIZE], iconFace[LF_FACESIZE];
    HFONT fTitle, fSub, fBody, fBold, fLabel, fSmall, fCard, fIcon;
    HBRUSH bBg, bPanel, bField;
    Pal c;
    RECT panel, boxHost, boxName, boxPort, boxRelay, boxPass;
    RECT buildText;                      /* the build label in the button bar (where Help was) */
    int panelOn, barTop;
    /* taller than the screen's work area: the viewport scrolls (layout); viewTop / viewBottom bound it in
       the window's client pixels, scrollY is its offset */
    int inContent, scrolling, scrollY, scrollMax, viewTop, viewBottom;
    HWND lastFocus;                      /* ui_loop: focus moves scroll the new control into view */
} Ui;

static Ui *s_ui;                /* for the button subclass */
static WNDPROC s_buttonProc;

#define S(v) MulDiv((v), u->dpi, 96)

static const wchar_t *const kModeTitle[3] = { L"Play so&lo", L"H&ost a game", L"&Join a game" };
static const wchar_t *const kModeDesc[3]  = { L"No multiplayer", L"Others join you",
                                              L"Enter the host's address or join code" };

static void ini_get(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n)
{
    GetPrivateProfileStringW(L"mp", key, def, out, (DWORD)n, ((Ui *)ctx)->ini);
}

/* A control by id: the button bar's and the scroll bar are the window's children, the rest the viewport's
 * (the scrolling strip between the header band and the button bar). */
static HWND item(Ui *u, int id)
{
    HWND c = GetDlgItem(u->wnd, id);
    return c || !u->view ? c : GetDlgItem(u->view, id);
}

/* ------------------------------------------------------------------ system: DPI, theme, fonts */

typedef UINT (WINAPI *GetDpiForWindowFn)(HWND);
typedef BOOL (WINAPI *AdjustForDpiFn)(LPRECT, DWORD, BOOL, DWORD, UINT);
typedef HRESULT (WINAPI *DwmSetAttrFn)(HWND, DWORD, LPCVOID, DWORD);

static int window_dpi(HWND w)
{
    static GetDpiForWindowFn fn;
    static int looked;
    HDC dc;
    int d;
    if (!looked) { looked = 1; fn = (GetDpiForWindowFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"); }
    if (fn && (d = (int)fn(w)) > 0) return d;
    dc = GetDC(w);
    d = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(w, dc);
    return d > 0 ? d : 96;
}

static void adjust_rect(RECT *r, int dpi)
{
    static AdjustForDpiFn fn;
    static int looked;
    if (!looked) { looked = 1; fn = (AdjustForDpiFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"); }
    if (!fn || !fn(r, LUI_STYLE, FALSE, 0, (UINT)dpi)) AdjustWindowRectEx(r, LUI_STYLE, FALSE, 0);
}

/* Windows 10+ "apps use dark mode"; missing (older Windows, Wine) = light. */
static int system_dark(void)
{
    DWORD v = 1, n = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &v, &n) != ERROR_SUCCESS) return 0;
    return v == 0;
}

static int high_contrast(void)
{
    HIGHCONTRASTW h;
    memset(&h, 0, sizeof h);
    h.cbSize = sizeof h;
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof h, &h, 0) && (h.dwFlags & HCF_HIGHCONTRASTON);
}

static void make_palette(Ui *u)
{
    Pal *p = &u->c;
    u->dark = system_dark();
    u->hc = high_contrast();
    if (u->hc) {   /* high contrast: the system's colours only */
        p->bg = p->surface = p->field = p->bar = p->tint = p->hover = GetSysColor(COLOR_WINDOW);
        p->text = p->muted = p->border = p->borderHot = GetSysColor(COLOR_WINDOWTEXT);
        p->accent = p->accentHot = p->accentDown = p->accentLine = p->header = GetSysColor(COLOR_HIGHLIGHT);
        p->onAccent = p->onHeader = p->onHeaderMuted = GetSysColor(COLOR_HIGHLIGHTTEXT);
    } else if (u->dark) {
        p->bg = RGB(30, 31, 34);       p->surface = RGB(43, 45, 49);   p->field = RGB(36, 37, 41);
        p->hover = RGB(54, 57, 62);    p->border = RGB(72, 76, 82);    p->borderHot = RGB(116, 122, 130);
        p->text = RGB(234, 236, 239);  p->muted = RGB(162, 168, 176);
        p->accent = RGB(44, 136, 88);  p->accentHot = RGB(54, 156, 102); p->accentDown = RGB(36, 116, 74);
        p->accentLine = RGB(94, 194, 140); p->onAccent = RGB(255, 255, 255); p->tint = RGB(34, 56, 44);
        p->header = RGB(22, 50, 36);   p->onHeader = RGB(255, 255, 255); p->onHeaderMuted = RGB(160, 196, 176);
        p->bar = RGB(37, 38, 42);
    } else {
        p->bg = RGB(247, 248, 250);    p->surface = RGB(255, 255, 255); p->field = RGB(255, 255, 255);
        p->hover = RGB(238, 241, 244); p->border = RGB(206, 211, 219); p->borderHot = RGB(146, 156, 168);
        p->text = RGB(26, 32, 40);     p->muted = RGB(90, 99, 112);
        p->accent = RGB(36, 122, 78);  p->accentHot = RGB(30, 106, 67); p->accentDown = RGB(24, 90, 57);
        p->accentLine = RGB(36, 122, 78); p->onAccent = RGB(255, 255, 255); p->tint = RGB(231, 243, 236);
        p->header = RGB(30, 74, 52);   p->onHeader = RGB(255, 255, 255); p->onHeaderMuted = RGB(186, 216, 198);
        p->bar = RGB(238, 240, 243);
    }
    if (u->bBg) DeleteObject(u->bBg);
    if (u->bPanel) DeleteObject(u->bPanel);
    if (u->bField) DeleteObject(u->bField);
    u->bBg = CreateSolidBrush(p->bg);
    u->bPanel = CreateSolidBrush(p->surface);
    u->bField = CreateSolidBrush(p->field);
}

/* The title bar: dark when the window is (Windows 10 20H1+: attribute 20, earlier builds 19), and on
 * Windows 11 the header band's colour, so the band continues the caption. Fails quietly elsewhere. */
static void title_bar_colours(Ui *u)
{
    static DwmSetAttrFn fn;
    static int looked;
    BOOL dark = u->dark && !u->hc;
    COLORREF cap = u->c.header, txt = u->c.onHeader, none = 0xFFFFFFFF;   /* DWMWA_COLOR_DEFAULT */
    if (!looked) {
        HMODULE m;
        looked = 1;
        m = LoadLibraryExW(L"dwmapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryW(L"dwmapi.dll");
        if (m) fn = (DwmSetAttrFn)GetProcAddress(m, "DwmSetWindowAttribute");
    }
    if (!fn) return;
    if (FAILED(fn(u->wnd, 20, &dark, sizeof dark))) fn(u->wnd, 19, &dark, sizeof dark);
    fn(u->wnd, 35, u->hc ? &none : &cap, sizeof cap);
    fn(u->wnd, 36, u->hc ? &none : &txt, sizeof txt);
}

static int CALLBACK font_found(const LOGFONTW *lf, const TEXTMETRICW *tm, DWORD type, LPARAM lp)
{
    (void)lf; (void)tm; (void)type;
    *(int *)lp = 1;
    return 0;
}

static int font_exists(const wchar_t *face)
{
    LOGFONTW lf;
    int found = 0;
    HDC dc = GetDC(NULL);
    memset(&lf, 0, sizeof lf);
    lf.lfCharSet = DEFAULT_CHARSET;
    lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
    EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
    ReleaseDC(NULL, dc);
    return found;
}

static void pick_faces(Ui *u)
{
    NONCLIENTMETRICSW ncm;
    if (font_exists(L"Segoe UI")) lstrcpynW(u->face, L"Segoe UI", LF_FACESIZE);
    else {
        memset(&ncm, 0, sizeof ncm);
        ncm.cbSize = sizeof ncm;
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0)) lstrcpynW(u->face, ncm.lfMessageFont.lfFaceName, LF_FACESIZE);
        else lstrcpynW(u->face, L"Tahoma", LF_FACESIZE);
    }
    u->iconFont = 1;
    if (font_exists(L"Segoe Fluent Icons")) lstrcpynW(u->iconFace, L"Segoe Fluent Icons", LF_FACESIZE);
    else if (font_exists(L"Segoe MDL2 Assets")) lstrcpynW(u->iconFace, L"Segoe MDL2 Assets", LF_FACESIZE);
    else u->iconFont = 0;
}

/* tenths: tenths of a point at the window's DPI; tenths < 0: -pixels at 96 DPI (the icon glyphs). */
static HFONT make_font(Ui *u, const wchar_t *face, int tenths, int weight)
{
    LOGFONTW lf;
    memset(&lf, 0, sizeof lf);
    lf.lfHeight = tenths < 0 ? -S(-tenths) : -MulDiv(tenths, u->dpi, 720);
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
    return CreateFontIndirectW(&lf);
}

static BOOL CALLBACK set_child_font(HWND c, LPARAM lp)
{
    Ui *u = (Ui *)lp;
    int id = GetDlgCtrlID(c);
    HFONT f = id == IDC_HINT ? u->fSmall
            : id == IDC_HOSTLBL || id == IDC_NAMELBL || id == IDC_GENDERLBL || id == IDC_RELAYLBL || id == IDC_PASSLBL
              || id == IDC_PORTLBL || id == IDC_SLOTLBL || id == IDC_FIXLBL ? u->fLabel : u->fBody;
    SendMessageW(c, WM_SETFONT, (WPARAM)f, FALSE);
    return TRUE;
}

static void make_fonts(Ui *u)
{
    HFONT *all[8];
    int i;
    all[0] = &u->fTitle; all[1] = &u->fSub; all[2] = &u->fBody; all[3] = &u->fBold;
    all[4] = &u->fLabel; all[5] = &u->fSmall; all[6] = &u->fCard; all[7] = &u->fIcon;
    for (i = 0; i < 8; i++) if (*all[i]) { DeleteObject(*all[i]); *all[i] = NULL; }
    u->fTitle = make_font(u, u->face, 150, FW_SEMIBOLD);
    u->fSub   = make_font(u, u->face, 90, FW_NORMAL);
    u->fBody  = make_font(u, u->face, 100, FW_NORMAL);
    u->fBold  = make_font(u, u->face, 100, FW_SEMIBOLD);
    u->fLabel = make_font(u, u->face, 90, FW_SEMIBOLD);
    u->fSmall = make_font(u, u->face, 90, FW_NORMAL);
    u->fCard  = make_font(u, u->face, 105, FW_SEMIBOLD);
    u->fIcon  = make_font(u, u->iconFont ? u->iconFace : u->face, -24, FW_NORMAL);
    EnumChildWindows(u->wnd, set_child_font, (LPARAM)u);
}

static int line_height(HFONT f)
{
    TEXTMETRICW tm;
    HDC dc = GetDC(NULL);
    HGDIOBJ o = SelectObject(dc, f);
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, o);
    ReleaseDC(NULL, dc);
    return tm.tmHeight;
}

/* w > 0: the wrapped height at that width; w == 0: the single-line width. */
static int text_extent(HFONT f, const wchar_t *t, int w, UINT flags)
{
    RECT r;
    HDC dc = GetDC(NULL);
    HGDIOBJ o = SelectObject(dc, f);
    SetRect(&r, 0, 0, w > 0 ? w : 10000, 0);
    DrawTextW(dc, t, -1, &r, DT_CALCRECT | flags | (w > 0 ? DT_WORDBREAK : DT_SINGLELINE));
    SelectObject(dc, o);
    ReleaseDC(NULL, dc);
    return w > 0 ? r.bottom - r.top : r.right - r.left;
}

/* ------------------------------------------------------------------ the values */

static void set_hint(Ui *u) { SetWindowTextW(item(u, IDC_HINT), lc_hint(u->mode, u->slot)); }

/* The controls as settings (no checks). */
static void gather(Ui *u, LcSettings *s)
{
    wchar_t num[16];
    *s = u->saved;
    s->mode = u->mode;
    GetWindowTextW(item(u, IDC_HOST), s->host, LC_HOST_CH);    lc_trim(s->host);
    GetWindowTextW(item(u, IDC_RELAY), s->relay, LC_RELAY_CH); lc_trim(s->relay);
    GetWindowTextW(item(u, IDC_NAME), s->name, LC_NAME_CH);    lc_trim(s->name);
    GetWindowTextW(item(u, IDC_PASS), s->password, LC_PASS_CH);   /* as typed */
    GetWindowTextW(item(u, IDC_PORT), num, 16);
    s->port = lc_parse_port(num);
    s->upnp = u->upnp;
    s->ignorever = u->ignorever;
    s->aptrust = u->aptrust;
    s->gender = u->gender;
    s->slot = s->mode == LC_JOIN ? u->slot : 1;
}

/* Switching the extra-game choice offers the .bat files' names and 127.0.0.1, and puts the saved values
 * back when switching to this PC's player, unless the player typed something else meanwhile. */
static void slot_changed(Ui *u)
{
    wchar_t name[LC_NAME_CH], host[LC_HOST_CH];
    int slot = u->slot, was = u->slotShown;
    if (slot == was) return;
    GetWindowTextW(item(u, IDC_NAME), name, LC_NAME_CH);
    GetWindowTextW(item(u, IDC_HOST), host, LC_HOST_CH);
    if (!wcscmp(name, was > 1 ? lc_slot_name(was) : u->saved.name))
        SetWindowTextW(item(u, IDC_NAME), slot > 1 ? lc_slot_name(slot) : u->saved.name);
    if (slot > 1 && !host[0]) SetWindowTextW(item(u, IDC_HOST), L"127.0.0.1");
    else if (slot == 1 && was > 1 && !wcscmp(host, L"127.0.0.1") && wcscmp(u->saved.host, L"127.0.0.1"))
        SetWindowTextW(item(u, IDC_HOST), u->saved.host);
    u->slotShown = slot;
}

/* A row of owner-drawn choices behaves as radio buttons: only the chosen one is a tab stop, the arrow
 * keys move within the row (IsDialogMessage) and focusing one chooses it. */
static void group_tabstop(Ui *u, int first, int n, int chosen)
{
    int i;
    for (i = 0; i < n; i++) {
        HWND c = item(u, first + i);
        LONG_PTR st = GetWindowLongPtrW(c, GWL_STYLE);
        st = i == chosen ? st | WS_TABSTOP : st & ~(LONG_PTR)WS_TABSTOP;
        SetWindowLongPtrW(c, GWL_STYLE, st);
        InvalidateRect(c, NULL, FALSE);
    }
}

static void refresh_group(Ui *u)
{
    group_tabstop(u, IDC_SOLO, 3, u->mode);
    group_tabstop(u, IDC_GENDER0, 2, u->gender == LC_FREY ? 1 : 0);   /* neither picked: Lest takes the tab stop */
    group_tabstop(u, IDC_SLOT1, 3, u->slot - 1);
}

/* ------------------------------------------------------------------ layout */

/* layout_content works in the window's client pixels; the viewport's children are placed relative to the
 * viewport (its top = viewTop) and moved up by the scroll offset. */
static int scroll_off(Ui *u) { return u->inContent ? u->viewTop + u->scrollY : 0; }

static void place(Ui *u, int id, int x, int y, int w, int h, int show)
{
    HWND c = item(u, id);
    if (!show) { ShowWindow(c, SW_HIDE); return; }
    y -= scroll_off(u);
    SetWindowPos(c, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

/* An edit inside its painted box, vertically centred, with padding. */
static void place_edit(Ui *u, int id, RECT *box, int x, int y, int w, int show)
{
    int boxH = S(34), lh = line_height(u->fBody) + S(2), off = scroll_off(u);
    SetRect(box, x, y - off, x + w, y - off + boxH);
    if (!show) { SetRectEmpty(box); ShowWindow(item(u, id), SW_HIDE); return; }
    place(u, id, x + S(10), y + (boxH - lh) / 2, w - S(20), lh, 1);
}

static int button_width(Ui *u, int id, HFONT f, int padX, int minW)
{
    wchar_t t[64];
    int w;
    GetWindowTextW(item(u, id), t, 64);
    w = text_extent(f, t, 0, 0) + 2 * padX;
    return w < minW ? minW : w;
}

/* The green header band: the title line with a margin above and below. */
static int header_height(Ui *u)
{
    return line_height(u->fTitle) + 2 * S(12);
}

typedef int (WINAPI *MetricsForDpiFn)(int, UINT);

static int scrollbar_width(Ui *u)
{
    static MetricsForDpiFn fn;
    static int looked;
    if (!looked) { looked = 1; fn = (MetricsForDpiFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetSystemMetricsForDpi"); }
    return fn ? fn(SM_CXVSCROLL, (UINT)u->dpi) : GetSystemMetrics(SM_CXVSCROLL);
}

/* The scroll bar beside the scrolling strip (inside the right padding, which is wider than the bar). */
static void place_scrollbar(Ui *u, int W, int contentEnd)
{
    HWND sb = item(u, IDC_VSCROLL);
    SCROLLINFO si;
    int sbw = scrollbar_width(u);
    if (!u->scrolling) { ShowWindow(sb, SW_HIDE); return; }
    SetWindowPos(sb, NULL, W - sbw, u->viewTop, sbw, u->viewBottom - u->viewTop, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    memset(&si, 0, sizeof si);
    si.cbSize = sizeof si;
    si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin = 0;
    si.nMax = contentEnd - u->viewTop - 1;
    si.nPage = (UINT)(u->viewBottom - u->viewTop);
    si.nPos = u->scrollY;
    SetScrollInfo(sb, SB_CTL, &si, TRUE);
}

/* The part under the header band: the cards, the fields, Advanced and the hint. y is in unscrolled
 * client pixels; place / place_edit apply the scroll offset and the clip. Returns where it ends. */
static int layout_content(Ui *u, unsigned f)
{
    int W = S(560), pad = S(24), cw = W - 2 * pad, boxH = S(34), lblH = line_height(u->fLabel), lblGap = S(6);
    int rowGap = S(16), cardGap = S(10), cardW = (cw - 2 * cardGap) / 3, cardH, descH = 0, y, i, x, colW, hintH;

    y = header_height(u) + S(20);   /* the header band */
    for (i = 0; i < 3; i++) {
        int h = text_extent(u->fSmall, kModeDesc[i], cardW - 2 * S(14), DT_NOPREFIX);
        if (h > descH) descH = h;
    }
    cardH = S(14) + S(26) + S(10) + line_height(u->fCard) + S(2) + descH + S(14);
    for (i = 0; i < 3; i++) place(u, IDC_SOLO + i, pad + i * (cardW + cardGap), y, cardW, cardH, 1);
    y += cardH + S(20);

    /* host's address */
    place(u, IDC_HOSTLBL, pad, y, cw, lblH, f & LCF_HOST);
    place_edit(u, IDC_HOST, &u->boxHost, pad, y + lblH + lblGap, cw - S(84) - S(8), f & LCF_HOST);
    place(u, IDC_PASTE, pad + cw - S(84), y + lblH + lblGap, S(84), boxH, f & LCF_HOST);
    if (f & LCF_HOST) y += lblH + lblGap + boxH + rowGap;

    /* name and character, side by side */
    colW = (cw - S(16)) / 2;
    place(u, IDC_NAMELBL, pad, y, colW, lblH, f & LCF_NAME);
    place_edit(u, IDC_NAME, &u->boxName, pad, y + lblH + lblGap, colW, f & LCF_NAME);
    x = pad + colW + S(16);
    place(u, IDC_GENDERLBL, x, y, colW, lblH, f & LCF_GENDER);
    for (i = 0; i < 2; i++) {
        int chipW = (colW - S(6)) / 2;
        place(u, IDC_GENDER0 + i, x + i * (chipW + S(6)), y + lblH + lblGap, chipW, boxH, f & LCF_GENDER);
    }
    if (f & (LCF_NAME | LCF_GENDER)) y += lblH + lblGap + boxH + rowGap;

    /* Advanced: the expander, and its panel when open */
    place(u, IDC_ADVANCED, pad, y, cw, S(28), f & LCF_ADVANCED);
    u->panelOn = 0;
    if (f & LCF_ADVANCED) {
        y += S(28) + S(8);
        if (u->advanced) {
            int ix = pad + S(14), iw = cw - 2 * S(14), iy = y + S(14);
            u->panelOn = 1;
            place(u, IDC_RELAYLBL, ix, iy, iw, lblH, f & LCF_RELAY);
            place_edit(u, IDC_RELAY, &u->boxRelay, ix, iy + lblH + lblGap, iw, f & LCF_RELAY);
            if (f & LCF_RELAY) iy += lblH + lblGap + boxH + S(12);
            place(u, IDC_PASSLBL, ix, iy, iw, lblH, f & LCF_PASSWORD);   /* joinapprove */
            place_edit(u, IDC_PASS, &u->boxPass, ix, iy + lblH + lblGap, iw, f & LCF_PASSWORD);
            if (f & LCF_PASSWORD) iy += lblH + lblGap + boxH + S(12);
            place(u, IDC_PORTLBL, ix, iy, S(110), lblH, f & LCF_PORT);
            place_edit(u, IDC_PORT, &u->boxPort, ix, iy + lblH + lblGap, S(110), f & LCF_PORT);
            place(u, IDC_UPNP, ix + S(110) + S(18), iy + lblH + lblGap, iw - S(110) - S(18), boxH, f & LCF_UPNP);
            if (f & (LCF_PORT | LCF_UPNP)) iy += lblH + lblGap + boxH + S(12);
            place(u, IDC_IGNOREVER, ix, iy, iw, boxH, f & LCF_IGNOREVER);
            if (f & LCF_IGNOREVER) iy += boxH + S(12);
            place(u, IDC_APTRUST, ix, iy, iw, boxH, f & LCF_APTRUST);
            if (f & LCF_APTRUST) iy += boxH + S(12);
            place(u, IDC_SLOTLBL, ix, iy, iw, lblH, f & LCF_SLOT);
            for (i = 0; i < 3; i++) {
                int chipW = (iw - 2 * S(6)) / 3;
                place(u, IDC_SLOT1 + i, ix + i * (chipW + S(6)), iy + lblH + lblGap, chipW, boxH, f & LCF_SLOT);
            }
            if (f & LCF_SLOT) iy += lblH + lblGap + boxH + S(12);
            /* the game fixes (fixes.c; rf4mp.ini [fixes]): every mode, one shared set of check boxes */
            place(u, IDC_FIXLBL, ix, iy, iw, lblH, f & LCF_FIXES);
            place(u, IDC_FIXLIMIT, ix, iy + lblH + lblGap, iw, boxH, f & LCF_FIXES);
            place(u, IDC_FIXTITLE, ix, iy + lblH + lblGap + boxH + S(4), iw, boxH, f & LCF_FIXES);
            place(u, IDC_FIXMAZE, ix, iy + lblH + lblGap + 2 * (boxH + S(4)), iw, boxH, f & LCF_FIXES);
            if (f & LCF_FIXES) iy += lblH + lblGap + 3 * boxH + 2 * S(4) + S(12);
            SetRect(&u->panel, pad, y - scroll_off(u), pad + cw, iy - S(12) + S(14) - scroll_off(u));
            y = iy - S(12) + S(14) + rowGap;
        } else y += S(4);
    }
    if (!u->panelOn) {
        static const int under[] = { IDC_RELAYLBL, IDC_PASSLBL, IDC_PORTLBL, IDC_UPNP, IDC_IGNOREVER, IDC_APTRUST, IDC_SLOTLBL, IDC_SLOT1, IDC_SLOT1 + 1, IDC_SLOT1 + 2,
                                     IDC_FIXLBL, IDC_FIXLIMIT, IDC_FIXTITLE, IDC_FIXMAZE };
        for (i = 0; i < (int)(sizeof under / sizeof *under); i++) ShowWindow(item(u, under[i]), SW_HIDE);
        ShowWindow(item(u, IDC_RELAY), SW_HIDE); ShowWindow(item(u, IDC_PORT), SW_HIDE); ShowWindow(item(u, IDC_PASS), SW_HIDE);
        SetRectEmpty(&u->boxRelay); SetRectEmpty(&u->boxPort); SetRectEmpty(&u->boxPass); SetRectEmpty(&u->panel);
    }

    /* the hint, then the button bar */
    {
        wchar_t hint[512];
        GetWindowTextW(item(u, IDC_HINT), hint, 512);
        hintH = hint[0] ? text_extent(u->fSmall, hint, cw, DT_NOPREFIX) : 0;
    }
    place(u, IDC_HINT, pad, y, cw, hintH, hintH > 0);   /* an empty hint (solo) takes no room */
    if (hintH > 0) y += hintH + S(20);
    return y;
}

static void layout(Ui *u)
{
    unsigned f = lc_fields(u->mode, u->advanced);
    int W = S(560), pad = S(24), boxH = S(34), barH = S(16) + boxH + S(16), y, x, contentEnd, maxH;
    int wStart, wQuit, wLogs, wRep, H;
    RECT r, wa, cur;
    MONITORINFO mi;
    HWND fo;
    SendMessageW(u->wnd, WM_SETREDRAW, FALSE, 0);

    /* the screen: the window may not be taller than the monitor's work area */
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(u->wnd, MONITOR_DEFAULTTONEAREST), &mi);
    wa = mi.rcWork;
    SetRect(&r, 0, 0, W, 0);
    adjust_rect(&r, u->dpi);
    maxH = (wa.bottom - wa.top) - (r.bottom - r.top);

    /* the viewport (cards, fields, Advanced, hint) under the header band; when it and the button bar
     * would be taller than the screen allows, the viewport gets the height that is left and scrolls */
    u->viewTop = header_height(u);
    u->inContent = 1;
    contentEnd = layout_content(u, f);   /* the natural height (independent of the offset) */
    if (contentEnd + barH > maxH && maxH - barH > u->viewTop + S(80)) {
        u->scrolling = 1;
        u->viewBottom = maxH - barH;
        u->scrollMax = contentEnd - u->viewBottom;
        if (u->scrollY > u->scrollMax) u->scrollY = u->scrollMax;
        if (u->scrollY < 0) u->scrollY = 0;
    } else {
        u->scrolling = 0;
        u->scrollY = u->scrollMax = 0;
        u->viewBottom = contentEnd;
    }
    layout_content(u, f);                /* again, with the offset that holds now */
    u->inContent = 0;
    SetWindowPos(u->view, NULL, 0, u->viewTop, W - (u->scrolling ? scrollbar_width(u) : 0), u->viewBottom - u->viewTop,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    place_scrollbar(u, W, contentEnd);
    y = u->viewBottom;

    /* the button bar */
    u->barTop = y;
    wStart = button_width(u, IDOK, u->fBold, S(24), S(112));
    wQuit = button_width(u, IDCANCEL, u->fBody, S(20), S(84));
    wLogs = button_width(u, IDC_LOGS, u->fBody, S(12), 0);
    wRep = button_width(u, IDC_REPORT, u->fBody, S(12), 0);
    x = pad - S(12);   /* the ghost buttons' text lines up with the fields */
    place(u, IDC_LOGS, x, y + S(16), wLogs, boxH, 1);   x += wLogs + S(2);
    place(u, IDC_REPORT, x, y + S(16), wRep, boxH, 1);  x += wRep + S(4);
    SetRect(&u->buildText, x, y + S(16), W - pad - wStart - S(8) - wQuit - S(4), y + S(16) + boxH);   /* the build label */
    place(u, IDOK, W - pad - wStart, y + S(16), wStart, boxH, 1);
    place(u, IDCANCEL, W - pad - wStart - S(8) - wQuit, y + S(16), wQuit, boxH, 1);
    H = y + barH;

    /* the window around that client area: kept where it is, or centred the first time; kept on screen */
    SetRect(&r, 0, 0, W, H);
    adjust_rect(&r, u->dpi);
    GetWindowRect(u->wnd, &cur);
    {
        int ww = r.right - r.left, wh = r.bottom - r.top;
        int px = u->placed ? cur.left : wa.left + (wa.right - wa.left - ww) / 2;
        int py = u->placed ? cur.top : wa.top + (wa.bottom - wa.top - wh) / 2;
        if (py + wh > wa.bottom) py = wa.bottom - wh;
        if (py < wa.top) py = wa.top;
        SetWindowPos(u->wnd, NULL, px, py, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
        u->placed = 1;
    }
    SendMessageW(u->wnd, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(u->wnd, NULL, NULL, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
    fo = GetFocus();
    if (fo && fo != u->wnd && !IsWindowVisible(fo))
        SetFocus(item(u, (f & LCF_ADVANCED) ? IDC_ADVANCED : IDC_SOLO + u->mode));
}

/* ------------------------------------------------------------------ scrolling */

static void scroll_to(Ui *u, int pos)
{
    if (!u->scrolling) return;
    if (pos > u->scrollMax) pos = u->scrollMax;
    if (pos < 0) pos = 0;
    if (pos == u->scrollY) return;
    u->scrollY = pos;
    layout(u);
}

/* A control of the scrolling strip that took the focus (Tab, a mnemonic, a click on its visible part)
 * is scrolled fully into view. */
static void scroll_into_view(Ui *u, HWND c)
{
    RECT wr;
    int m = S(12), h = u->viewBottom - u->viewTop;
    if (!u->scrolling || !c || GetParent(c) != u->view) return;   /* only the viewport's controls scroll */
    GetWindowRect(c, &wr);
    MapWindowPoints(NULL, u->view, (POINT *)&wr, 2);
    if (wr.top < m) scroll_to(u, u->scrollY - (m - wr.top));
    else if (wr.bottom > h - m) scroll_to(u, u->scrollY + (wr.bottom - (h - m)));
}

typedef HRESULT (WINAPI *SetThemeFn)(HWND, LPCWSTR, LPCWSTR);

/* The scroll bar in the window's colours: Windows 10+ dark scroll bars when the window is dark. */
static void scrollbar_theme(Ui *u)
{
    static SetThemeFn fn;
    static int looked;
    if (!looked) {
        HMODULE m;
        looked = 1;
        m = LoadLibraryExW(L"uxtheme.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) m = LoadLibraryW(L"uxtheme.dll");
        if (m) fn = (SetThemeFn)GetProcAddress(m, "SetWindowTheme");
    }
    if (fn) fn(item(u, IDC_VSCROLL), u->dark && !u->hc ? L"DarkMode_Explorer" : NULL, NULL);
}

/* ------------------------------------------------------------------ painting */

static void round_rect(HDC dc, const RECT *r, COLORREF fill, COLORREF line, int lineW, int radius)
{
    HPEN pen = CreatePen(PS_INSIDEFRAME, lineW, line);
    HBRUSH br = CreateSolidBrush(fill);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, br);
    RoundRect(dc, r->left, r->top, r->right, r->bottom, 2 * radius, 2 * radius);
    SelectObject(dc, op); SelectObject(dc, ob);
    DeleteObject(pen); DeleteObject(br);
}

static void fill_rect(HDC dc, const RECT *r, COLORREF c)
{
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, r, b);
    DeleteObject(b);
}

static void draw_text(HDC dc, HFONT f, COLORREF c, const wchar_t *t, RECT *r, UINT flags)
{
    HGDIOBJ o = SelectObject(dc, f);
    SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, t, -1, r, flags);
    SelectObject(dc, o);
}

static void paint(Ui *u)
{
    PAINTSTRUCT ps;
    RECT cr, r;
    HDC dc = BeginPaint(u->wnd, &ps), mem;
    HBITMAP bmp;
    HGDIOBJ ob;
    wchar_t sub[160];
    int lh;
    GetClientRect(u->wnd, &cr);
    mem = CreateCompatibleDC(dc);
    bmp = CreateCompatibleBitmap(dc, cr.right, cr.bottom);
    ob = SelectObject(mem, bmp);
    fill_rect(mem, &cr, u->c.bg);

    /* the header band: the mod's name (the build is in the button bar) */
    lh = header_height(u);
    SetRect(&r, 0, 0, cr.right, lh);
    fill_rect(mem, &r, u->c.header);
    SetRect(&r, S(24), 0, cr.right - S(24), lh);
    draw_text(mem, u->fTitle, u->c.onHeader, L"Rune Factory 4 Special - Online Co-op", &r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);

    /* the button bar */
    SetRect(&r, 0, u->barTop, cr.right, cr.bottom);
    fill_rect(mem, &r, u->c.bar);
    SetRect(&r, 0, u->barTop, cr.right, u->barTop + 1);
    fill_rect(mem, &r, u->c.border);
    if (u->buildText.right > u->buildText.left) {   /* the build, where the Help button was */
        _snwprintf(sub, 159, L"build %S", u->label && u->label[0] ? u->label : "unknown");
        sub[159] = 0;
        draw_text(mem, u->fSmall, u->c.muted, sub, &u->buildText, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    BitBlt(dc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(u->wnd, &ps);
}

/* The viewport: its background, the Advanced panel and the edit boxes (an accent border on the focused
 * one), in viewport pixels (layout_content's rects are moved there by place_edit / the panel's SetRect). */
static void paint_view(Ui *u)
{
    PAINTSTRUCT ps;
    RECT cr;
    HDC dc = BeginPaint(u->view, &ps), mem;
    HBITMAP bmp;
    HGDIOBJ ob;
    HWND fo = GetFocus();
    RECT *boxes[5];
    int ids[5], i;
    GetClientRect(u->view, &cr);
    mem = CreateCompatibleDC(dc);
    bmp = CreateCompatibleBitmap(dc, cr.right > 0 ? cr.right : 1, cr.bottom > 0 ? cr.bottom : 1);
    ob = SelectObject(mem, bmp);
    fill_rect(mem, &cr, u->c.bg);
    if (u->panelOn) round_rect(mem, &u->panel, u->c.surface, u->c.border, 1, S(8));
    boxes[0] = &u->boxHost; boxes[1] = &u->boxName; boxes[2] = &u->boxRelay; boxes[3] = &u->boxPort; boxes[4] = &u->boxPass;
    ids[0] = IDC_HOST; ids[1] = IDC_NAME; ids[2] = IDC_RELAY; ids[3] = IDC_PORT; ids[4] = IDC_PASS;
    for (i = 0; i < 5; i++) {
        int focused;
        if (IsRectEmpty(boxes[i])) continue;
        focused = fo == item(u, ids[i]);
        round_rect(mem, boxes[i], u->c.field, focused ? u->c.accentLine : u->c.border, focused ? S(2) : 1, S(6));
    }
    BitBlt(dc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(u->view, &ps);
}

/* A person outline (head and shoulders) for the GDI icons. */
static void person(HDC dc, int cx, int top, int s)
{
    int r = s * 2 / 10, sw = s * 38 / 100, sy = top + s * 52 / 100;
    Ellipse(dc, cx - r, top, cx + r, top + 2 * r);
    Arc(dc, cx - sw, sy, cx + sw, sy + s * 80 / 100, cx + sw, sy + s * 40 / 100, cx - sw, sy + s * 40 / 100);
}

static void draw_icon(Ui *u, HDC dc, int mode, int x, int y, int s, COLORREF col)
{
    static const wchar_t *const glyph[3] = { L"\xE77B", L"\xE80F", L"\xE716" };   /* Contact, Home, People */
    HPEN pen;
    HGDIOBJ op, ob;
    int cx = x + s / 2;
    if (u->iconFont) {
        RECT r;
        SetRect(&r, x, y, x + s, y + s);
        draw_text(dc, u->fIcon, col, glyph[mode], &r, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX);
        return;
    }
    /* drawn: one person, a house, two people */
    {
        LOGBRUSH lb;
        lb.lbStyle = BS_SOLID; lb.lbColor = col; lb.lbHatch = 0;
        pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, s / 12 > 1 ? s / 12 : 1, &lb, 0, NULL);
    }
    op = SelectObject(dc, pen);
    ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    if (mode == LC_SOLO) person(dc, cx, y + s / 12, s);
    else if (mode == LC_HOST) {
        POINT roof[3], body[4];
        roof[0].x = x + s / 10;       roof[0].y = y + s * 50 / 100;
        roof[1].x = cx;               roof[1].y = y + s * 12 / 100;
        roof[2].x = x + s * 9 / 10;   roof[2].y = y + s * 50 / 100;
        body[0].x = x + s * 22 / 100; body[0].y = y + s * 40 / 100;
        body[1].x = x + s * 22 / 100; body[1].y = y + s * 88 / 100;
        body[2].x = x + s * 78 / 100; body[2].y = y + s * 88 / 100;
        body[3].x = x + s * 78 / 100; body[3].y = y + s * 40 / 100;
        Polyline(dc, roof, 3);
        Polyline(dc, body, 4);
        MoveToEx(dc, cx - s / 10, y + s * 88 / 100, NULL);
        LineTo(dc, cx - s / 10, y + s * 64 / 100);
        LineTo(dc, cx + s / 10, y + s * 64 / 100);
        LineTo(dc, cx + s / 10, y + s * 88 / 100);
    } else {
        person(dc, cx - s / 5, y + s / 6, s * 3 / 4);
        person(dc, cx + s / 5, y + s / 6, s * 3 / 4);
    }
    SelectObject(dc, op); SelectObject(dc, ob);
    DeleteObject(pen);
}

static void draw_focus(DRAWITEMSTRUCT *di, HDC dc, const RECT *r, int inset)
{
    RECT f = *r;
    if (!(di->itemState & ODS_FOCUS) || (di->itemState & ODS_NOFOCUSRECT)) return;
    InflateRect(&f, -inset, -inset);
    SetTextColor(dc, RGB(0, 0, 0));
    SetBkColor(dc, RGB(255, 255, 255));
    DrawFocusRect(dc, &f);
}

static int in_panel(int id)
{
    return id == IDC_RELAYLBL || id == IDC_PASSLBL || id == IDC_PORTLBL || id == IDC_UPNP || id == IDC_IGNOREVER || id == IDC_APTRUST || id == IDC_SLOTLBL || (id >= IDC_SLOT1 && id < IDC_SLOT1 + 3)
        || id == IDC_FIXLBL || id == IDC_FIXLIMIT || id == IDC_FIXTITLE || id == IDC_FIXMAZE;
}

static void draw_item(Ui *u, DRAWITEMSTRUCT *di)
{
    int id = (int)di->CtlID, w = di->rcItem.right - di->rcItem.left, h = di->rcItem.bottom - di->rcItem.top;
    int hot = u->hot == di->hwndItem, down = (di->itemState & ODS_SELECTED) != 0;
    UINT accel = (di->itemState & ODS_NOACCEL) ? DT_HIDEPREFIX : 0;
    wchar_t text[96];
    RECT r, t;
    HDC dc = CreateCompatibleDC(di->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(di->hDC, w, h);
    HGDIOBJ ob = SelectObject(dc, bmp);
    COLORREF under = (id == IDOK || id == IDCANCEL || id == IDC_LOGS || id == IDC_REPORT) ? u->c.bar
                   : in_panel(id) ? u->c.surface : u->c.bg;
    SetRect(&r, 0, 0, w, h);
    fill_rect(dc, &r, under);
    GetWindowTextW(di->hwndItem, text, 96);

    if (id >= IDC_SOLO && id <= IDC_JOINGAME) {   /* a mode card */
        int m = id - IDC_SOLO, sel = m == u->mode, d = S(16), p = S(14);
        RECT dot;
        round_rect(dc, &r, sel ? u->c.tint : hot ? u->c.hover : u->c.surface,
                   sel ? u->c.accentLine : hot ? u->c.borderHot : u->c.border, sel ? S(2) : 1, S(8));
        draw_icon(u, dc, m, p, p, S(26), sel ? u->c.accentLine : u->c.muted);
        SetRect(&dot, w - p - d, p, w - p, p + d);   /* the radio mark */
        {
            HPEN pen = CreatePen(PS_INSIDEFRAME, S(2) > 1 ? S(2) : 1, sel ? u->c.accentLine : u->c.borderHot);
            HBRUSH br = CreateSolidBrush(sel ? u->c.tint : u->c.surface);
            HGDIOBJ op = SelectObject(dc, pen), obr = SelectObject(dc, br);
            Ellipse(dc, dot.left, dot.top, dot.right, dot.bottom);
            SelectObject(dc, op); SelectObject(dc, obr);
            DeleteObject(pen); DeleteObject(br);
            if (sel) {
                HBRUSH in = CreateSolidBrush(u->c.accentLine);
                HPEN np = CreatePen(PS_NULL, 0, 0);
                op = SelectObject(dc, np); obr = SelectObject(dc, in);
                Ellipse(dc, dot.left + S(4), dot.top + S(4), dot.right - S(4) + 1, dot.bottom - S(4) + 1);
                SelectObject(dc, op); SelectObject(dc, obr);
                DeleteObject(in); DeleteObject(np);
            }
        }
        SetRect(&t, p, p + S(26) + S(10), w - p, h);
        draw_text(dc, u->fCard, u->c.text, kModeTitle[m], &t, DT_SINGLELINE | DT_END_ELLIPSIS | accel);
        t.top += line_height(u->fCard) + S(2);
        draw_text(dc, u->fSmall, u->c.muted, kModeDesc[m], &t, DT_WORDBREAK | DT_NOPREFIX);
        draw_focus(di, dc, &r, S(4));
    } else if ((id >= IDC_GENDER0 && id < IDC_GENDER0 + 2) || (id >= IDC_SLOT1 && id < IDC_SLOT1 + 3)) {   /* a chip */
        int sel = id < IDC_SLOT1 ? (id - IDC_GENDER0) == u->gender   /* LC_LEST 0 / LC_FREY 1; neither while as saved */
                                 : (id - IDC_SLOT1) == u->slot - 1;
        round_rect(dc, &r, sel ? u->c.accent : hot ? u->c.hover : u->c.field,
                   sel ? u->c.accent : hot ? u->c.borderHot : u->c.border, 1, S(6));
        t = r;
        draw_text(dc, sel ? u->fBold : u->fBody, sel ? u->c.onAccent : u->c.text, text, &t,
                  DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS | accel);
        draw_focus(di, dc, &r, S(3));
    } else if (id == IDC_UPNP || id == IDC_IGNOREVER || id == IDC_APTRUST || id == IDC_FIXLIMIT || id == IDC_FIXTITLE
               || id == IDC_FIXMAZE) {   /* a check box */
        int b = S(18), by = (h - b) / 2;
        int on = id == IDC_UPNP ? u->upnp : id == IDC_IGNOREVER ? u->ignorever : id == IDC_APTRUST ? u->aptrust
               : id == IDC_FIXLIMIT ? u->fixLimit : id == IDC_FIXTITLE ? u->fixTitle : u->fixMaze;
        RECT box;
        SetRect(&box, S(2), by, S(2) + b, by + b);
        round_rect(dc, &box, on ? u->c.accent : u->c.field, on ? u->c.accent : hot ? u->c.borderHot : u->c.border, 1, S(4));
        if (on) {
            LOGBRUSH lb;
            HPEN pen;
            HGDIOBJ op;
            POINT ck[3];
            lb.lbStyle = BS_SOLID; lb.lbColor = u->c.onAccent; lb.lbHatch = 0;
            pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND | PS_JOIN_ROUND, S(2) > 1 ? S(2) : 1, &lb, 0, NULL);
            op = SelectObject(dc, pen);
            ck[0].x = box.left + b * 25 / 100; ck[0].y = box.top + b * 52 / 100;
            ck[1].x = box.left + b * 43 / 100; ck[1].y = box.top + b * 70 / 100;
            ck[2].x = box.left + b * 76 / 100; ck[2].y = box.top + b * 32 / 100;
            Polyline(dc, ck, 3);
            SelectObject(dc, op);
            DeleteObject(pen);
        }
        SetRect(&t, box.right + S(10), 0, w, h);
        draw_text(dc, u->fBody, u->c.text, text, &t, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | accel);
        t.right = t.left + text_extent(u->fBody, text, 0, 0) + S(4);
        t.left = 0;
        InflateRect(&t, 0, -S(4));
        draw_focus(di, dc, &t, 0);
    } else if (id == IDC_ADVANCED) {   /* the expander: chevron, title, and what is under it while closed */
        int cy = h / 2, a = S(4), tw;
        POINT tri[3];
        HBRUSH br = CreateSolidBrush(hot ? u->c.accentLine : u->c.muted);
        HPEN np = CreatePen(PS_NULL, 0, 0);
        HGDIOBJ op = SelectObject(dc, np), obr = SelectObject(dc, br);
        if (u->advanced) { tri[0].x = S(2); tri[0].y = cy - a / 2 - 1; tri[1].x = S(2) + 2 * a; tri[1].y = cy - a / 2 - 1; tri[2].x = S(2) + a; tri[2].y = cy + a / 2 + 1; }
        else { tri[0].x = S(3); tri[0].y = cy - a; tri[1].x = S(3); tri[1].y = cy + a; tri[2].x = S(3) + a; tri[2].y = cy; }
        Polygon(dc, tri, 3);
        SelectObject(dc, op); SelectObject(dc, obr);
        DeleteObject(br); DeleteObject(np);
        SetRect(&t, S(18), 0, w, h);
        draw_text(dc, u->fBold, hot ? u->c.accentLine : u->c.text, text, &t, DT_SINGLELINE | DT_VCENTER | accel);
        tw = text_extent(u->fBold, text, 0, 0);
        if (!u->advanced) {
            LcSettings s;
            wchar_t sum[200];
            gather(u, &s);
            lc_advanced_summary(&s, sum, 200);
            lc_fixes_summary(u->fixLimit, u->fixTitle, u->fixMaze, sum, 200);
            SetRect(&t, S(18) + tw + S(12), 0, w, h);
            draw_text(dc, u->fSmall, u->c.muted, sum, &t, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
        SetRect(&t, 0, S(2), S(18) + tw + S(6), h - S(2));
        draw_focus(di, dc, &t, 0);
    } else {   /* a button: Start is the accent one, Quit and Paste outlined, the rest plain text */
        COLORREF fill, line, fg = u->c.text;
        HFONT f = u->fBody;
        if (id == IDOK) {
            fill = line = down ? u->c.accentDown : hot ? u->c.accentHot : u->c.accent;
            fg = u->c.onAccent;
            f = u->fBold;
        } else if (id == IDCANCEL || id == IDC_PASTE) {
            fill = down ? u->c.border : hot ? u->c.hover : u->c.surface;
            line = hot ? u->c.borderHot : u->c.border;
        } else {
            fill = line = down ? u->c.border : hot ? u->c.hover : under;
        }
        round_rect(dc, &r, fill, line, 1, S(6));
        t = r;
        draw_text(dc, f, fg, text, &t, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS | accel);
        draw_focus(di, dc, &r, S(3));
    }
    BitBlt(di->hDC, di->rcItem.left, di->rcItem.top, w, h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ob);
    DeleteObject(bmp);
    DeleteDC(dc);
}

/* The owner-drawn buttons' hover state. */
static LRESULT CALLBACK button_proc(HWND b, UINT msg, WPARAM wp, LPARAM lp)
{
    Ui *u = s_ui;
    if (u && msg == WM_MOUSEMOVE && u->hot != b) {
        TRACKMOUSEEVENT tme;
        HWND was = u->hot;
        u->hot = b;
        if (was) InvalidateRect(was, NULL, FALSE);
        InvalidateRect(b, NULL, FALSE);
        tme.cbSize = sizeof tme; tme.dwFlags = TME_LEAVE; tme.hwndTrack = b; tme.dwHoverTime = 0;
        TrackMouseEvent(&tme);
    } else if (u && msg == WM_MOUSELEAVE && u->hot == b) {
        u->hot = NULL;
        InvalidateRect(b, NULL, FALSE);
    }
    return CallWindowProcW(s_buttonProc, b, msg, wp, lp);
}

/* ------------------------------------------------------------------ building the window */

static HWND child(Ui *u, const wchar_t *cls, const wchar_t *text, DWORD style, int id)
{
    return CreateWindowExW(0, cls, text, WS_CHILD | style, 0, 0, 10, 10, u->mk ? u->mk : u->wnd, (HMENU)(INT_PTR)id,
                           GetModuleHandleW(NULL), NULL);
}

static void owner_button(Ui *u, const wchar_t *text, int id, DWORD style)
{
    HWND b = child(u, L"BUTTON", text, BS_OWNERDRAW | BS_NOTIFY | style, id);
    WNDPROC old = (WNDPROC)SetWindowLongPtrW(b, GWLP_WNDPROC, (LONG_PTR)button_proc);
    if (!s_buttonProc) s_buttonProc = old;
}

static void edit(Ui *u, int id, int limit, const wchar_t *cue, DWORD style)
{
    HWND e = child(u, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP | WS_GROUP | style, id);
    SendMessageW(e, EM_LIMITTEXT, (WPARAM)limit, 0);
    SendMessageW(e, EM_SETCUEBANNER, TRUE, (LPARAM)cue);   /* comctl32 6 (the manifest); ignored before */
}

static void label(Ui *u, const wchar_t *text, int id)
{
    child(u, L"STATIC", text, SS_LEFT | WS_GROUP, id);
}

/* Children in tab order. Every control starts a group except the 2nd and 3rd of a choice row. */
static void create_children(Ui *u)
{
    const LcSettings *s = &u->saved;
    wchar_t num[12];
    /* the viewport first (the tab order runs through it before the button bar; WS_EX_CONTROLPARENT lets
       IsDialogMessage walk into it), then its children: everything up to the hint */
    u->view = CreateWindowExW(WS_EX_CONTROLPARENT, LUI_VIEW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 10, 10,
                              u->wnd, NULL, GetModuleHandleW(NULL), NULL);
    u->mk = u->view;
    owner_button(u, kModeTitle[0], IDC_SOLO, WS_GROUP);
    owner_button(u, kModeTitle[1], IDC_HOSTGAME, 0);
    owner_button(u, kModeTitle[2], IDC_JOINGAME, 0);
    label(u, L"Host's a&ddress or join code", IDC_HOSTLBL);
    edit(u, IDC_HOST, LC_HOST_CH - 1, L"e.g. 203.0.113.7, or a join code", 0);
    owner_button(u, L"&Paste", IDC_PASTE, WS_GROUP | WS_TABSTOP);
    label(u, L"Your &name", IDC_NAMELBL);
    edit(u, IDC_NAME, LC_NAME_CH - 1, L"your Windows user name", 0);
    label(u, L"&Character", IDC_GENDERLBL);
    owner_button(u, L"Lest", IDC_GENDER0, WS_GROUP);
    owner_button(u, L"Frey", IDC_GENDER0 + 1, 0);
    owner_button(u, L"&Advanced", IDC_ADVANCED, WS_GROUP | WS_TABSTOP);
    label(u, L"&Relay (optional)", IDC_RELAYLBL);
    edit(u, IDC_RELAY, LC_RELAY_CH - 1, L"name:47775 (only if you use a relay)", 0);
    label(u, L"Session pass&word (optional, the same for every player)", IDC_PASSLBL);   /* joinapprove */
    edit(u, IDC_PASS, LC_PASS_CH - 1, L"empty = no password", ES_PASSWORD);
    label(u, L"Por&t", IDC_PORTLBL);
    edit(u, IDC_PORT, 5, L"47774", ES_NUMBER);
    owner_button(u, L"Open the port on the router (&UPnP)", IDC_UPNP, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"Allow a different mod &version (may cause problems)", IDC_IGNOREVER, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"Trust the host's Archipelago patches (skips the safety check)", IDC_APTRUST, WS_GROUP | WS_TABSTOP);
    label(u, L"&Extra game on this PC", IDC_SLOTLBL);
    owner_button(u, L"No (this PC's player)", IDC_SLOT1, WS_GROUP);
    owner_button(u, L"Guest 2", IDC_SLOT1 + 1, 0);
    owner_button(u, L"Guest 3", IDC_SLOT1 + 2, 0);
    label(u, L"Game fixes", IDC_FIXLBL);
    owner_button(u, L"Lighter frame limiter (much lower CPU use)", IDC_FIXLIMIT, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"Fix the crash on Return to Title in the save menu", IDC_FIXTITLE, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"Draw the World of Fields / Sharance Maze minimap", IDC_FIXMAZE, WS_GROUP | WS_TABSTOP);
    child(u, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | WS_GROUP, IDC_HINT);
    u->mk = u->wnd;   /* the button bar and the scroll bar: the window's own */
    owner_button(u, L"Open logs &folder", IDC_LOGS, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"&Bug report...", IDC_REPORT, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"&Quit", IDCANCEL, WS_GROUP | WS_TABSTOP);
    owner_button(u, L"&Start", IDOK, WS_GROUP | WS_TABSTOP);
    child(u, L"SCROLLBAR", L"", SBS_VERT, IDC_VSCROLL);   /* shown only while the window scrolls (layout) */

    SetWindowTextW(item(u, IDC_HOST), s->host);
    SetWindowTextW(item(u, IDC_RELAY), s->relay);
    SetWindowTextW(item(u, IDC_PASS), s->password);
    SetWindowTextW(item(u, IDC_NAME), s->slot > 1 ? lc_slot_name(s->slot) : s->name);
    lc_num(num, s->port);
    SetWindowTextW(item(u, IDC_PORT), num);
    u->mode = s->mode;
    u->gender = s->gender;
    u->slot = s->slot;
    u->upnp = s->upnp;
    u->ignorever = s->ignorever;
    u->aptrust = s->aptrust;
    u->fixLimit = GetPrivateProfileIntW(L"fixes", L"frame_limiter", 1, u->ini) != 0;        /* fixes.c's defaults */
    u->fixTitle = GetPrivateProfileIntW(L"fixes", L"return_to_title_fix", 1, u->ini) != 0;
    u->fixMaze = GetPrivateProfileIntW(L"fixes", L"maze_minimap_fix", 1, u->ini) != 0;
    u->slotShown = s->slot;
    refresh_group(u);
    set_hint(u);
}

/* ------------------------------------------------------------------ the buttons */

/* The controls into u->chosen; 0 (with a message, the field focused) when they cannot start. */
static int read_controls(Ui *u)
{
    LcSettings *s = &u->chosen;
    const wchar_t *why;
    gather(u, s);
    if ((why = lc_check(s)) != NULL) {
        int to = s->mode == LC_JOIN && !s->host[0] ? IDC_HOST : IDC_PORT;
        MessageBoxW(u->wnd, why, L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
        if (to == IDC_PORT && !u->advanced) { u->advanced = 1; layout(u); }
        SetFocus(item(u, to));
        return 0;
    }
    return 1;
}

static void paste(Ui *u)
{
    wchar_t text[LC_HOST_CH] = L"";
    if (OpenClipboard(u->wnd)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        const wchar_t *p = h ? (const wchar_t *)GlobalLock(h) : NULL;
        if (p) { lc_copy(text, LC_HOST_CH, p); GlobalUnlock(h); }
        CloseClipboard();
    }
    lc_trim(text);
    if (!text[0]) { MessageBoxW(u->wnd, L"The clipboard holds no text. Copy the host's join address or join code first.", L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION); return; }
    SetWindowTextW(item(u, IDC_HOST), text);
}

static void open_path(HWND d, const wchar_t *path)
{
    if ((INT_PTR)ShellExecuteW(d, L"open", path, NULL, NULL, SW_SHOWNORMAL) <= 32) {
        wchar_t msg[MAX_PATH + 64];
        _snwprintf(msg, MAX_PATH + 63, L"Could not open\n%s", path);
        msg[MAX_PATH + 63] = 0;
        MessageBoxW(d, msg, L"RF4S multiplayer", MB_OK | MB_ICONWARNING);
    }
}

/* rf4mp\logs (every log: mp.c keep_old_logs) with the newest one selected; the game folder before the
 * first game made it. */
static void open_logs(Ui *u)
{
    wchar_t dir[MAX_PATH], pat[MAX_PATH], best[MAX_PATH] = L"", args[MAX_PATH + 16];
    WIN32_FIND_DATAW fd;
    FILETIME newest = { 0, 0 };
    HANDLE f;
    HWND d = u->wnd;
    _snwprintf(dir, MAX_PATH - 1, L"%s\\rf4mp\\logs", u->gameDir);
    dir[MAX_PATH - 1] = 0;
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) { open_path(d, u->gameDir); return; }
    _snwprintf(pat, MAX_PATH - 1, L"%s\\*.log", dir);
    pat[MAX_PATH - 1] = 0;
    if ((f = FindFirstFileW(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do if (CompareFileTime(&fd.ftLastWriteTime, &newest) > 0) {
            newest = fd.ftLastWriteTime;
            _snwprintf(best, MAX_PATH - 1, L"%s\\%s", dir, fd.cFileName);
            best[MAX_PATH - 1] = 0;
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    if (!best[0]) { open_path(d, dir); return; }
    _snwprintf(args, MAX_PATH + 15, L"/select,\"%s\"", best);
    args[MAX_PATH + 15] = 0;
    if ((INT_PTR)ShellExecuteW(d, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL) <= 32) open_path(d, dir);
}

static void bug_report(Ui *u)
{
    wchar_t path[MAX_PATH];
    HWND d = u->wnd;
    if (MessageBoxW(d, L"A bug report is made in the game: press Ctrl+F12 right when something goes wrong (the game "
                       L"window in front), or open F9 > Bug report, write a few words and press \"Make bug report\".\n\n"
                       L"It saves one zip in rf4mp\\reports in the game folder (a screenshot, the logs, any crash reports "
                       L"and rf4mp.ini). Send that zip.\n\nIf the game crashed, its crash report is in rf4mp\\crashes; "
                       L"the next bug report includes it.\n\nOpen the reports folder now?",
                    L"Bug report", MB_YESNO | MB_ICONINFORMATION) != IDYES) return;
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp", u->gameDir); path[MAX_PATH - 1] = 0;
    CreateDirectoryW(path, NULL);
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp\\reports", u->gameDir); path[MAX_PATH - 1] = 0;
    CreateDirectoryW(path, NULL);
    open_path(d, path);
}

static void set_mode(Ui *u, int m)
{
    if (m == u->mode) return;
    u->mode = m;
    refresh_group(u);
    set_hint(u);
    layout(u);
}

static void choose(Ui *u, int id)
{
    if (id >= IDC_SOLO && id <= IDC_JOINGAME) { set_mode(u, id - IDC_SOLO); return; }
    if (id >= IDC_GENDER0 && id < IDC_GENDER0 + 2) {
        int g = id == IDC_GENDER0 ? LC_LEST : LC_FREY;   /* no "as saved" chip: unpicked keeps the character's own */
        if (g != u->gender) { u->gender = g; refresh_group(u); }
        return;
    }
    if (id >= IDC_SLOT1 && id < IDC_SLOT1 + 3 && u->slot != id - IDC_SLOT1 + 1) {
        u->slot = id - IDC_SLOT1 + 1;
        slot_changed(u);
        refresh_group(u);
        set_hint(u);
        layout(u);   /* the hint's height may change */
    }
}

static int is_choice(int id)
{
    return (id >= IDC_SOLO && id <= IDC_JOINGAME) || (id >= IDC_GENDER0 && id < IDC_GENDER0 + 2) || (id >= IDC_SLOT1 && id < IDC_SLOT1 + 3);
}

static void command(Ui *u, int id, int code)
{
    if (is_choice(id)) {
        if (code == BN_CLICKED || code == BN_SETFOCUS || code == BN_DOUBLECLICKED) choose(u, id);
        return;
    }
    if (id == IDC_HOST || id == IDC_NAME || id == IDC_RELAY || id == IDC_PORT || id == IDC_PASS) {
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) InvalidateRect(u->view, NULL, FALSE);   /* the box's border */
        if (code == EN_CHANGE && (id == IDC_PORT || id == IDC_RELAY || id == IDC_PASS)) InvalidateRect(item(u, IDC_ADVANCED), NULL, FALSE);
        return;
    }
    if (code != BN_CLICKED && !(code == BN_DOUBLECLICKED && (id == IDC_UPNP || id == IDC_IGNOREVER || id == IDC_APTRUST || id == IDC_FIXLIMIT
                                                          || id == IDC_FIXTITLE || id == IDC_FIXMAZE || id == IDC_ADVANCED))) return;
    switch (id) {
    case IDC_UPNP:     u->upnp = !u->upnp; InvalidateRect(item(u, IDC_UPNP), NULL, FALSE); break;
    case IDC_IGNOREVER: u->ignorever = !u->ignorever; InvalidateRect(item(u, IDC_IGNOREVER), NULL, FALSE); InvalidateRect(item(u, IDC_ADVANCED), NULL, FALSE); break;
    case IDC_APTRUST:  u->aptrust = !u->aptrust; InvalidateRect(item(u, IDC_APTRUST), NULL, FALSE); InvalidateRect(item(u, IDC_ADVANCED), NULL, FALSE); break;
    case IDC_FIXLIMIT: u->fixLimit = !u->fixLimit; InvalidateRect(item(u, IDC_FIXLIMIT), NULL, FALSE); break;
    case IDC_FIXTITLE: u->fixTitle = !u->fixTitle; InvalidateRect(item(u, IDC_FIXTITLE), NULL, FALSE); break;
    case IDC_FIXMAZE:  u->fixMaze = !u->fixMaze; InvalidateRect(item(u, IDC_FIXMAZE), NULL, FALSE); break;
    case IDC_ADVANCED: u->advanced = !u->advanced; layout(u); break;
    case IDC_PASTE:    paste(u); break;
    case IDC_LOGS:     open_logs(u); break;
    case IDC_REPORT:   bug_report(u); break;
    case IDOK:         if (!u->done && read_controls(u)) { u->result = IDOK; u->done = 1; } break;
    case IDCANCEL:     u->result = IDCANCEL; u->done = 1; break;
    }
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    Ui *u = s_ui;
    if (!u || !u->wnd) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(u); return 0;
    case WM_DRAWITEM: draw_item(u, (DRAWITEMSTRUCT *)lp); return TRUE;
    case WM_CTLCOLORSTATIC: {
        int id = GetDlgCtrlID((HWND)lp);
        SetBkMode((HDC)wp, TRANSPARENT);
        SetTextColor((HDC)wp, id == IDC_HINT ? u->c.muted : u->c.text);
        return (LRESULT)(in_panel(id) ? u->bPanel : u->bBg);
    }
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)wp, u->c.text);
        SetBkColor((HDC)wp, u->c.field);
        return (LRESULT)u->bField;
    case WM_COMMAND: command(u, LOWORD(wp), HIWORD(wp)); return 0;
    case WM_NEXTDLGCTL: {   /* IsDialogMessage's arrows and label mnemonics, in a window that is not a dialog */
        HWND to = LOWORD(lp) ? (HWND)wp : GetNextDlgTabItem(w, GetFocus(), wp != 0);
        if (to) {
            SetFocus(to);
            if (SendMessageW(to, WM_GETDLGCODE, 0, 0) & DLGC_HASSETSEL) SendMessageW(to, EM_SETSEL, 0, -1);
        }
        return 0;
    }
    case WM_UPDATEUISTATE:   /* Alt shows the mnemonics: repaint the owner-drawn controls */
        DefWindowProcW(w, msg, wp, lp);
        RedrawWindow(w, NULL, NULL, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return 0;
    case WM_VSCROLL: {   /* the scroll bar beside the scrolling strip */
        SCROLLINFO si;
        int page = u->viewBottom - u->viewTop, pos = u->scrollY;
        if (!u->scrolling) return 0;
        memset(&si, 0, sizeof si);
        si.cbSize = sizeof si;
        si.fMask = SIF_TRACKPOS;
        GetScrollInfo((HWND)lp, SB_CTL, &si);
        switch (LOWORD(wp)) {
        case SB_LINEUP:        pos -= S(40); break;
        case SB_LINEDOWN:      pos += S(40); break;
        case SB_PAGEUP:        pos -= page - S(40); break;
        case SB_PAGEDOWN:      pos += page - S(40); break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP:           pos = 0; break;
        case SB_BOTTOM:        pos = u->scrollMax; break;
        }
        scroll_to(u, pos);
        return 0;
    }
    case WM_MOUSEWHEEL:   /* also what a child passes up (DefWindowProc) */
        if (!u->scrolling) break;
        scroll_to(u, u->scrollY - GET_WHEEL_DELTA_WPARAM(wp) * S(60) / WHEEL_DELTA);
        return 0;
    case WM_SETTINGCHANGE: case WM_SYSCOLORCHANGE: case WM_THEMECHANGED:
        make_palette(u);
        title_bar_colours(u);
        scrollbar_theme(u);
        RedrawWindow(w, NULL, NULL, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
        break;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)lp;
        u->dpi = HIWORD(wp);
        make_fonts(u);
        SetWindowPos(w, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout(u);
        return 0;
    }
    case WM_CLOSE: u->result = IDCANCEL; u->done = 1; return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

/* The viewport's own messages; what its children send (commands, owner drawing, colours) and the mouse
 * wheel go to the window's procedure, which handles them as before. */
static LRESULT CALLBACK view_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    Ui *u = s_ui;
    if (!u || !u->wnd || !u->view) return DefWindowProcW(w, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint_view(u); return 0;
    case WM_COMMAND: case WM_DRAWITEM: case WM_CTLCOLORSTATIC: case WM_CTLCOLOREDIT: case WM_MOUSEWHEEL:
        return wnd_proc(u->wnd, msg, wp, lp);
    case WM_LBUTTONDOWN: {   /* a click in an edit box's padding focuses the edit */
        POINT pt;
        RECT *boxes[5];
        int ids[5], i;
        pt.x = (short)LOWORD(lp); pt.y = (short)HIWORD(lp);
        boxes[0] = &u->boxHost; boxes[1] = &u->boxName; boxes[2] = &u->boxRelay; boxes[3] = &u->boxPort; boxes[4] = &u->boxPass;
        ids[0] = IDC_HOST; ids[1] = IDC_NAME; ids[2] = IDC_RELAY; ids[3] = IDC_PORT; ids[4] = IDC_PASS;
        for (i = 0; i < 5; i++) if (PtInRect(boxes[i], pt)) { SetFocus(item(u, ids[i])); SendMessageW(item(u, ids[i]), EM_SETSEL, 0, -1); }
        return 0;
    }
    }
    return DefWindowProcW(w, msg, wp, lp);
}

/* The window, laid out and shown on the monitor under the mouse. */
static HWND ui_create(Ui *u)
{
    WNDCLASSEXW wc;
    POINT pt;
    MONITORINFO mi;
    wchar_t title[96];
    HINSTANCE inst = GetModuleHandleW(NULL);
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));   /* rf4mp.ico (launcher.rc) */
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wc.lpszClassName = LUI_CLASS;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = view_proc;
    wc.hIcon = wc.hIconSm = NULL;
    wc.lpszClassName = LUI_VIEW;
    RegisterClassExW(&wc);
    _snwprintf(title, 95, L"RF4S multiplayer - build %S", u->label && u->label[0] ? u->label : "unknown");
    title[95] = 0;
    GetCursorPos(&pt);
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    s_ui = u;
    u->wnd = CreateWindowExW(0, LUI_CLASS, title, LUI_STYLE, mi.rcWork.left + 40, mi.rcWork.top + 40, 200, 200,
                             NULL, NULL, inst, NULL);
    if (!u->wnd) return NULL;
    u->dpi = window_dpi(u->wnd);
    make_palette(u);
    pick_faces(u);
    create_children(u);
    make_fonts(u);
    title_bar_colours(u);
    scrollbar_theme(u);
    layout(u);
    return u->wnd;
}

static void ui_show(Ui *u)
{
    ShowWindow(u->wnd, SW_SHOWNORMAL);
    SetForegroundWindow(u->wnd);
    SendMessageW(u->wnd, WM_CHANGEUISTATE, MAKEWPARAM(UIS_INITIALIZE, 0), 0);
    SetFocus(item(u, u->mode == LC_JOIN && !u->saved.host[0] && u->saved.slot == 1 ? IDC_HOST : IDC_SOLO + u->mode));
}

/* Until Start or Quit. Enter = Start (a focused push button: that button), Esc = Quit; the rest of the
 * keyboard (Tab, arrows, Alt+letter) through IsDialogMessage. */
static int ui_loop(Ui *u)
{
    MSG m;
    while (!u->done && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && (m.wParam == VK_RETURN || m.wParam == VK_ESCAPE)
            && (m.hwnd == u->wnd || IsChild(u->wnd, m.hwnd))) {
            HWND fo = GetFocus();
            int id = fo && IsChild(u->wnd, fo) ? GetDlgCtrlID(fo) : 0;
            if (m.wParam == VK_ESCAPE) command(u, IDCANCEL, BN_CLICKED);
            else if (id == IDC_PASTE || id == IDC_LOGS || id == IDC_REPORT || id == IDC_ADVANCED || id == IDCANCEL)
                command(u, id, BN_CLICKED);
            else command(u, IDOK, BN_CLICKED);
            continue;
        }
        if (!IsDialogMessageW(u->wnd, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
        if (GetFocus() != u->lastFocus) {   /* a control taking the focus is scrolled into view */
            u->lastFocus = GetFocus();
            scroll_into_view(u, u->lastFocus);
        }
    }
    return u->result == IDOK;
}

static void ui_destroy(Ui *u)
{
    HFONT *all[8];
    int i;
    DestroyWindow(u->wnd);
    u->wnd = NULL;
    all[0] = &u->fTitle; all[1] = &u->fSub; all[2] = &u->fBody; all[3] = &u->fBold;
    all[4] = &u->fLabel; all[5] = &u->fSmall; all[6] = &u->fCard; all[7] = &u->fIcon;
    for (i = 0; i < 8; i++) if (*all[i]) { DeleteObject(*all[i]); *all[i] = NULL; }
    if (u->bBg) DeleteObject(u->bBg);
    if (u->bPanel) DeleteObject(u->bPanel);
    if (u->bField) DeleteObject(u->bField);
    u->bBg = u->bPanel = u->bField = NULL;
}

static int load_advanced(void)
{
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, LUI_REGKEY, L"Advanced", RRF_RT_REG_DWORD, NULL, &v, &n) == ERROR_SUCCESS && v;
}

static void save_advanced(int on)
{
    HKEY k;
    DWORD v = on ? 1 : 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, LUI_REGKEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS) return;
    RegSetValueExW(k, L"Advanced", 0, REG_DWORD, (const BYTE *)&v, sizeof v);
    RegCloseKey(k);
}

static void ui_init(Ui *u, const wchar_t *gameDir, const wchar_t *exeDir, const char *label)
{
    memset(u, 0, sizeof *u);
    u->gameDir = gameDir;
    u->exeDir = exeDir;
    u->label = label;
    _snwprintf(u->ini, MAX_PATH - 1, L"%s\\rf4mp.ini", gameDir);
    u->ini[MAX_PATH - 1] = 0;
    lc_load(&u->saved, ini_get, u);
    u->advanced = u->advancedAtOpen = load_advanced();
}

int launcherui_run(const wchar_t *gameDir, const wchar_t *exeDir, const char *label)
{
    static Ui u;
    static LcPlan plan;
    DWORD err = 0;
    int started;
    ui_init(&u, gameDir, exeDir, label);
    if (!ui_create(&u)) return 0;
    ui_show(&u);
    started = ui_loop(&u);
    if (u.advanced != u.advancedAtOpen) save_advanced(u.advanced);
    ui_destroy(&u);
    if (!started) return 0;
    lc_plan(&u.chosen, &plan);
    if (!lc_apply(&plan, u.ini, &err)) {   /* e.g. a read-only game folder: this start only, through variables */
        wchar_t msg[MAX_PATH + 160];
        _snwprintf(msg, MAX_PATH + 159, L"Could not save the settings in\n%s\n(error %lu).\n\n"
                   L"The game starts with them this time; next time the window shows the old ones.", u.ini, err);
        msg[MAX_PATH + 159] = 0;
        MessageBoxW(NULL, msg, L"RF4S multiplayer", MB_OK | MB_ICONWARNING);
        lc_plan_env_only(&u.chosen, &plan);
        lc_apply(&plan, u.ini, &err);
    }
    /* the game fixes, as the solo checkboxes left them (fixes.c reads them in every mode) */
    WritePrivateProfileStringW(L"fixes", L"frame_limiter", u.fixLimit ? L"1" : L"0", u.ini);
    WritePrivateProfileStringW(L"fixes", L"return_to_title_fix", u.fixTitle ? L"1" : L"0", u.ini);
    WritePrivateProfileStringW(L"fixes", L"maze_minimap_fix", u.fixMaze ? L"1" : L"0", u.ini);
    WritePrivateProfileStringW(NULL, NULL, NULL, u.ini);   /* flushed before the game reads the file */
    return 1;
}
