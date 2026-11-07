/* The launcher window's settings logic (src/launcher_cfg.h, DESIGN.md section 3 "Launcher window"):
 * parsing, loading, checks, the plans per mode, and a real round trip through a copy of
 * the default rf4mp.ini (src\rf4mp_default.ini, built into rf4mp.exe) in a temporary folder (the comments, the other keys and [fixes] stay; the game's own
 * readers see the values: GetPrivateProfileStringA as mp.c cfg_str, the variables as cfg_str's
 * GetEnvironmentVariableA). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "launcher_cfg.h"

static int s_fail, s_checks;
#define CHECK(c) do { s_checks++; if (!(c)) { s_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* ------------------------------------------------------------------ a table standing in for the ini */
typedef struct { const wchar_t *key, *value; } Kv;
typedef struct { const Kv *kv; int n; } Table;

static void table_get(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n)
{
    const Table *t = (const Table *)ctx;
    int i;
    for (i = 0; i < t->n; i++)
        if (!wcscmp(t->kv[i].key, key)) { lc_copy(out, n, t->kv[i].value); return; }
    lc_copy(out, n, def);
}

static const LcOp *find(const LcOp *list, int n, const wchar_t *key)
{
    int i;
    const LcOp *last = NULL;
    for (i = 0; i < n; i++) if (!wcscmp(list[i].key, key)) last = &list[i];   /* applied in order: the last wins */
    return last;
}

static int ini_is(const LcPlan *p, const wchar_t *key, const wchar_t *value)
{
    const LcOp *o = find(p->ini, p->nIni, key);
    return o && (value ? !o->del && !wcscmp(o->value, value) : o->del);
}

static int env_is(const LcPlan *p, const wchar_t *key, const wchar_t *value)
{
    const LcOp *o = find(p->env, p->nEnv, key);
    return o && (value ? !o->del && !wcscmp(o->value, value) : o->del);
}

static void test_parsers(void)
{
    wchar_t t[32];
    wcscpy(t, L"  abc \r\n");  lc_trim(t); CHECK(!wcscmp(t, L"abc"));
    wcscpy(t, L"\t\r\n");      lc_trim(t); CHECK(!t[0]);
    wcscpy(t, L"a b");         lc_trim(t); CHECK(!wcscmp(t, L"a b"));
    wcscpy(t, L"");            lc_trim(t); CHECK(!t[0]);

    CHECK(lc_parse_mode(L"host") == LC_HOST);
    CHECK(lc_parse_mode(L" HOST ") == LC_HOST);
    CHECK(lc_parse_mode(L"guest") == LC_JOIN);
    CHECK(lc_parse_mode(L"Guest") == LC_JOIN);
    CHECK(lc_parse_mode(L"off") == LC_SOLO);
    CHECK(lc_parse_mode(L"local") == LC_SOLO);
    CHECK(lc_parse_mode(L"hostx") == LC_SOLO);
    CHECK(lc_parse_mode(L"") == LC_SOLO);

    CHECK(lc_parse_gender(L"lest") == LC_LEST);
    CHECK(lc_parse_gender(L" FREY") == LC_FREY);
    CHECK(lc_parse_gender(L"none") == LC_GENDER_SAVED);
    CHECK(lc_parse_gender(L"") == LC_GENDER_SAVED);
    CHECK(lc_parse_gender(L"freya") == LC_GENDER_SAVED);

    CHECK(lc_parse_port(L"47774") == 47774);
    CHECK(lc_parse_port(L" 1 ") == 1);
    CHECK(lc_parse_port(L"65535") == 65535);
    CHECK(lc_parse_port(L"65536") == 0);
    CHECK(lc_parse_port(L"0") == 0);
    CHECK(lc_parse_port(L"") == 0);
    CHECK(lc_parse_port(L"12a") == 0);
    CHECK(lc_parse_port(L"-5") == 0);
    CHECK(lc_parse_port(L"99999999999") == 0);

    lc_num(t, 47774); CHECK(!wcscmp(t, L"47774"));
    lc_num(t, 1);     CHECK(!wcscmp(t, L"1"));

    CHECK(lc_window_wanted(0, NULL));
    CHECK(lc_window_wanted(0, L""));
    CHECK(!lc_window_wanted(1, NULL));
    CHECK(!lc_window_wanted(0, L"guest"));
    CHECK(!lc_window_wanted(0, L"off"));
}

