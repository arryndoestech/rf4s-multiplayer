/* fz_sidecar - sidecar.c, the guests' per-slot file rf4_sNN_mp.sav (DESIGN.md section 6): the input is
 * written as the file, then sidecar_load (for the ids it names and an unknown one) and sidecar_store
 * (which keeps every other record) run on it. The fixup puts the right CRC-32 into most inputs, so the
 * record walk behind the checksum is reached (the record count at +6 is outside the CRC). Seeds: files
 * written by sidecar_store. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "fuzz.h"
#include "../../src/sidecar.c"

void mp_log(const char *fmt, ...) { (void)fmt; }

static char s_path[MAX_PATH];

const char *fuzz_name(void) { return "sidecar"; }

static void fix_crc(uint8_t *d, size_t *n, size_t cap)
{
    uint32_t c;
    (void)cap;
    if (*n < 12 || (d[*n - 1] & 7) == 0) return;   /* 1 in 8 keeps its (probably wrong) CRC */
    c = crc32_buf(d + 12, *n - 12);
    memcpy(d + 8, &c, 4);
}

static void seed_file(void)
{
    FILE *f = fopen(s_path, "rb");
    uint8_t buf[4096];
    size_t n;
    if (!f) return;
    n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    fuzz_seed(buf, n);
}

void fuzz_init(void)
{
    uint8_t a[300], b[40];
    int i;
    snprintf(s_path, sizeof s_path, "%s\\rf4_s01_mp.sav", fuzz_workdir());
    for (i = 0; i < 300; i++) a[i] = (uint8_t)i;
    memset(b, 0xAB, sizeof b);
    DeleteFileA(s_path);
    sidecar_store(s_path, 0x1111, a, 30);
    seed_file();
    sidecar_store(s_path, 0x2222, b, sizeof b);
    sidecar_store(s_path, 0x3333, a, 0);
    seed_file();
    fuzz_set_fixup(fix_crc);
    fuzz_token("RF4G", 4);
    fuzz_token("\x11\x11\x00\x00\x00\x00\x00\x00", 8);
    fuzz_token("\x22\x22\x00\x00\x00\x00\x00\x00", 8);
    fuzz_set_max(4096);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static uint8_t out[1 << 20];
    uint32_t len = 0, size = 0;
    const uint8_t *p;
    FILE *f;
    /* the walk itself, on the input as a validated buffer would be */
    if (n >= 12) {
        p = sc_find(data, (uint32_t)n, 0x2222, &len);
        if (p && (p < data + 12 || len > n || p + len > data + n)) fuzz_fail("sc_find gave a record outside the file");
        sc_find(data, (uint32_t)n, 0x9999, &len);
    }
    /* through the file (every fourth length: the file round trip is slow) */
    if (n & 3 || !(f = fopen(s_path, "wb"))) return;
    fwrite(data, 1, n, f);
    fclose(f);
    if (sidecar_load(s_path, 0x1111, out, sizeof out, &len) && len > sizeof out) fuzz_fail("sidecar_load length %u", len);
    sidecar_load(s_path, 0x2222, out, 16, &len);
    if (sidecar_store(s_path, 0x2222, (const uint8_t *)"new", 3)) {
        uint8_t *b = sc_read(s_path, &size);   /* what it wrote must read back, with the new record */
        if (!b) fuzz_fail("sidecar_store wrote a file that does not validate");
        else if (!sc_find(b, size, 0x2222, &len) || len != 3) fuzz_fail("sidecar_store lost its own record");
        free(b);
    }
}
