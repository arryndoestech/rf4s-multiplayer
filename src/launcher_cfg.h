/* The launcher window's settings logic (launcherui.c, DESIGN.md section 3 "Launcher window"): pure
 * functions, plus lc_apply (the ini writes and variables, when windows.h is included), so
 * tests/launcher_test.c checks all of it offline.
 *
 * The window edits the same rf4mp.ini [mp] keys a player would edit by hand, with the meaning mp.c,
 * hud.cpp and charmodel.c give them: mode (off / host / guest), host, relay, name, gender, port, upnp,
 * guest_slot, password (joinapprove: the session password, joinauth.c). A start as this PC's player writes the keys of the chosen mode into the ini ("Remember")
 * and clears inherited RF4MP_<KEY> variables of those keys, so the game reads exactly the ini (and a
 * later Shift+F10 re-join at the title reads the host from it again, as mp.c rejoin_start does). An
 * extra guest game on the same PC (guest_slot 2 or 3, what "Start guest 2/3 (same PC).bat" did) never
 * writes the ini, which every game on the PC shares: it passes everything as RF4MP_* variables.
 * Which fields the window shows per mode (lc_fields), its hints and the collapsed Advanced line's
 * summary are here too. */
#pragma once
#include <wchar.h>
#include <stdlib.h>
#include <string.h>

enum { LC_SOLO, LC_HOST, LC_JOIN };
enum { LC_GENDER_SAVED = -1, LC_LEST = 0, LC_FREY = 1 };

#define LC_DEFAULT_PORT 47774
#define LC_HOST_CH      128     /* mp.c cfg.host */
#define LC_RELAY_CH     128     /* mp.c load_config relay[] */
#define LC_NAME_CH      24      /* hud.h HUD_NAME_BYTES: the HUD keeps 23 UTF-8 bytes */
#define LC_PASS_CH      64      /* joinapprove: [mp] password (joinauth.c keeps up to 128 UTF-8 bytes of it) */
#define LC_PLACEHOLDER  L"ENTER-HOST-ADDRESS-HERE"   /* the default rf4mp.ini's host= (src\rf4mp_default.ini) */

typedef struct {
    int mode;                   /* LC_SOLO / LC_HOST / LC_JOIN */
    wchar_t host[LC_HOST_CH];   /* join: an address (name[:port]) or the host's join code */
    wchar_t relay[LC_RELAY_CH]; /* host and join: optional relay name:port */
    wchar_t name[LC_NAME_CH];   /* host and join; empty = the game uses the Windows user name */
    int gender;                 /* join: LC_GENDER_SAVED / LC_LEST / LC_FREY */
    int port;                   /* host and join, 1..65535 */
    int upnp;                   /* host */
    int ignorever;              /* host and join: let a different mod build connect (ignore_version) */
    int aptrust;                /* join: apply the host's Archipelago patches without the allowlist (ap_trust_host) */
    int slot;                   /* join: 1 = this PC's player, 2 / 3 = an extra guest game on this PC */
    wchar_t password[LC_PASS_CH]; /* host and join: the session password (joinapprove; empty = none) */
} LcSettings;

/* Reads one [mp] value (launcherui.c: GetPrivateProfileStringW; the test: a table). */
typedef void (*LcGetFn)(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n);

/* Trim blanks, tabs and line breaks at both ends (a pasted join code often ends in a line break). */
static __inline void lc_trim(wchar_t *s)
{
    wchar_t *a = s, *e;
    size_t n;
    while (*a == L' ' || *a == L'\t' || *a == L'\r' || *a == L'\n') a++;
    n = wcslen(a);
    e = a + n;
    while (e > a && (e[-1] == L' ' || e[-1] == L'\t' || e[-1] == L'\r' || e[-1] == L'\n')) e--;
    n = (size_t)(e - a);
    if (a != s) memmove(s, a, n * sizeof *s);
    s[n] = 0;
}