static void test_load(void)
{
    /* the default rf4mp.ini as rf4mp.exe writes it */
    static const Kv rel[] = { { L"mode", L"guest" }, { L"host", L"ENTER-HOST-ADDRESS-HERE" }, { L"name", L"Player" },
                              { L"port", L"47774" }, { L"upnp", L"1" }, { L"stun", L"stun.l.google.com:19302" }, { L"relay", L"" } };
    static const Kv odd[] = { { L"mode", L"local" }, { L"host", L"  203.0.113.7:5000 \r" }, { L"port", L"banana" },
                              { L"upnp", L"0" }, { L"gender", L"Frey" }, { L"guest_slot", L"4" }, { L"name", L"A very long name indeed, longer than 23" } };
    static const Kv slot[] = { { L"guest_slot", L"3" } };
    Table t = { rel, 7 };
    LcSettings s;
    lc_load(&s, table_get, &t);
    CHECK(s.mode == LC_JOIN);
    CHECK(!s.host[0]);                 /* the placeholder is not an address */
    CHECK(!wcscmp(s.name, L"Player"));
    CHECK(s.port == 47774 && s.upnp == 1 && s.gender == LC_GENDER_SAVED && s.slot == 1);
    CHECK(!s.relay[0]);

    t.kv = odd; t.n = 7;
    lc_load(&s, table_get, &t);
    CHECK(s.mode == LC_SOLO);
    CHECK(!wcscmp(s.host, L"203.0.113.7:5000"));
    CHECK(s.port == LC_DEFAULT_PORT);
    CHECK(s.upnp == 0 && s.gender == LC_FREY && s.slot == 1);
    CHECK(wcslen(s.name) == LC_NAME_CH - 1);

    t.kv = slot; t.n = 1;              /* an empty ini: the game's defaults */
    lc_load(&s, table_get, &t);
    CHECK(s.mode == LC_SOLO && s.port == 47774 && s.upnp == 1 && s.slot == 3 && !s.host[0] && !s.name[0]);
}

static LcSettings base(int mode)
{
    LcSettings s;
    memset(&s, 0, sizeof s);
    s.mode = mode;
    s.port = 47774;
    s.upnp = 1;
    s.gender = LC_GENDER_SAVED;
    s.slot = 1;
    return s;
}

