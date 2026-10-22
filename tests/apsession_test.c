#define _CRT_SECURE_NO_WARNINGS
/* Standalone test of the Archipelago session file and its apply / restore bookkeeping
 * (src/apsession_logic.h; build: tests\build_tests.bat, run from tests\). The game image is a fake one:
 * "disk" holds RF4S.exe's own bytes, "mem" the running copy; caves come from a local buffer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/apsession_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define IMG 0x1000000
static uint8_t *mem, *disk;
static uint8_t  caves[4096];
static int      caveUsed, caveLimit = 4096, caveFree[64], caveFreeN;
static uint32_t ownedRva[8];
static int      ownedLen[8], ownedN, logs;

static int t_read(void *c, uint32_t rva, uint8_t *b, int n) { (void)c; memcpy(b, mem + rva, n); return 1; }
static int t_write(void *c, uint32_t rva, const uint8_t *b, int n) { (void)c; memcpy(mem + rva, b, n); return 1; }
static int t_pristine(void *c, uint32_t rva, uint8_t *b, int n) { (void)c; memcpy(b, disk + rva, n); return 1; }
static int t_owned(void *c, uint32_t rva, int n)
{
    int i;
    (void)c;
    for (i = 0; i < ownedN; i++) if (rva < ownedRva[i] + (uint32_t)ownedLen[i] && ownedRva[i] < rva + (uint32_t)n) return 1;
    return 0;
}
static uint8_t *t_cave_get(void *c, int size)
{
    int cap = (size + 15) & ~15;
    uint8_t *p;
    (void)c;
    if (caveUsed + cap > caveLimit) return NULL;
    p = caves + caveUsed;
    caveUsed += cap;
    return p;
}
static void t_cave_put(void *c, uint8_t *cave) { (void)c; if (caveFreeN < 64) caveFree[caveFreeN++] = (int)(cave - caves); }
static void t_log(void *c, const char *line) { (void)c; logs++; printf("  log: %s\n", line); }

static ApEnv env(void)
{
    ApEnv e;
    memset(&e, 0, sizeof e);
    e.base = 0x7FF612340000ull;
    e.image_size = IMG;
    e.read = t_read; e.write = t_write; e.pristine = t_pristine; e.owned = t_owned;
    e.cave_get = t_cave_get; e.cave_put = t_cave_put; e.log = t_log;
    return e;
}

static char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    char *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    b = (char *)malloc(*n + 1);
    *n = fread(b, 1, *n, f);
    fclose(f);
    return b;
}

static const ApPatch *find_patch(const ApSession *s, const char *name)
{
    int i;
    for (i = 0; i < s->npatch; i++) if (!strcmp(s->patch[i].name, name)) return &s->patch[i];
    return NULL;
}
static const ApInject *find_inject(const ApSession *s, const char *name)
{
    int i;
    for (i = 0; i < s->ninject; i++) if (!strcmp(s->inject[i].name, name)) return &s->inject[i];
    return NULL;
}

/* a fake image whose disk and memory hold each patch's original and random bytes at each inject site */
static void fake_image(const ApSession *s)
{
    int i;
    for (i = 0; i < IMG; i++) disk[i] = (uint8_t)(i * 7 + 3);
    for (i = 0; i < s->npatch; i++)
        if (s->patch[i].has_orig) memcpy(disk + s->patch[i].rva, s->blob + s->patch[i].orig, s->patch[i].len);
    memcpy(mem, disk, IMG);
}

static int parse_str(const char *text, ApSession *s, char *why)
{
    return ap_parse(text, strlen(text), s, why, 160);
}

