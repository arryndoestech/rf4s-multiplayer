/* fz_apsession - apsession_logic.h: ap_parse (the host's ap_session.json, which reaches a guest as
 * M_APSESSION) and then ap_sync against a fake image (apply, keep, restore), as apsession.c does with a
 * parsed file. Seeds: tests\data\ap_session_sample.json and the small documents of apsession_test.c. */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/apsession_logic.h"

#define IMG 0x1000000
static uint8_t *s_mem;               /* the running image; RF4S.exe's own bytes = pristine_byte() */
static uint8_t  s_caves[16384];
static int      s_caveUsed;
static struct { uint32_t rva; int n; } s_touch[2048];
static int      s_ntouch, s_touchAll;
static ApSession *s_sess;

static uint8_t pristine_byte(uint32_t i) { return (uint8_t)(i * 7 + 3); }
static void touch(uint32_t rva, int n)
{
    if (s_ntouch < 2048) { s_touch[s_ntouch].rva = rva; s_touch[s_ntouch++].n = n; }
    else s_touchAll = 1;
}
static int in_img(uint32_t rva, int n) { return n >= 0 && rva <= IMG && (uint32_t)n <= IMG - rva; }
static int t_read(void *c, uint32_t rva, uint8_t *b, int n)
{
    (void)c;
    if (!in_img(rva, n)) fuzz_fail("read outside the image: +%X %d", rva, n);
    memcpy(b, s_mem + rva, (size_t)n);
    return 1;
}
static int t_write(void *c, uint32_t rva, const uint8_t *b, int n)
{
    (void)c;
    if (!in_img(rva, n)) fuzz_fail("write outside the image: +%X %d", rva, n);
    touch(rva, n);
    memcpy(s_mem + rva, b, (size_t)n);
    return 1;
}
static int t_pristine(void *c, uint32_t rva, uint8_t *b, int n)
{
    int i;
    (void)c;
    if (!in_img(rva, n)) fuzz_fail("pristine read outside the image: +%X %d", rva, n);
    for (i = 0; i < n; i++) b[i] = pristine_byte(rva + (uint32_t)i);
    return 1;
}
static uint8_t *t_cave_get(void *c, int size)
{
    int cap = (size + 15) & ~15;
    uint8_t *p;
    (void)c;
    if (size <= 0 || size > AP_MAX_CODE) fuzz_fail("cave of %d bytes", size);
    if (s_caveUsed + cap > (int)sizeof s_caves) return NULL;
    p = s_caves + s_caveUsed;
    s_caveUsed += cap;
    return p;
}
static void t_cave_put(void *c, uint8_t *cave)
{
    (void)c;
    if (cave < s_caves || cave >= s_caves + sizeof s_caves) fuzz_fail("cave_put of a foreign pointer");
}
static void t_log(void *c, const char *line) { (void)c; (void)line; }

static void restore_image(void)
{
    int i;
    uint32_t k;
    if (s_touchAll) { for (k = 0; k < IMG; k++) s_mem[k] = pristine_byte(k); }
    else for (i = 0; i < s_ntouch; i++) for (k = 0; k < (uint32_t)s_touch[i].n; k++) s_mem[s_touch[i].rva + k] = pristine_byte(s_touch[i].rva + k);
    s_ntouch = 0; s_touchAll = 0;
}

const char *fuzz_name(void) { return "apsession"; }

static const char *const k_seeds[] = {
    "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"9090\"},{\"name\":\"b\",\"rva\":\"0x1001\",\"bytes\":\"90\"}]}",
    "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3C3C3C3C3C3C3C3C3C3C3C3\",\"rva_fixups\":[{\"at\":0,\"rva\":\"0x10\"},{\"at\":4,\"rva\":\"0x10\"}]}]}",
    "{\"format\":1,\"revision\":1,\"x\":[[[[[[[1]]]]]]]}",
    "\xEF\xBB\xBF{ \"format\" : 1, \"revision\" : 7, \"client\": {\"v\": [1, 2.5e3, -4, null, true, \"x\"]},"
    " \"patches\": [ {\"name\": \"A\\u00e9\\\"\\n\", \"rva\": 4096, \"bytes\": \"9090\", \"original\": null, \"note\": 1},"
    " {\"name\": \"B\", \"rva\": \"0x1000\", \"bytes\": \"9090\"} ], \"injects\": [] }",
    "{\"format\":1,\"revision\":0,\"patches\":[{\"name\":\"h\",\"rva\":\"0xabcdef\",\"bytes\":\"aBcD\",\"original\":\"0000\",\"host_only\":false}]}",
    "{\"revision\":2,\"options\":{},\"apworld_version\":\"0.4.0\",\"injects\":["
    "{\"name\":\"f\",\"rva\":\"0x4000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"48A10000000000000000C3\",\"rva_fixup\":{\"at\":2,\"rva\":\"0x10\"}},"
    "{\"name\":\"f\",\"rva\":\"0x4000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"48A10000000000000000C3\",\"rva_fixup\":{\"at\":2,\"rva\":\"0x10\"}},"
    "{\"name\":\"g\",\"rva\":\"0x5000\",\"reg\":\"r14\",\"pad\":3,\"code\":\"C3\",\"rva_fixup\":null}]}",
    "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"u\",\"rva\":\"0x4000\",\"reg\":\"rdx\",\"pad\":0,\"code\":\"48A13412F6F77F000000C3\"}],"
    "\"patches\":[{\"name\":\"Savemod_1\",\"rva\":\"0x254E0A\",\"bytes\":\"E9D001000090\",\"host_only\":false}]}",
    "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"p\",\"rva\":\"0x6000\",\"bytes\":\"48BA0003F6F77F00000090\"},"
    "{\"name\":\"d\",\"rva\":\"0x9000\",\"bytes\":\"48BA0003F6F77F00000090\"}]}",
    "{\"format\":1,\"revision\":3,\"injects\":[{\"name\":\"s\",\"rva\":\"0x185C26\",\"reg\":\"rcx\",\"pad\":2,"
    "\"code\":\"48B83CACE90000000000C348A13CACE9F6F77F0000C3\",\"rva_fixups\":[{\"at\":2,\"rva\":\"0xE9AC3C\"}]}]}",
};
static const char *const k_tokens[] = {
    "\"format\"", "\"seed\"", "\"revision\"", "\"bundlePatch1_moved\"", "\"patches\"", "\"injects\"", "\"name\"",
    "\"rva\"", "\"bytes\"", "\"original\"", "\"host_only\"", "\"reg\"", "\"pad\"", "\"code\"", "\"rva_fixups\"",
    "\"rva_fixup\"", "\"at\"", "\"rax\"", "\"rcx\"", "\"rdx\"", "\"r14\"", "true", "false", "null", "\"0x", "\\u",
    "48B8", "48A1", "49BE", "C3", "\"0xE9AC3C\"", "\"0x254E0A\"", "4294967295", "1e5", "-0", "[]", "{}", "\":",
};