static void test_check_and_plans(void)
{
    LcSettings s = base(LC_JOIN);
    static LcPlan p;

    CHECK(lc_check(&s) != NULL);                         /* join needs a host */
    s.slot = 2; CHECK(lc_check(&s) == NULL);             /* ... except an extra game here (127.0.0.1) */
    s.slot = 1; wcscpy(s.host, L"ABCD-EFGH"); CHECK(lc_check(&s) == NULL);
    s.port = 0; CHECK(lc_check(&s) != NULL);
    s = base(LC_SOLO); s.port = 0; CHECK(lc_check(&s) == NULL);   /* solo ignores the port */
    s = base(LC_HOST); CHECK(lc_check(&s) == NULL);

    /* solo: only mode=off; every variable the window decides is cleared */
    s = base(LC_SOLO);
    wcscpy(s.name, L"Ann");
    lc_plan(&s, &p);
    CHECK(p.nIni == 1 && ini_is(&p, L"mode", L"off"));
    CHECK(env_is(&p, L"RF4MP_MODE", NULL) && env_is(&p, L"RF4MP_HOST", NULL) && env_is(&p, L"RF4MP_GUEST_SLOT", NULL)
          && env_is(&p, L"RF4MP_NAME", NULL) && env_is(&p, L"RF4MP_GENDER", NULL) && env_is(&p, L"RF4MP_RELAY", NULL)
          && env_is(&p, L"RF4MP_PORT", NULL) && env_is(&p, L"RF4MP_UPNP", NULL));

    /* host: name, port, relay, upnp; host= and gender= are not touched */
    s = base(LC_HOST);
    wcscpy(s.name, L"Ann"); s.port = 50000; s.upnp = 0; wcscpy(s.relay, L"relay.example:47775");
    lc_plan(&s, &p);
    CHECK(ini_is(&p, L"mode", L"host") && ini_is(&p, L"name", L"Ann") && ini_is(&p, L"port", L"50000")
          && ini_is(&p, L"upnp", L"0") && ini_is(&p, L"relay", L"relay.example:47775"));
    CHECK(!find(p.ini, p.nIni, L"host") && !find(p.ini, p.nIni, L"gender") && !find(p.ini, p.nIni, L"guest_slot"));
    CHECK(env_is(&p, L"RF4MP_MODE", NULL));

    /* join as this PC's player: host, gender, and guest_slot deleted */
    s = base(LC_JOIN);
    wcscpy(s.host, L"203.0.113.7"); wcscpy(s.name, L"Bo"); s.gender = LC_FREY;
    lc_plan(&s, &p);
    CHECK(ini_is(&p, L"mode", L"guest") && ini_is(&p, L"host", L"203.0.113.7") && ini_is(&p, L"name", L"Bo")
          && ini_is(&p, L"gender", L"frey") && ini_is(&p, L"guest_slot", NULL) && ini_is(&p, L"relay", L"")
          && ini_is(&p, L"port", L"47774"));
    CHECK(!find(p.ini, p.nIni, L"upnp"));
    s.gender = LC_GENDER_SAVED;
    lc_plan(&s, &p);
    CHECK(ini_is(&p, L"gender", NULL));                  /* as saved = no key, as charmodel.c writes it */
    s.gender = LC_LEST;
    lc_plan(&s, &p);
    CHECK(ini_is(&p, L"gender", L"lest"));

    /* an extra guest game on this PC: no ini write at all, everything as variables */
    s = base(LC_JOIN);
    s.slot = 2;
    lc_plan(&s, &p);
    CHECK(p.nIni == 0);
    CHECK(env_is(&p, L"RF4MP_MODE", L"guest") && env_is(&p, L"RF4MP_HOST", L"127.0.0.1") && env_is(&p, L"RF4MP_GUEST_SLOT", L"2")
          && env_is(&p, L"RF4MP_PORT", L"47774") && env_is(&p, L"RF4MP_GENDER", L"none")
          && env_is(&p, L"RF4MP_NAME", NULL) && env_is(&p, L"RF4MP_RELAY", NULL));
    s.slot = 3; wcscpy(s.host, L"192.168.1.20"); wcscpy(s.name, L"Player 4"); s.gender = LC_LEST; wcscpy(s.relay, L"r:1");
    lc_plan(&s, &p);
    CHECK(env_is(&p, L"RF4MP_HOST", L"192.168.1.20") && env_is(&p, L"RF4MP_GUEST_SLOT", L"3") && env_is(&p, L"RF4MP_NAME", L"Player 4")
          && env_is(&p, L"RF4MP_GENDER", L"lest") && env_is(&p, L"RF4MP_RELAY", L"r:1"));
    CHECK(!wcscmp(lc_slot_name(2), L"Player 3") && !wcscmp(lc_slot_name(3), L"Player 4"));

    /* a slot on a host start is not an extra guest: the ini path */
    s = base(LC_HOST); s.slot = 2;
    lc_plan(&s, &p);
    CHECK(ini_is(&p, L"mode", L"host") && env_is(&p, L"RF4MP_GUEST_SLOT", NULL));

    /* the fallback without the ini */
    s = base(LC_JOIN); wcscpy(s.host, L"h"); s.gender = LC_FREY;
    lc_plan_env_only(&s, &p);
    CHECK(p.nIni == 0 && env_is(&p, L"RF4MP_MODE", L"guest") && env_is(&p, L"RF4MP_HOST", L"h")
          && env_is(&p, L"RF4MP_GENDER", L"frey") && env_is(&p, L"RF4MP_GUEST_SLOT", L"1") && env_is(&p, L"RF4MP_NAME", NULL));
    s = base(LC_SOLO);
    lc_plan_env_only(&s, &p);
    CHECK(env_is(&p, L"RF4MP_MODE", L"off") && env_is(&p, L"RF4MP_HOST", NULL));
}