static void test_sample(ApSession *s)
{
    size_t n;
    char *text = load("data\\ap_session_sample.json", &n), why[160];
    const ApPatch *p;
    const ApInject *j;
    CHECK(text != NULL);
    if (!text) return;
    CHECK(ap_parse(text, n, s, why, sizeof why));
    if (why[0]) printf("  why: %s\n", why);
    CHECK(s->format == 1 && s->revision == 3 && s->bp1_moved == 1);
    CHECK(!strcmp(s->seed, "AP_48213907655120339874"));
    CHECK(s->npatch == 28 && s->ninject == 8 && s->dups == 0);
    p = find_patch(s, "Chest_Shuffle");
    CHECK(p && p->rva == 0x9EFA60 && p->len == 1520 && p->has_orig && !p->host_only);
    p = find_patch(s, "Savemod_1");
    CHECK(p && p->host_only && p->rva == 0x254E0A && p->len == 6);
    p = find_patch(s, "Order Flag Furniture Store");
    CHECK(p && p->len == 4 && !memcmp(s->blob + p->bytes, "\xD2\x05\xCB\x00", 4) && !memcmp(s->blob + p->orig, "\xAE\x05\xCB\x00", 4));
    j = find_inject(s, "generate_fish");
    CHECK(j && j->rva == 0x180CC0 && j->reg == AP_RAX && j->pad == 4 && j->code_len == 31 && j->nfix == 1 && j->fix[0].at == 2 && j->fix[0].rva == 0xE9AC3C);
    j = find_inject(s, "fiersome_sun");
    CHECK(j && j->reg == AP_RDX && j->nfix == 2);
    j = find_inject(s, "ventis_wind");
    CHECK(j && j->reg == AP_R14 && j->pad == 20 && ap_site_len(j->reg, j->pad) == 33);
    j = find_inject(s, "airship_mod");
    CHECK(j && j->nfix == 0);
    free(text);
}

static void test_sites(void)
{
    uint8_t b[96];
    static const uint8_t rcx[] = { 0x48, 0xB9, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0xFF, 0xD1, 0x90, 0x90 };
    static const uint8_t r14[] = { 0x49, 0xBE, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x41, 0xFF, 0xD6, 0x90 };
    CHECK(ap_build_site(AP_RCX, 2, 0x1122334455667788ull, b) == 14 && !memcmp(b, rcx, 14));
    CHECK(ap_build_site(AP_R14, 1, 0x1122334455667788ull, b) == 14 && !memcmp(b, r14, 14));
    CHECK(ap_build_site(AP_RAX, 0, 0, b) == 12 && b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xD0);
    CHECK(ap_build_site(AP_RDX, 0, 0, b) == 12 && b[1] == 0xBA && b[11] == 0xD2);
}

