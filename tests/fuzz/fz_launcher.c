/* fz_launcher - launcher_cfg.h: the launcher window's ini reading (lc_load with every [mp] value from the
 * input, as GetPrivateProfileStringW hands them over: at most n - 1 characters), the parsers, the start
 * check, both plans (lc_plan, lc_plan_env_only), the hint and the Advanced summary. The input is the
 * values separated by '\n' (mode, host, relay, name, gender, port, upnp, ignore_version, guest_slot);
 * a byte >= 0x80 starts a two-byte UTF-16 unit. Seeds: the values launcher_test.c loads. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "fuzz.h"
#include "../../src/launcher_cfg.h"

static const wchar_t *const k_keys[] = { L"mode", L"host", L"relay", L"name", L"gender", L"port", L"upnp", L"ignore_version", L"guest_slot" };
#define NKEYS 9
static wchar_t s_val[NKEYS][1024];
static int     s_have[NKEYS];

static void get(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n)
{
    int i;
    const wchar_t *v = def;
    (void)ctx;
    for (i = 0; i < NKEYS; i++) if (!wcscmp(key, k_keys[i]) && s_have[i]) v = s_val[i];
    lc_copy(out, n, v);   /* GetPrivateProfileStringW: truncated to n - 1 characters, NUL-terminated */
}

const char *fuzz_name(void) { return "launcher"; }

static const char *const k_seeds[] = {
    "guest\nENTER-HOST-ADDRESS-HERE\n\nPlayer\nlest\n47774\n1\n0\n1",
    "host\n\nrelay.example:47775\nHost Name\n\n1\n0\n1\n",
    "GUEST\n  ABCDE-FGHJK-MNPQR-STVWX \n\n\nFrey\n65535\n0\n1\n3",
    "guest\n127.0.0.1:47774\nr:1\nX\nnone\n65536\n\n\n2",
    "off\n\n\n\n\n0\nabc\n-1\n7",
};

void fuzz_init(void)
{
    size_t i;
    for (i = 0; i < sizeof k_seeds / sizeof *k_seeds; i++) fuzz_seed(k_seeds[i], strlen(k_seeds[i]));
    fuzz_token("guest", 5); fuzz_token("host", 4); fuzz_token("local", 5); fuzz_token("lest", 4); fuzz_token("frey", 4);
    fuzz_token("65535", 5); fuzz_token("ENTER-HOST-ADDRESS-HERE", 23); fuzz_token("\r\n", 2); fuzz_token("\t", 1);
    fuzz_set_max(3000);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    LcSettings s;
    LcPlan p;
    wchar_t sum[256];
    size_t i = 0;
    int k, o;
    memset(s_have, 0, sizeof s_have);
    for (k = 0; k < NKEYS && i <= n; k++) {
        o = 0;
        while (i < n && data[i] != '\n' && o < 1023) {
            if (data[i] >= 0x80 && i + 1 < n) { s_val[k][o++] = (wchar_t)(data[i] << 8 | data[i + 1]); i += 2; }
            else s_val[k][o++] = (wchar_t)data[i++];
            if (!s_val[k][o - 1]) s_val[k][o - 1] = L' ';
        }
        s_val[k][o] = 0;
        s_have[k] = 1;
        while (i < n && data[i] != '\n') i++;
        i++;
    }
    lc_load(&s, get, NULL);
    if (wcslen(s.host) >= LC_HOST_CH || wcslen(s.relay) >= LC_RELAY_CH || wcslen(s.name) >= LC_NAME_CH) fuzz_fail("a loaded value not terminated");
    if (s.port < 1 || s.port > 65535 || (s.slot != 1 && s.slot != 2 && s.slot != 3)) fuzz_fail("port %d / slot %d out of range", s.port, s.slot);
    lc_check(&s);
    lc_hint(s.mode, s.slot);
    lc_fields(s.mode, 1);
    lc_plan(&s, &p);
    if (p.nIni > LC_MAX_OPS || p.nEnv > LC_MAX_OPS) fuzz_fail("plan with %d / %d ops", p.nIni, p.nEnv);
    lc_plan_env_only(&s, &p);
    if (p.nIni > LC_MAX_OPS || p.nEnv > LC_MAX_OPS) fuzz_fail("env plan with %d / %d ops", p.nIni, p.nEnv);
    s.mode = LC_JOIN; s.slot = 3;
    lc_plan(&s, &p);
    if (p.nEnv > LC_MAX_OPS) fuzz_fail("extra-guest plan with %d ops", p.nEnv);
    lc_advanced_summary(&s, sum, 256);
    lc_advanced_summary(&s, sum, 8);
    if (wcslen(sum) >= 8) fuzz_fail("summary past its buffer");
    for (k = 0; k < NKEYS; k++) { lc_parse_port(s_val[k]); lc_parse_mode(s_val[k]); lc_parse_gender(s_val[k]); lc_trim(s_val[k]); }
    lc_window_wanted(0, s_val[0]);
}