/* ------------------------------------------------------------------ a real ini file */

static void ini_get(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n)
{
    GetPrivateProfileStringW(L"mp", key, def, out, (DWORD)n, (const wchar_t *)ctx);
}

static int file_has(const wchar_t *path, const char *text)
{
    static char buf[16384];
    FILE *f = _wfopen(path, L"rb");
    size_t n;
    if (!f) return 0;
    n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, text) != NULL;
}

/* The field a plan op stands for (ini key or RF4MP_ variable); 0 = mode (the cards, always shown). */
static unsigned field_of(const wchar_t *key)
{
    if (!wcsncmp(key, L"RF4MP_", 6)) key += 6;
    if (lc_ieq(key, L"mode")) return 0;
    if (lc_ieq(key, L"host")) return LCF_HOST;
    if (lc_ieq(key, L"name")) return LCF_NAME;
    if (lc_ieq(key, L"gender")) return LCF_GENDER;
    if (lc_ieq(key, L"relay")) return LCF_RELAY;
    if (lc_ieq(key, L"port")) return LCF_PORT;
    if (lc_ieq(key, L"upnp")) return LCF_UPNP;
    if (lc_ieq(key, L"guest_slot")) return 0;   /* only cleared now: a second guest game picks its number itself */
    if (lc_ieq(key, L"ignore_version")) return LCF_IGNOREVER;
    if (lc_ieq(key, L"ap_trust_host")) return LCF_APTRUST;
    if (lc_ieq(key, L"password")) return LCF_PASSWORD;
    return 0x8000;   /* a key no field stands for */
}

/* Every value a start writes (not the cleared variables) comes from a field the mode shows. */
static int plan_fields_shown(const LcPlan *p, int mode)
{
    unsigned used = lc_fields_used(mode);
    int i;
    for (i = 0; i < p->nIni; i++) if ((field_of(p->ini[i].key) & ~used) != 0) return 0;
    for (i = 0; i < p->nEnv; i++) if (!p->env[i].del && (field_of(p->env[i].key) & ~used) != 0) return 0;
    return 1;
}