static void test_apply(ApSession *s)
{
    ApEnv e = env();
    ApState st;
    ApResult r;
    const ApPatch *crash = find_patch(s, "Main_Menu_Return_Crash"), *chest = find_patch(s, "Chest_Shuffle"),
                  *doctor = find_patch(s, "Free_Doctor"), *iris = find_patch(s, "Iris Song"), *save = find_patch(s, "Savemod_1");
    const ApInject *fish = find_inject(s, "generate_fish"), *lucky = find_inject(s, "lucky_charm"), *sun = find_inject(s, "fiersome_sun");
    ApSession *s2;
    uint8_t *cave;
    uint64_t a;
    int np, nc, i;

    memset(&st, 0, sizeof st);
    fake_image(s);
    /* the mod's own Return to Title fix already NOPed it (and owns the site); the doctor's bytes differ here;
     * the lucky charm site is one the mod hooked (owned) */
    memset(mem + crash->rva, 0x90, 5);
    ownedRva[0] = crash->rva; ownedLen[0] = 5;
    ownedRva[1] = lucky->rva + 3; ownedLen[1] = 5;
    ownedN = 2;
    mem[doctor->rva] ^= 0xFF;
    logs = 0;
    ap_sync(&st, s, &e, &r);
    CHECK(r.already == 1);                 /* the crash fix */
    CHECK(r.host_only == 2);               /* Savemod_1 / _2 */
    CHECK(r.skipped == 2);                 /* the doctor (bytes differ), lucky_charm (owned) */
    CHECK(r.applied == 28 - 2 - 1 - 1 + 8 - 1);
    CHECK(r.caves == 7);
    ap_counts(&st, &np, &nc);
    CHECK(np == 24 && nc == 7);
    CHECK(!memcmp(mem + chest->rva, s->blob + chest->bytes, chest->len));
    CHECK(!memcmp(mem + save->rva, disk + save->rva, save->len));       /* host only: untouched */
    CHECK(mem[doctor->rva] == (uint8_t)(disk[doctor->rva] ^ 0xFF));       /* skipped: untouched */
    CHECK(!memcmp(mem + lucky->rva, disk + lucky->rva, 14));               /* skipped: untouched */
    /* generate_fish: mov rax, cave; call rax; 4 nops; the cave has this PC's flag address */
    CHECK(mem[fish->rva] == 0x48 && mem[fish->rva + 1] == 0xB8 && mem[fish->rva + 10] == 0xFF && mem[fish->rva + 11] == 0xD0);
    for (i = 12; i < 16; i++) CHECK(mem[fish->rva + i] == 0x90);
    memcpy(&a, mem + fish->rva + 2, 8);
    cave = (uint8_t *)(uintptr_t)a;
    CHECK(cave >= caves && cave < caves + sizeof caves);
    memcpy(&a, cave + 2, 8);
    CHECK(a == e.base + 0xE9AC3C);
    CHECK(!memcmp(cave + 10, s->blob + fish->code + 10, fish->code_len - 10));
    /* fiersome_sun: both fixups */
    memcpy(&a, mem + sun->rva + 2, 8);
    cave = (uint8_t *)(uintptr_t)a;
    for (i = 0; i < sun->nfix; i++) { memcpy(&a, cave + sun->fix[i].at, 8); CHECK(a == e.base + sun->fix[i].rva); }

    /* the same revision again: everything kept, nothing written */
    ap_sync(&st, s, &e, &r);
    CHECK(r.kept == 31 && r.applied == 0 && r.restored == 0);

    /* revision 4: Iris's Song reverted by the client, generate_fish's pad changed */
    s2 = (ApSession *)malloc(sizeof *s2);
    memcpy(s2, s, sizeof *s2);
    s2->revision = 4;
    for (i = 0; i < s2->npatch; i++) if (!strcmp(s2->patch[i].name, "Iris Song")) { memmove(&s2->patch[i], &s2->patch[i + 1], (size_t)(s2->npatch - i - 1) * sizeof s2->patch[0]); s2->npatch--; break; }
    for (i = 0; i < s2->ninject; i++) if (!strcmp(s2->inject[i].name, "generate_fish")) s2->inject[i].pad = 3;
    caveFreeN = 0;
    ap_sync(&st, s2, &e, &r);
    CHECK(r.restored == 2);                 /* iris back to its original; the old fish site back, then the new one in */
    CHECK(r.applied == 1 && r.caves == 1);
    CHECK(!memcmp(mem + iris->rva, disk + iris->rva, iris->len));
    CHECK(caveFreeN == 1);                  /* the old fish cave was given back */
    CHECK(mem[fish->rva + 15] == disk[fish->rva + 15] && mem[fish->rva + 14] == 0x90);   /* 12 + 3 */
    ap_counts(&st, &np, &nc);
    CHECK(np == 23 && nc == 7);

    /* another tool changed the chest table meanwhile: the restore leaves it (and logs it) */
    mem[chest->rva + 100] ^= 0x55;
    logs = 0;
    ap_sync(&st, NULL, &e, &r);
    CHECK(r.restored == 23 + 7 - 1 && logs == 1);
    CHECK(st.n == 0);
    mem[chest->rva + 100] ^= 0x55;
    memcpy(mem + chest->rva, disk + chest->rva, chest->len);
    /* everything else is RF4S.exe's own again, apart from what this test changed by hand */
    mem[doctor->rva] ^= 0xFF;
    memcpy(mem + crash->rva, disk + crash->rva, 5);
    CHECK(!memcmp(mem, disk, IMG));
    free(s2);
    free(st.rec);
    ownedN = 0;
}

static void test_refusals(ApSession *s)
{
    ApEnv e = env();
    ApState st;
    ApResult r;
    const ApInject *fish = find_inject(s, "generate_fish");
    memset(&st, 0, sizeof st);
    fake_image(s);
    /* an inject site some other tool rewrote: refused (no "original" for injects; disk decides) */
    mem[fish->rva + 3] ^= 1;
    /* no code memory: every inject is skipped, patches still go in */
    caveUsed = 0; caveLimit = 0;
    ap_sync(&st, s, &e, &r);
    CHECK(r.caves == 0 && r.skipped == 8 && r.cave_skips == 7);
    caveLimit = sizeof caves;
    ap_sync(&st, NULL, &e, &r);
    mem[fish->rva + 3] ^= 1;
    CHECK(!memcmp(mem, disk, IMG));
    free(st.rec);
}

