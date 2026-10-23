/* fz_report - report_core.h, the pure parts of the crash and bug reports: the ini cleaning
 * (rc_ini_sanitize, on rf4mp.ini as a player wrote it) into buffers of several sizes, the log tail
 * (rc_tail_start), the exception names and the exit-code check. Seeds: ini text like report_test.c's. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/report_core.h"

const char *fuzz_name(void) { return "report"; }

static const char *const k_seeds[] = {
    "[mp]\r\nmode=host\r\npassword=hunter2\r\nguest_id=0123456789ABCDEF\r\n[fixes]\r\nX=1\r\n",
    "token = abc\nSecret=\nPASSPHRASE=x y z\n=novalue\nnoequals\n",
    "line one\nline two\nline three\n\n\nlast without newline",
    "a=b",
};

void fuzz_init(void)
{
    size_t i;
    for (i = 0; i < sizeof k_seeds / sizeof *k_seeds; i++) fuzz_seed(k_seeds[i], strlen(k_seeds[i]));
    fuzz_token("password", 8); fuzz_token("secret", 6); fuzz_token("token", 5); fuzz_token("=", 1); fuzz_token("\r\n", 2);
    fuzz_set_max(4096);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static const int caps[] = { 1, 2, 9, 10, 64, 100000 };
    const char *in = (const char *)data;
    char *out;
    int i, k, len = (int)n;
    for (i = 0; i < (int)(sizeof caps / sizeof *caps); i++) {
        out = (char *)malloc((size_t)caps[i]);
        if (!out) return;
        k = rc_ini_sanitize(in, len, out, caps[i]);
        if (k < 0 || k >= caps[i] || out[k] != 0) fuzz_fail("rc_ini_sanitize gave %d into %d", k, caps[i]);
        free(out);
    }
    for (i = 0; i < 6; i++) {
        k = rc_tail_start(in, len, i);
        if (k < 0 || k > len) fuzz_fail("rc_tail_start gave %d of %d", k, len);
    }
    if (n >= 8) {
        uint32_t code;
        uint8_t bmp[54];
        char stamp[32];
        memcpy(&code, data, 4);
        rc_exception_name(code);
        rc_exit_is_crash(code);
        rc_access_kind(data[4]);
        rc_bmp_header(bmp, data[5] * 16 + 1, data[6] * 16 + 1);
        rc_stamp(stamp, (int)sizeof stamp, (int)(code & 0xFFFF), data[4], data[5], data[6], data[7], (int)code);
    }
}