static void test_fields(void)
{
    LcSettings s;
    static LcPlan p;
    wchar_t sum[200];
    int slot;

    /* solo: the cards, Advanced with only the game fixes under it, the hint and the buttons */
    CHECK(lc_fields(LC_SOLO, 0) == LCF_ADVANCED && lc_fields(LC_SOLO, 1) == (LCF_ADVANCED | LCF_FIXES));
    CHECK(lc_fields_used(LC_SOLO) == 0);   /* the fixes are [fixes], not [mp]: no [mp] key for solo */
    /* host: the name; port, UPnP, relay and the fixes only under an open Advanced; never the join fields */
    CHECK(lc_fields(LC_HOST, 0) == (LCF_NAME | LCF_ADVANCED));
    CHECK(lc_fields(LC_HOST, 1) == (LCF_NAME | LCF_ADVANCED | LCF_PORT | LCF_UPNP | LCF_RELAY | LCF_IGNOREVER | LCF_PASSWORD | LCF_APTRUST | LCF_FIXES));
    CHECK(!(lc_fields(LC_HOST, 1) & (LCF_HOST | LCF_GENDER | LCF_SLOT)));
    /* join: address, name, character; relay, port and the extra game under Advanced; never UPnP */
    CHECK(lc_fields(LC_JOIN, 0) == (LCF_HOST | LCF_NAME | LCF_GENDER | LCF_ADVANCED));
    CHECK(lc_fields(LC_JOIN, 1) == (LCF_HOST | LCF_NAME | LCF_GENDER | LCF_ADVANCED | LCF_RELAY | LCF_PORT | LCF_IGNOREVER | LCF_PASSWORD | LCF_APTRUST | LCF_FIXES));
    CHECK(!(lc_fields(LC_JOIN, 1) & LCF_UPNP));
    /* a collapsed Advanced hides exactly the fields under it */
    CHECK((lc_fields(LC_HOST, 1) & ~lc_fields(LC_HOST, 0)) == ((lc_fields_used(LC_HOST) | LCF_FIXES) & LCF_UNDER_ADVANCED));
    CHECK((lc_fields(LC_JOIN, 1) & ~lc_fields(LC_JOIN, 0)) == ((lc_fields_used(LC_JOIN) | LCF_FIXES) & LCF_UNDER_ADVANCED));
    CHECK((lc_fields(LC_SOLO, 1) & ~lc_fields(LC_SOLO, 0)) == LCF_FIXES);

    /* every value Start writes is in a field the mode shows: per mode, the ini plan and the variables-only one */
    s = base(LC_SOLO); lc_plan(&s, &p); CHECK(plan_fields_shown(&p, LC_SOLO));
    lc_plan_env_only(&s, &p); CHECK(plan_fields_shown(&p, LC_SOLO));
    s = base(LC_HOST); wcscpy(s.name, L"Ann"); wcscpy(s.relay, L"r:1");
    lc_plan(&s, &p); CHECK(plan_fields_shown(&p, LC_HOST));
    lc_plan_env_only(&s, &p); CHECK(plan_fields_shown(&p, LC_HOST));
    CHECK(!plan_fields_shown(&p, LC_SOLO));   /* the check itself bites */
    for (slot = 1; slot <= 1; slot++) {   /* the window no longer offers guest 2 / 3 */
        s = base(LC_JOIN); wcscpy(s.host, L"h"); wcscpy(s.name, L"Bo"); wcscpy(s.relay, L"r:1");
        s.gender = LC_FREY; s.slot = slot;
        lc_plan(&s, &p); CHECK(plan_fields_shown(&p, LC_JOIN));
        lc_plan_env_only(&s, &p); CHECK(plan_fields_shown(&p, LC_JOIN));
    }

    /* the hints: one per mode, the extra game its own */
    /* no hint for solo, host or join; only an extra guest game on this PC has one */
    CHECK(!lc_hint(LC_SOLO, 1)[0] && !lc_hint(LC_HOST, 1)[0] && !lc_hint(LC_JOIN, 1)[0]);
    CHECK(wcsstr(lc_hint(LC_JOIN, 2), L"127.0.0.1") != NULL && lc_hint(LC_JOIN, 2) == lc_hint(LC_JOIN, 3));

    /* the collapsed Advanced line names what is under it */
    s = base(LC_SOLO); lc_advanced_summary(&s, sum, 200); CHECK(!sum[0]);
    s = base(LC_HOST); lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port 47774, UPnP on"));
    s.upnp = 0; wcscpy(s.relay, L"relay.example:47775");
    lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port 47774, UPnP off, relay relay.example:47775"));
    s = base(LC_JOIN); s.port = 5000; lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port 5000"));
    s.slot = 3; lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port 5000, guest 3 game"));
    s.port = 0; lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port not valid, guest 3 game"));
    s = base(LC_HOST); wcscpy(s.relay, L"a-rather-long-relay-name.example.org:47775");
    lc_advanced_summary(&s, sum, 16); CHECK(wcslen(sum) == 15);   /* cut to the buffer */
    /* the game fixes switched off are appended (every mode, solo too); the ones on are not listed */
    s = base(LC_SOLO); lc_advanced_summary(&s, sum, 200); lc_fixes_summary(1, 1, 1, sum, 200); CHECK(!sum[0]);
    lc_fixes_summary(0, 1, 0, sum, 200); CHECK(!wcscmp(sum, L"frame limiter off, maze minimap off"));
    s = base(LC_HOST); lc_advanced_summary(&s, sum, 200); lc_fixes_summary(1, 0, 1, sum, 200);
    CHECK(!wcscmp(sum, L"port 47774, UPnP on, Return to Title fix off"));
    /* joinapprove: the session password, as typed, in the ini or (extra game) a variable */
    s = base(LC_JOIN); wcscpy(s.host, L"h"); wcscpy(s.password, L" pw ");
    lc_advanced_summary(&s, sum, 200); CHECK(!wcscmp(sum, L"port 47774, password set"));
    lc_plan(&s, &p); CHECK(ini_is(&p, L"password", L" pw ") && env_is(&p, L"RF4MP_PASSWORD", NULL));
    s.slot = 2; lc_plan(&s, &p); CHECK(p.nIni == 0 && env_is(&p, L"RF4MP_PASSWORD", L" pw "));
    s = base(LC_HOST); lc_plan(&s, &p); CHECK(ini_is(&p, L"password", L""));
}