static void test_reader(ApSession *s)
{
    char why[160];
    static const char *bad[][2] = {
        { "", "'{' expected" },
        { "{\"format\":1,\"revision\":1", "'}' expected" },
        { "{\"format\":1}", "no revision" },
        { "{\"format\":2,\"revision\":1}", "format 2" },
        { "{\"format\":1,\"revision\":1,\"format\":1}", "duplicate key" },
        { "{\"format\":1,\"revision\":-1}", "negative number" },
        { "{\"format\":1,\"revision\":1.5}", "whole number expected" },
        { "{\"format\":1,\"revision\":4294967296}", "number out of range" },
        { "{\"format\":1,\"revision\":1} x", "text after the object" },
        { "{\"format\":1,\"revision\":1,\"bundlePatch1_moved\":1}", "true or false expected" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"909\"}]}", "odd length" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"9G\"}]}", "not a hex digit" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"\"}]}", "length out of bounds" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"1000\",\"bytes\":\"90\"}]}", "rva must be" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"9090\",\"original\":\"90\"}]}", "not as long" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"rva\":\"0x1000\",\"bytes\":\"90\"}]}", "without a name" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"bytes\":\"90\"}]}", "without an rva" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x1000\",\"bytes\":\"9090\"},{\"name\":\"b\",\"rva\":\"0x1001\",\"bytes\":\"90\"}]}", "overlap" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\\u0000\",\"rva\":\"0x1000\",\"bytes\":\"90\"}]}", "\\u0000" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\x01\",\"rva\":\"0x1000\",\"bytes\":\"90\"}]}", "control character" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rbx\",\"pad\":0,\"code\":\"C3\"}]}", "reg must be" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":65,\"code\":\"C3\"}]}", "out of range" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"code\":\"C3\"}]}", "needs rva, reg, pad and code" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3C3C3C3C3C3C3C3\",\"rva_fixups\":[{\"at\":1,\"rva\":\"0x10\"}]}]}", "past the end" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3C3C3C3C3C3C3C3C3C3\",\"rva_fixups\":[{\"at\":0}]}]}", "needs at and rva" },
        { "{\"format\":1,\"revision\":1,\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3C3C3C3C3C3C3C3C3C3C3C3\",\"rva_fixups\":[{\"at\":0,\"rva\":\"0x10\"},{\"at\":4,\"rva\":\"0x10\"}]}]}", "overlapping fixups" },
        { "{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"a\",\"rva\":\"0x2005\",\"bytes\":\"90\"}],\"injects\":[{\"name\":\"i\",\"rva\":\"0x2000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3\"}]}", "overlaps patch" },
        { "{\"format\":1,\"revision\":1,\"x\":[[[[[[[[[[[1]]]]]]]]]]]}", "nested too deep" },
        { "{\"format\":1,\"revision\":1,\"x\":tru}", "unknown word" },
        { "{\"format\":1,\"revision\":1,\"seed\":\"abc}", "unterminated string" },
    };
    int i;
    for (i = 0; i < (int)(sizeof bad / sizeof bad[0]); i++) {
        int ok = parse_str(bad[i][0], s, why);
        if (ok || !strstr(why, bad[i][1])) { printf("FAIL bad[%d]: ok=%d why=\"%s\" (want \"%s\")\n", i, ok, why, bad[i][1]); fails++; }
    }
    /* too large */
    {
        size_t n = AP_MAX_FILE + 1;
        char *big = (char *)malloc(n);
        memset(big, ' ', n);
        CHECK(!ap_parse(big, n, s, why, sizeof why) && strstr(why, "larger"));
        free(big);
    }
    /* accepted: BOM, unknown keys of any shape, original null, rva as a number, escapes, an identical repeat dropped */
    CHECK(parse_str("\xEF\xBB\xBF{ \"format\" : 1, \"revision\" : 7, \"client\": {\"v\": [1, 2.5e3, -4, null, true, \"x\"]},"
                    " \"patches\": [ {\"name\": \"A\\u00e9\\\"\\n\", \"rva\": 4096, \"bytes\": \"9090\", \"original\": null, \"note\": 1},"
                    " {\"name\": \"B\", \"rva\": \"0x1000\", \"bytes\": \"9090\"} ], \"injects\": [] }", s, why));
    CHECK(s->revision == 7 && s->npatch == 1 && s->dups == 1 && !s->patch[0].has_orig && s->patch[0].rva == 0x1000);
    CHECK(!strcmp(s->patch[0].name, "A\xC3\xA9\"\n"));
    CHECK(parse_str("{\"format\":1,\"revision\":0,\"patches\":[{\"name\":\"h\",\"rva\":\"0xabcdef\",\"bytes\":\"aBcD\",\"original\":\"0000\",\"host_only\":false}]}", s, why));
    CHECK(s->patch[0].rva == 0xABCDEF && s->blob[s->patch[0].bytes] == 0xAB && s->blob[s->patch[0].bytes + 1] == 0xCD);
    /* a patch without "original" is checked against the exe's own bytes */
    {
        ApEnv e = env();
        ApState st;
        ApResult r;
        memset(&st, 0, sizeof st);
        CHECK(parse_str("{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"n\",\"rva\":\"0x3000\",\"bytes\":\"C3\"}]}", s, why));
        memset(disk, 0x11, IMG); memcpy(mem, disk, IMG);
        ap_sync(&st, s, &e, &r);
        CHECK(r.applied == 1 && mem[0x3000] == 0xC3);
        ap_sync(&st, NULL, &e, &r);
        CHECK(r.restored == 1 && mem[0x3000] == 0x11);
        mem[0x3000] = 0x22;   /* this PC's game differs from its exe there: refused */
        ap_sync(&st, s, &e, &r);
        CHECK(r.applied == 0 && r.skipped == 1 && mem[0x3000] == 0x22);
        /* outside the image */
        CHECK(parse_str("{\"format\":1,\"revision\":1,\"patches\":[{\"name\":\"o\",\"rva\":\"0xFFFFFF\",\"bytes\":\"C3C3\"}]}", s, why));
        ap_sync(&st, s, &e, &r);
        CHECK(r.skipped == 1 && r.applied == 0);
        free(st.rec);
    }
    /* the AP client's first build: no "format" (read as 1), "rva_fixup" as one object, every inject appended twice */
    CHECK(parse_str("{\"revision\":2,\"options\":{},\"apworld_version\":\"0.4.0\",\"injects\":["
                    "{\"name\":\"f\",\"rva\":\"0x4000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"48A10000000000000000C3\",\"rva_fixup\":{\"at\":2,\"rva\":\"0x10\"}},"
                    "{\"name\":\"f\",\"rva\":\"0x4000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"48A10000000000000000C3\",\"rva_fixup\":{\"at\":2,\"rva\":\"0x10\"}},"
                    "{\"name\":\"g\",\"rva\":\"0x5000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"C3\",\"rva_fixup\":null}]}", s, why));
    CHECK(s->no_format && s->format == 1 && s->ninject == 2 && s->dups == 1 && s->inject[0].nfix == 1 && s->inject[0].fix[0].at == 2 && s->inject[1].nfix == 0);
    {
        ApEnv e = env();
        ApState st;
        ApResult r;
        memset(&st, 0, sizeof st);
        memset(disk, 0x90, IMG); memcpy(mem, disk, IMG);
        /* a cave whose address is not listed (the host's own) and a save-folder patch: both left out here */
        CHECK(parse_str("{\"format\":1,\"revision\":1,\"injects\":["
                        "{\"name\":\"u\",\"rva\":\"0x4000\",\"reg\":\"rax\",\"pad\":0,\"code\":\"48A13412F6F77F000000C3\"}],"
                        "\"patches\":[{\"name\":\"Savemod_1\",\"rva\":\"0x254E0A\",\"bytes\":\"E9D001000090\",\"host_only\":false}]}", s, why));
        ap_sync(&st, s, &e, &r);
        CHECK(r.applied == 0 && r.skipped == 1 && r.host_only == 1 && mem[0x4000] == 0x90 && mem[0x254E0A] == 0x90);
        /* a patch in the code section holding an absolute address: left out; outside the code section: applied */
        e.code_lo = 0x1000; e.code_hi = 0x8000;
        CHECK(parse_str("{\"format\":1,\"revision\":1,\"patches\":["
                        "{\"name\":\"p\",\"rva\":\"0x6000\",\"bytes\":\"48BA0003F6F77F00000090\"},"
                        "{\"name\":\"d\",\"rva\":\"0x9000\",\"bytes\":\"48BA0003F6F77F00000090\"}]}", s, why));
        ap_sync(&st, s, &e, &r);
        CHECK(r.applied == 1 && r.skipped == 1 && mem[0x6000] == 0x90 && mem[0x9000] == 0x48);
        ap_sync(&st, NULL, &e, &r);
        free(st.rec);
    }
}

int main(void)
{
    ApSession *s = (ApSession *)malloc(sizeof *s);
    setvbuf(stdout, NULL, _IONBF, 0);   /* a crash still shows the checks before it */
    mem = (uint8_t *)malloc(IMG);
    disk = (uint8_t *)malloc(IMG);
    if (!s || !mem || !disk) return 1;
    test_sample(s);
    test_sites();
    if (!fails) { test_apply(s); test_refusals(s); }
    test_reader(s);
    printf(fails ? "apsession_test: %d FAILED\n" : "apsession_test: all passed\n", fails);
    free(s); free(mem); free(disk);
    return fails != 0;
}