static __inline void lc_copy(wchar_t *dst, int n, const wchar_t *src)
{
    int i;
    for (i = 0; i < n - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

/* Case-insensitive ASCII compare (the ini's own values are ASCII). */
static __inline int lc_ieq(const wchar_t *a, const wchar_t *b)
{
    for (;; a++, b++) {
        wchar_t x = (*a >= L'A' && *a <= L'Z') ? *a + 32 : *a, y = (*b >= L'A' && *b <= L'Z') ? *b + 32 : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

/* mp.c load_config: "host" and "guest" are those modes; "off", "local" and anything else start solo
 * here (local is a test mode the .bat files and RF4MP_MODE still reach). */
static __inline int lc_parse_mode(const wchar_t *v)
{
    wchar_t t[16];
    lc_copy(t, 16, v);
    lc_trim(t);
    return lc_ieq(t, L"host") ? LC_HOST : lc_ieq(t, L"guest") ? LC_JOIN : LC_SOLO;
}

/* portrait_core.h pc_gender_parse: "lest" / "frey" in any case, anything else = as saved. */
static __inline int lc_parse_gender(const wchar_t *v)
{
    wchar_t t[16];
    lc_copy(t, 16, v);
    lc_trim(t);
    return lc_ieq(t, L"lest") ? LC_LEST : lc_ieq(t, L"frey") ? LC_FREY : LC_GENDER_SAVED;
}

/* A port as typed: 1..65535, else 0. */
static __inline int lc_parse_port(const wchar_t *v)
{
    long p = 0;
    wchar_t t[16];
    int i;
    lc_copy(t, 16, v);
    lc_trim(t);
    if (!t[0]) return 0;
    for (i = 0; t[i]; i++) {
        if (t[i] < L'0' || t[i] > L'9') return 0;
        p = p * 10 + (t[i] - L'0');
        if (p > 65535) return 0;
    }
    return p >= 1 ? (int)p : 0;
}

/* The window's start values from the ini. guest_slot is normally a variable (the .bat files); one
 * written into the ini by hand shows when it is 2 or 3 (the offered ones), anything else shows as 1. */
static __inline void lc_load(LcSettings *s, LcGetFn get, void *ctx)
{
    wchar_t v[256];
    memset(s, 0, sizeof *s);
    get(ctx, L"mode", L"off", v, 256);   s->mode = lc_parse_mode(v);
    get(ctx, L"host", L"", v, 256);      lc_trim(v);
    if (lc_ieq(v, LC_PLACEHOLDER)) v[0] = 0;
    lc_copy(s->host, LC_HOST_CH, v);
    get(ctx, L"relay", L"", v, 256);     lc_trim(v); lc_copy(s->relay, LC_RELAY_CH, v);
    get(ctx, L"name", L"", v, 256);      lc_trim(v); lc_copy(s->name, LC_NAME_CH, v);
    get(ctx, L"gender", L"", v, 256);    s->gender = lc_parse_gender(v);
    get(ctx, L"port", L"47774", v, 256); s->port = lc_parse_port(v);
    if (!s->port) s->port = LC_DEFAULT_PORT;
    get(ctx, L"upnp", L"1", v, 256);     lc_trim(v); s->upnp = _wtoi(v) != 0;
    get(ctx, L"ignore_version", L"0", v, 256); lc_trim(v); s->ignorever = _wtoi(v) != 0;
    get(ctx, L"ap_trust_host", L"0", v, 256); lc_trim(v); s->aptrust = _wtoi(v) != 0;
    get(ctx, L"guest_slot", L"1", v, 256); s->slot = _wtoi(v);
    if (s->slot != 2 && s->slot != 3) s->slot = 1;
    get(ctx, L"password", L"", v, 256);  lc_copy(s->password, LC_PASS_CH, v);   /* as typed: not trimmed */
}

/* What Start would do wrong, or NULL when the settings can start. */
static __inline const wchar_t *lc_check(const LcSettings *s)
{
    if (s->mode == LC_JOIN && !s->host[0] && s->slot == 1) return L"Enter the host's address or join code.";
    if (s->mode != LC_SOLO && (s->port < 1 || s->port > 65535)) return L"The port must be a number from 1 to 65535.";
    return NULL;
}

/* Names offered to an extra guest game ("Start guest 2/3 (same PC).bat" used these). */
static __inline const wchar_t *lc_slot_name(int slot) { return slot == 2 ? L"Player 3" : slot == 3 ? L"Player 4" : L""; }

/* ------------------------------------------------------------------ the plan Start carries out */

#define LC_MAX_OPS 20
typedef struct {
    const wchar_t *key;         /* ini: the [mp] key; env: the variable's name */
    wchar_t value[LC_HOST_CH];
    int del;                    /* ini: delete the key; env: clear the variable */
} LcOp;

typedef struct {
    LcOp ini[LC_MAX_OPS]; int nIni;
    LcOp env[LC_MAX_OPS]; int nEnv;
} LcPlan;

static __inline void lc_op(LcOp *list, int *n, const wchar_t *key, const wchar_t *value, int del)
{
    LcOp *o = &list[(*n)++];
    o->key = key;
    o->del = del;
    lc_copy(o->value, LC_HOST_CH, value ? value : L"");
}

static __inline void lc_num(wchar_t *out, int v)
{
    wchar_t t[12];
    int i = 0, j = 0;
    if (v <= 0) { out[0] = L'0'; out[1] = 0; return; }
    while (v) { t[i++] = (wchar_t)(L'0' + v % 10); v /= 10; }
    while (i) out[j++] = t[--i];
    out[j] = 0;
}

/* The ini writes and variable changes for a start. Only the keys the chosen mode uses are written; the
 * rest of the ini (comments, other keys, [fixes], [options], [ui]) is left as it is.
 * This PC's player: ini writes, and every RF4MP_<KEY> the window decides is cleared (an inherited one
 * would override the ini). guest_slot is deleted from the ini (this PC's player is slot 1).
 * Extra guest (slot 2/3): no ini write; RF4MP_MODE / HOST (127.0.0.1 when empty, as the .bat files) /
 * GUEST_SLOT / NAME / PORT / GENDER (none = as saved: an empty variable would fall back to the ini) /
 * RELAY when one is set (an empty variable cannot override the ini, which every game here shares). */
/* Every RF4MP_<KEY> the window decides, cleared first in each plan (applied in order: a later op wins). */
static __inline void lc_clear_env(LcPlan *p)
{
    static const wchar_t *const envKeys[] = { L"RF4MP_MODE", L"RF4MP_HOST", L"RF4MP_RELAY", L"RF4MP_NAME", L"RF4MP_GENDER",
                                              L"RF4MP_PORT", L"RF4MP_UPNP", L"RF4MP_GUEST_SLOT", L"RF4MP_IGNORE_VERSION",
                                              L"RF4MP_PASSWORD", L"RF4MP_AP_TRUST" };
    int i;
    for (i = 0; i < (int)(sizeof envKeys / sizeof *envKeys); i++) lc_op(p->env, &p->nEnv, envKeys[i], NULL, 1);
}

static __inline void lc_plan(const LcSettings *s, LcPlan *p)
{
    wchar_t num[12];
    memset(p, 0, sizeof *p);
    lc_clear_env(p);
    if (s->mode == LC_JOIN && s->slot > 1) {
        lc_op(p->env, &p->nEnv, L"RF4MP_MODE", L"guest", 0);
        lc_op(p->env, &p->nEnv, L"RF4MP_HOST", s->host[0] ? s->host : L"127.0.0.1", 0);
        lc_num(num, s->slot);
        lc_op(p->env, &p->nEnv, L"RF4MP_GUEST_SLOT", num, 0);
        if (s->name[0]) lc_op(p->env, &p->nEnv, L"RF4MP_NAME", s->name, 0);
        lc_num(num, s->port);
        lc_op(p->env, &p->nEnv, L"RF4MP_PORT", num, 0);
        lc_op(p->env, &p->nEnv, L"RF4MP_GENDER", s->gender == LC_LEST ? L"lest" : s->gender == LC_FREY ? L"frey" : L"none", 0);
        if (s->relay[0]) lc_op(p->env, &p->nEnv, L"RF4MP_RELAY", s->relay, 0);
        if (s->password[0]) lc_op(p->env, &p->nEnv, L"RF4MP_PASSWORD", s->password, 0);   /* else the shared ini's */
        lc_op(p->env, &p->nEnv, L"RF4MP_AP_TRUST", s->aptrust ? L"1" : L"0", 0);
        return;
    }
    lc_op(p->ini, &p->nIni, L"mode", s->mode == LC_HOST ? L"host" : s->mode == LC_JOIN ? L"guest" : L"off", 0);
    if (s->mode == LC_SOLO) return;
    lc_op(p->ini, &p->nIni, L"name", s->name, 0);
    lc_num(num, s->port);
    lc_op(p->ini, &p->nIni, L"port", num, 0);
    lc_op(p->ini, &p->nIni, L"relay", s->relay, 0);
    lc_op(p->ini, &p->nIni, L"ignore_version", s->ignorever ? L"1" : L"0", 0);
    lc_op(p->ini, &p->nIni, L"password", s->password, 0);   /* joinapprove: empty = no session password */
    if (s->mode == LC_HOST) {
        lc_op(p->ini, &p->nIni, L"upnp", s->upnp ? L"1" : L"0", 0);
        return;
    }
    lc_op(p->ini, &p->nIni, L"host", s->host, 0);
    lc_op(p->ini, &p->nIni, L"ap_trust_host", s->aptrust ? L"1" : L"0", 0);
    if (s->gender == LC_GENDER_SAVED) lc_op(p->ini, &p->nIni, L"gender", NULL, 1);   /* charmodel.c deletes it too */
    else lc_op(p->ini, &p->nIni, L"gender", s->gender == LC_FREY ? L"frey" : L"lest", 0);
    lc_op(p->ini, &p->nIni, L"guest_slot", NULL, 1);
}

/* The same start without the ini (it could not be written, e.g. a read-only game folder): every value
 * as a variable. An empty relay or name then falls back to the ini's (an empty variable is not read). */
static __inline void lc_plan_env_only(const LcSettings *s, LcPlan *p)
{
    wchar_t num[12];
    memset(p, 0, sizeof *p);
    lc_clear_env(p);
    lc_op(p->env, &p->nEnv, L"RF4MP_MODE", s->mode == LC_HOST ? L"host" : s->mode == LC_JOIN ? L"guest" : L"off", 0);
    if (s->mode == LC_SOLO) return;
    if (s->name[0]) lc_op(p->env, &p->nEnv, L"RF4MP_NAME", s->name, 0);
    lc_num(num, s->port);
    lc_op(p->env, &p->nEnv, L"RF4MP_PORT", num, 0);
    if (s->relay[0]) lc_op(p->env, &p->nEnv, L"RF4MP_RELAY", s->relay, 0);
    lc_op(p->env, &p->nEnv, L"RF4MP_IGNORE_VERSION", s->ignorever ? L"1" : L"0", 0);
    if (s->password[0]) lc_op(p->env, &p->nEnv, L"RF4MP_PASSWORD", s->password, 0);
    if (s->mode == LC_HOST) { lc_op(p->env, &p->nEnv, L"RF4MP_UPNP", s->upnp ? L"1" : L"0", 0); return; }
    lc_op(p->env, &p->nEnv, L"RF4MP_HOST", s->host[0] ? s->host : L"127.0.0.1", 0);
    lc_op(p->env, &p->nEnv, L"RF4MP_AP_TRUST", s->aptrust ? L"1" : L"0", 0);
    lc_op(p->env, &p->nEnv, L"RF4MP_GENDER", s->gender == LC_LEST ? L"lest" : s->gender == LC_FREY ? L"frey" : L"none", 0);
    lc_num(num, s->slot);
    lc_op(p->env, &p->nEnv, L"RF4MP_GUEST_SLOT", num, 0);
}

/* ------------------------------------------------------------------ what the window shows per mode */

/* The fields the window shows. The mode cards, the hint and the buttons always show. */
enum {
    LCF_HOST     = 0x01,   /* host's address or join code, with Paste */
    LCF_NAME     = 0x02,
    LCF_GENDER   = 0x04,   /* character: Lest / Frey (neither picked = as saved) */
    LCF_ADVANCED = 0x08,   /* the Advanced expander itself */
    LCF_RELAY    = 0x10,   /* under Advanced */
    LCF_PORT     = 0x20,   /* under Advanced */
    LCF_UPNP     = 0x40,   /* under Advanced */
    LCF_SLOT     = 0x80,   /* under Advanced: extra game on this PC (no longer shown) */
    LCF_IGNOREVER = 0x100, /* under Advanced: let a different mod build connect */
    LCF_PASSWORD = 0x200,  /* under Advanced: the session password (joinapprove), masked */
    LCF_APTRUST  = 0x400,  /* under Advanced, join: trust the host's Archipelago patches (no allowlist) */
    LCF_FIXES    = 0x800,  /* under Advanced, every mode: the game fixes, rf4mp.ini [fixes] (fixes.c); one
                              set of check boxes shared by all modes, written on every Start */
    LCF_UNDER_ADVANCED = LCF_RELAY | LCF_PORT | LCF_UPNP | LCF_SLOT | LCF_IGNOREVER | LCF_PASSWORD | LCF_APTRUST | LCF_FIXES
};

/* Every field a mode uses, Advanced expanded or not: solo uses none (it writes only mode=off), a host
 * its name, port, UPnP and relay, a guest the host, name, character, port, relay and the extra-game
 * choice. These are exactly the keys lc_plan writes or clears for the mode (tests/launcher_test.c). */
static __inline unsigned lc_fields_used(int mode)
{
    if (mode == LC_HOST) return LCF_NAME | LCF_ADVANCED | LCF_RELAY | LCF_PORT | LCF_UPNP | LCF_IGNOREVER | LCF_PASSWORD;
    /* no "extra game on this PC" row: a second guest game on this PC takes the next guest number by itself (mp.c claim_guest_slot) */
    if (mode == LC_JOIN) return LCF_HOST | LCF_NAME | LCF_GENDER | LCF_ADVANCED | LCF_RELAY | LCF_PORT | LCF_IGNOREVER | LCF_PASSWORD | LCF_APTRUST;
    return 0;
}

/* The fields shown now: the mode's, plus Advanced with the game fixes (every mode, solo too: they are
 * [fixes], not [mp], so lc_fields_used leaves them out), without the ones under a collapsed Advanced. */
static __inline unsigned lc_fields(int mode, int advancedOpen)
{
    unsigned f = lc_fields_used(mode) | LCF_ADVANCED | LCF_FIXES;
    return advancedOpen ? f : f & ~(unsigned)LCF_UNDER_ADVANCED;
}

/* What Start will do, under the fields. */
static __inline const wchar_t *lc_hint(int mode, int slot)
{
    /* no hint line for solo, host or join (removed 2026-11-07); only an extra guest game on this PC says
     * what it does, since it saves nothing */
    if (mode == LC_JOIN && slot > 1)
        return L"Another game on this PC joins the host game running here (127.0.0.1). It has its own player, "
               L"its own copy of the host's files and its own log. Nothing is saved in rf4mp.ini.";
    return L"";
}

static __inline void lc_cat(wchar_t *out, int n, const wchar_t *s)
{
    int i = (int)wcslen(out);
    while (i < n - 1 && *s) out[i++] = *s++;
    out[i] = 0;
}

/* The collapsed Advanced line's summary of the values under it, so nothing that Start uses is out of
 * sight without a hint: "port 47774, UPnP on, relay r.example:47775, guest 2 game". */
static __inline void lc_advanced_summary(const LcSettings *s, wchar_t *out, int n)
{
    wchar_t num[12];
    out[0] = 0;
    if (s->mode == LC_SOLO) return;
    if (s->port >= 1 && s->port <= 65535) { lc_cat(out, n, L"port "); lc_num(num, s->port); lc_cat(out, n, num); }
    else lc_cat(out, n, L"port not valid");
    if (s->mode == LC_HOST) lc_cat(out, n, s->upnp ? L", UPnP on" : L", UPnP off");
    if (s->relay[0]) { lc_cat(out, n, L", relay "); lc_cat(out, n, s->relay); }
    if (s->ignorever) lc_cat(out, n, L", any mod version");
    if (s->mode == LC_JOIN && s->aptrust) lc_cat(out, n, L", trusts the host's AP patches");
    if (s->password[0]) lc_cat(out, n, L", password set");
    if (s->mode == LC_JOIN && s->slot > 1) lc_cat(out, n, s->slot == 2 ? L", guest 2 game" : L", guest 3 game");
}

/* The game fixes switched off, appended to the collapsed Advanced line's summary (every mode; the fixes
 * that are on, the default, are not listed): "port 47774, frame limiter off, maze minimap off". */
static __inline void lc_fixes_summary(int limiter, int titleFix, int mazeFix, wchar_t *out, int n)
{
    static const wchar_t *const name[3] = { L"frame limiter off", L"Return to Title fix off", L"maze minimap off" };
    int on[3], i;
    on[0] = limiter; on[1] = titleFix; on[2] = mazeFix;
    for (i = 0; i < 3; i++)
        if (!on[i]) {
            if (out[0]) lc_cat(out, n, L", ");
            lc_cat(out, n, name[i]);
        }
}

/* The window is shown unless the start says what to do: --no-launcher, or RF4MP_MODE set (the .bat
 * files set it). envMode: the variable's value, NULL or "" when unset. */
static __inline int lc_window_wanted(int noLauncher, const wchar_t *envMode)
{
    return !noLauncher && !(envMode && envMode[0]);
}

#ifdef _WINDOWS_
/* Carry out a plan: the variables (this process's, which RF4S.exe inherits), then the ini writes in
 * order. Returns 0 when an ini write failed (GetLastError in *err); the writes before it stay. */
static __inline int lc_apply(const LcPlan *p, const wchar_t *ini, DWORD *err)
{
    int i;
    for (i = 0; i < p->nEnv; i++)
        SetEnvironmentVariableW(p->env[i].key, p->env[i].del ? NULL : p->env[i].value);
    for (i = 0; i < p->nIni; i++)
        if (!WritePrivateProfileStringW(L"mp", p->ini[i].key, p->ini[i].del ? NULL : p->ini[i].value, ini)) {
            *err = GetLastError();
            return 0;
        }
    if (p->nIni) WritePrivateProfileStringW(NULL, NULL, NULL, ini);   /* flush the cache before the game reads the file */
    return 1;
}
#endif