static void test_real_ini(void)
{
    wchar_t dir[MAX_PATH], ini[MAX_PATH], src[MAX_PATH];
    char iniA[MAX_PATH], v[256];
    static LcPlan p;
    LcSettings s, back;
    DWORD err = 0;
    GetTempPathW(MAX_PATH, dir);
    wcscat(dir, L"rf4mp_launcher_test");
    CreateDirectoryW(dir, NULL);
    _snwprintf(ini, MAX_PATH, L"%s\\rf4mp.ini", dir);
    GetModuleFileNameW(NULL, src, MAX_PATH);             /* build\launcher_test.exe -> ..\src\rf4mp_default.ini */
    *wcsrchr(src, L'\\') = 0;
    *wcsrchr(src, L'\\') = 0;
    wcscat(src, L"\\src\\rf4mp_default.ini");
    CHECK(CopyFileW(src, ini, FALSE));
    WideCharToMultiByte(CP_ACP, 0, ini, -1, iniA, MAX_PATH, NULL, NULL);
    WritePrivateProfileStringA("mp", "gender", "lest", iniA);
    WritePrivateProfileStringA("mp", "guest_slot", "2", iniA);
    WritePrivateProfileStringA("mp", "guest_id", "0123456789ABCDEF", iniA);

    lc_load(&s, ini_get, ini);
    CHECK(s.mode == LC_JOIN && !s.host[0] && !wcscmp(s.name, L"Player") && s.gender == LC_LEST && s.slot == 2);

    /* join as this PC's player */
    s.slot = 1;
    wcscpy(s.host, L"ABCD-EFGH-IJKL");
    wcscpy(s.name, L"Mika");
    s.gender = LC_GENDER_SAVED;
    s.port = 47800;
    lc_plan(&s, &p);
    SetEnvironmentVariableW(L"RF4MP_HOST", L"inherited");   /* would override the ini: the plan clears it */
    CHECK(lc_apply(&p, ini, &err));
    GetPrivateProfileStringA("mp", "mode", "", v, sizeof v, iniA);  CHECK(!strcmp(v, "guest"));
    GetPrivateProfileStringA("mp", "host", "", v, sizeof v, iniA);  CHECK(!strcmp(v, "ABCD-EFGH-IJKL"));
    GetPrivateProfileStringA("mp", "port", "", v, sizeof v, iniA);  CHECK(!strcmp(v, "47800"));
    GetPrivateProfileStringA("mp", "gender", "x", v, sizeof v, iniA); CHECK(!strcmp(v, "x"));     /* deleted */
    GetPrivateProfileStringA("mp", "guest_slot", "1", v, sizeof v, iniA); CHECK(!strcmp(v, "1")); /* deleted */
    GetPrivateProfileStringA("mp", "guest_id", "", v, sizeof v, iniA); CHECK(!strcmp(v, "0123456789ABCDEF"));
    GetPrivateProfileStringA("mp", "stun", "", v, sizeof v, iniA);  CHECK(!strcmp(v, "stun.l.google.com:19302"));
    GetPrivateProfileStringA("fixes", "return_to_title_fix", "", v, sizeof v, iniA); CHECK(!strcmp(v, "1"));
    CHECK(!GetEnvironmentVariableA("RF4MP_HOST", v, sizeof v));
    CHECK(file_has(ini, "; RF4S multiplayer settings."));   /* comments stay */
    CHECK(file_has(ini, "; your name above your character"));
    lc_load(&back, ini_get, ini);
    CHECK(back.mode == LC_JOIN && !wcscmp(back.host, s.host) && !wcscmp(back.name, L"Mika") && back.port == 47800
          && back.gender == LC_GENDER_SAVED && back.slot == 1 && back.upnp == 1);

    /* host: upnp off; host= stays for the next join */
    s = back;
    s.mode = LC_HOST;
    s.upnp = 0;
    lc_plan(&s, &p);
    CHECK(lc_apply(&p, ini, &err));
    lc_load(&back, ini_get, ini);
    CHECK(back.mode == LC_HOST && back.upnp == 0 && !wcscmp(back.host, L"ABCD-EFGH-IJKL"));

    /* an extra guest game: the file is not written */
    {
        WIN32_FILE_ATTRIBUTE_DATA a0, a1;
        GetFileAttributesExW(ini, GetFileExInfoStandard, &a0);
        s = back;
        s.mode = LC_JOIN;
        s.slot = 3;
        s.host[0] = 0;
        wcscpy(s.name, lc_slot_name(3));
        lc_plan(&s, &p);
        Sleep(20);
        CHECK(lc_apply(&p, ini, &err));
        GetFileAttributesExW(ini, GetFileExInfoStandard, &a1);
        CHECK(!CompareFileTime(&a0.ftLastWriteTime, &a1.ftLastWriteTime));
        GetEnvironmentVariableA("RF4MP_MODE", v, sizeof v);       CHECK(!strcmp(v, "guest"));
        GetEnvironmentVariableA("RF4MP_HOST", v, sizeof v);       CHECK(!strcmp(v, "127.0.0.1"));
        GetEnvironmentVariableA("RF4MP_GUEST_SLOT", v, sizeof v); CHECK(!strcmp(v, "3"));
        GetEnvironmentVariableA("RF4MP_NAME", v, sizeof v);       CHECK(!strcmp(v, "Player 4"));
        GetEnvironmentVariableA("RF4MP_GENDER", v, sizeof v);     CHECK(!strcmp(v, "none"));
    }

    /* a name outside ASCII survives the ini (hud.cpp reads name= with GetPrivateProfileStringW) */
    s = back;
    s.mode = LC_HOST;
    wcscpy(s.name, L"J\x00f6rg");
    lc_plan(&s, &p);
    CHECK(lc_apply(&p, ini, &err));
    {
        wchar_t w[64];
        GetPrivateProfileStringW(L"mp", L"name", L"", w, 64, ini);
        CHECK(!wcscmp(w, L"J\x00f6rg"));
    }

    /* a file that cannot be written: lc_apply says so (the window then starts through variables) */
    SetFileAttributesW(ini, FILE_ATTRIBUTE_READONLY);
    lc_plan(&s, &p);
    err = 0;
    CHECK(!lc_apply(&p, ini, &err) && err != 0);
    SetFileAttributesW(ini, FILE_ATTRIBUTE_NORMAL);

    DeleteFileW(ini);
    RemoveDirectoryW(dir);
}

int main(void)
{
    test_parsers();
    test_load();
    test_check_and_plans();
    test_fields();
    test_real_ini();
    printf("launcher_test: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