void fuzz_init(void)
{
    FILE *f = fopen("data\\ap_session_sample.json", "rb");
    size_t i;
    uint32_t k;
    if (f) {
        static char buf[65536];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        fuzz_seed(buf, n);
    } else fprintf(stderr, "fz_apsession: data\\ap_session_sample.json not found (run from tests\\)\n");
    for (i = 0; i < sizeof k_seeds / sizeof *k_seeds; i++) fuzz_seed(k_seeds[i], strlen(k_seeds[i]));
    for (i = 0; i < sizeof k_tokens / sizeof *k_tokens; i++) fuzz_token(k_tokens[i], strlen(k_tokens[i]));
    fuzz_set_max(20000);
    s_mem = (uint8_t *)malloc(IMG);
    s_sess = (ApSession *)malloc(sizeof *s_sess);
    for (k = 0; k < IMG; k++) s_mem[k] = pristine_byte(k);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    ApSession *s = s_sess;
    char why[160];
    ApEnv e;
    ApState st;
    ApResult r;
    int i, k;
    if (!ap_parse((const char *)data, n, s, why, sizeof why)) return;
    /* what the parser promises its callers */
    if (s->npatch > AP_MAX_PATCHES || s->ninject > AP_MAX_INJECTS || s->blob_len > AP_BLOB_MAX) fuzz_fail("counts out of range");
    for (i = 0; i < s->npatch; i++) {
        const ApPatch *p = &s->patch[i];
        if (!p->len || p->len > AP_MAX_PATCH || p->bytes + p->len > s->blob_len || (p->has_orig && p->orig + p->len > s->blob_len) || p->rva >= AP_MAX_RVA)
            fuzz_fail("patch %d out of its blob or range", i);
    }
    for (i = 0; i < s->ninject; i++) {
        const ApInject *j = &s->inject[i];
        if (!j->code_len || j->code_len > AP_MAX_CODE || j->code + j->code_len > s->blob_len || j->reg > AP_R14 || j->pad > AP_MAX_PAD || j->nfix > AP_MAX_FIXUPS)
            fuzz_fail("inject %d out of range", i);
        for (k = 0; k < j->nfix; k++) if (j->fix[k].at + 8 > j->code_len) fuzz_fail("inject %d fixup %d past its code", i, k);
    }
    /* the patches' originals are what this "game" holds, so the apply paths run */
    for (i = 0; i < s->npatch; i++)
        if (s->patch[i].has_orig && in_img(s->patch[i].rva, s->patch[i].len)) {
            touch(s->patch[i].rva, s->patch[i].len);
            memcpy(s_mem + s->patch[i].rva, s->blob + s->patch[i].orig, s->patch[i].len);
        }
    memset(&e, 0, sizeof e);
    e.base = 0x7FF612340000ull;
    e.image_size = IMG;
    e.code_lo = 0x1000; e.code_hi = 0x400000;
    e.read = t_read; e.write = t_write; e.pristine = t_pristine;
    e.cave_get = t_cave_get; e.cave_put = t_cave_put; e.log = t_log;
    memset(&st, 0, sizeof st);
    s_caveUsed = 0;
    ap_sync(&st, s, &e, &r);
    ap_sync(&st, s, &e, &r);      /* everything kept */
    if (s->npatch) ap_add_patch(s, "extra", s->patch[0].rva + 1, (const uint8_t *)"\x90\x90", 2);
    ap_sync(&st, s, &e, &r);
    ap_sync(&st, NULL, &e, &r);   /* everything back */
    for (k = 0; k < st.n; k++) ap_rec_free(&st.rec[k]);
    free(st.rec);
    restore_image();
}
