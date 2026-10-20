#define _CRT_SECURE_NO_WARNINGS
/* Standalone test of the sidecar container (build: tests\build_tests.bat). */
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <windows.h>
#include "../src/sidecar.h"

void mp_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    const char *path = "sidecar_test.tmp.sav";
    uint8_t a[300], b[50], out[400];
    uint32_t len = 0;
    FILE *f;
    int i;
    for (i = 0; i < 300; i++) a[i] = (uint8_t)i;
    memset(b, 0xAB, sizeof b);
    DeleteFileA(path);

    CHECK(!sidecar_load(path, 1, out, sizeof out, &len));                 /* no file */
    CHECK(sidecar_store(path, 0x1111, a, sizeof a));
    CHECK(sidecar_store(path, 0x2222, b, sizeof b));
    CHECK(sidecar_load(path, 0x1111, out, sizeof out, &len) && len == 300 && !memcmp(out, a, 300));
    CHECK(sidecar_load(path, 0x2222, out, sizeof out, &len) && len == 50 && !memcmp(out, b, 50));
    a[0] = 99;                                                             /* replace record 1 */
    CHECK(sidecar_store(path, 0x1111, a, 10));
    CHECK(sidecar_load(path, 0x1111, out, sizeof out, &len) && len == 10 && out[0] == 99);
    CHECK(sidecar_load(path, 0x2222, out, sizeof out, &len) && len == 50); /* other record kept */
    CHECK(!sidecar_load(path, 0x3333, out, sizeof out, &len));             /* unknown id */
    CHECK(!sidecar_load(path, 0x1111, out, 5, &len));                      /* too small */

    f = fopen(path, "r+b"); fseek(f, 20, SEEK_SET); fputc(0x5A, f); fclose(f);   /* corrupt */
    CHECK(!sidecar_load(path, 0x2222, out, sizeof out, &len));
    DeleteFileA(path);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
