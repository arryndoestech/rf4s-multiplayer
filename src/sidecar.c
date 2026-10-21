/* Per-slot sidecar file rf4_sNN_mp.sav: the guests' own state, next to the host's slot save.
 * See DESIGN.md section 6. Container only; the payload layout is guest.c's.
 *
 *   +0  "RF4G"  u16 version  u16 record count
 *   +8  u32 CRC-32 of every byte after this field
 *   +12 records: { u64 guest_id; u32 size; u8 payload[size] } ...
 */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "sidecar.h"

#define SC_MAGIC   0x47344652u   /* 'RF4G' */
#define SC_VERSION 1
#define SC_MAX     (1 << 20)

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        int k;
        c ^= *p++;
        for (k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}

/* Reads and validates the whole file. Returns a malloc'd buffer (caller frees) or NULL. */
static uint8_t *sc_read(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b;
    long n;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 12 || n > SC_MAX || !(b = (uint8_t *)malloc(n))) { fclose(f); return NULL; }
    if (fread(b, 1, n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    if (*(uint32_t *)b != SC_MAGIC || *(uint16_t *)(b + 4) != SC_VERSION
        || *(uint32_t *)(b + 8) != crc32_buf(b + 12, n - 12)) {
        mp_log("sidecar %s: bad header or checksum; ignored", path);
        free(b);
        return NULL;
    }
    *size = (uint32_t)n;
    return b;
}

/* Walks the records; returns the payload of `id` (pointer into buf) or NULL. */
static const uint8_t *sc_find(const uint8_t *buf, uint32_t size, uint64_t id, uint32_t *len)
{
    uint32_t off = 12, i, count = *(uint16_t *)(buf + 6);
    for (i = 0; i < count; i++) {
        uint64_t rid;
        uint32_t rlen;
        if (off + 12 > size) return NULL;   /* the count (+6) is outside the CRC: trust only the sizes */
        rid = *(uint64_t *)(buf + off);
        rlen = *(uint32_t *)(buf + off + 8);
        if (rlen > size - off - 12) return NULL;
        if (rid == id) { *len = rlen; return buf + off + 12; }
        off += 12 + rlen;
    }
    return NULL;
}

int sidecar_load(const char *path, uint64_t id, uint8_t *out, uint32_t max, uint32_t *len)
{
    uint32_t size, plen;
    uint8_t *b = sc_read(path, &size);
    const uint8_t *p;
    if (!b) return 0;
    p = sc_find(b, size, id, &plen);
    if (!p || plen > max) { free(b); return 0; }
    memcpy(out, p, plen);
    *len = plen;
    free(b);
    return 1;
}

int sidecar_store(const char *path, uint64_t id, const uint8_t *payload, uint32_t len)
{
    uint32_t oldSize = 0, off, i, count = 0, outLen;
    uint8_t *old = sc_read(path, &oldSize), *out;
    char tmp[MAX_PATH];
    FILE *f;

    outLen = 12 + 12 + len + (old ? oldSize - 12 : 0);
    if (!(out = (uint8_t *)malloc(outLen))) { free(old); return 0; }
    off = 12;
    if (old) {   /* keep every other guest's record */
        uint32_t ro = 12, oc = *(uint16_t *)(old + 6);
        for (i = 0; i < oc; i++) {
            uint64_t rid;
            uint32_t rlen;
            if (ro + 12 > oldSize) break;
            rid = *(uint64_t *)(old + ro);
            rlen = *(uint32_t *)(old + ro + 8);
            if (rlen > oldSize - ro - 12) break;
            if (rid != id) { memcpy(out + off, old + ro, 12 + rlen); off += 12 + rlen; count++; }
            ro += 12 + rlen;
        }
        free(old);
    }
    *(uint64_t *)(out + off) = id;
    *(uint32_t *)(out + off + 8) = len;
    memcpy(out + off + 12, payload, len);
    off += 12 + len;
    count++;
    *(uint32_t *)out = SC_MAGIC;
    *(uint16_t *)(out + 4) = SC_VERSION;
    *(uint16_t *)(out + 6) = (uint16_t)count;
    *(uint32_t *)(out + 8) = crc32_buf(out + 12, off - 12);

    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) { free(out); return 0; }
    if (fwrite(out, 1, off, f) != off) { fclose(f); free(out); DeleteFileA(tmp); return 0; }
    fclose(f);
    free(out);
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileA(tmp); return 0; }
    return 1;
}
