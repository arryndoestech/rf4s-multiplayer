/* Join approval and the session password, the pure parts (src/sha256.h, src/joinauth_logic.h; DESIGN.md
 * section 3 "Join approval and the session password"): SHA-256 against FIPS 180-2, HMAC-SHA256 against
 * RFC 4231, the join answer, the constant-time compare, the wrong-password limiter, the memories of
 * let-in and declined players, and the cleaning of a name from the network.
 * Build + run (from the worktree): cl /nologo /W4 tests\joinauth_test.c /Isrc /Fobuild\ /Fe:build\joinauth_test.exe */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <string.h>
#include "joinauth_logic.h"

static int g_fail;
#define CHECK(cond) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void hex(const uint8_t *d, int n, char *out)
{
    int i;
    for (i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static int sha_is(const void *data, size_t n, const char *want)
{
    uint8_t h[32];
    char s[65];
    sha256(data, n, h);
    hex(h, 32, s);
    if (strcmp(s, want)) printf("  sha256 got %s\n", s);
    return !strcmp(s, want);
}

static int hmac_is(const void *key, size_t kn, const void *msg, size_t mn, const char *want)
{
    uint8_t h[32];
    char s[65];
    hmac_sha256(key, kn, msg, mn, NULL, 0, h);
    hex(h, 32, s);
    if (strcmp(s, want)) printf("  hmac got %s\n", s);
    return !strcmp(s, want);
}

static void test_sha256(void)
{
    static char big[1000000];
    Sha256 st;
    uint8_t a[32], b[32];
    size_t i;
    CHECK(sha_is("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK(sha_is("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK(sha_is("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
                 "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    memset(big, 'a', sizeof big);
    CHECK(sha_is(big, sizeof big, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    /* the same bytes fed in odd pieces */
    sha256(big, 1000, a);
    sha256_init(&st);
    for (i = 0; i < 1000; i += 7) sha256_update(&st, big + i, i + 7 <= 1000 ? 7 : 1000 - i);
    sha256_final(&st, b);
    CHECK(!memcmp(a, b, 32));
    /* every length around the padding boundary agrees with a one-call hash fed byte by byte */
    for (i = 50; i < 70; i++) {
        size_t k;
        sha256(big, i, a);
        sha256_init(&st);
        for (k = 0; k < i; k++) sha256_update(&st, big + k, 1);
        sha256_final(&st, b);
        CHECK(!memcmp(a, b, 32));
    }
}

static void test_hmac(void)
{
    uint8_t k1[20], k6[131], a[32], b[32];
    memset(k1, 0x0b, sizeof k1);
    memset(k6, 0xaa, sizeof k6);
    CHECK(hmac_is(k1, 20, "Hi There", 8, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));                 /* RFC 4231 1 */
    CHECK(hmac_is("Jefe", 4, "what do ya want for nothing?", 28, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));   /* 2 */
    CHECK(hmac_is(k6, 131, "Test Using Larger Than Block-Size Key - Hash Key First", 54,
                  "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"));                                      /* 6 */
    /* the message in two parts = in one */
    hmac_sha256("Jefe", 4, "what do ya want ", 16, "for nothing?", 12, a);
    hmac_sha256("Jefe", 4, "what do ya want for nothing?", 28, NULL, 0, b);
    CHECK(!memcmp(a, b, 32));
}

static void test_answer(void)
{
    uint8_t n1[JA_NONCE_BYTES], n2[JA_NONCE_BYTES], a[32], b[32];
    const uint8_t pw[] = "turnip", pw2[] = "turnips";
    int i;
    for (i = 0; i < JA_NONCE_BYTES; i++) { n1[i] = (uint8_t)i; n2[i] = (uint8_t)(i + 1); }
    ja_mac(pw, 6, n1, 0x1122334455667788ull, a);
    ja_mac(pw, 6, n1, 0x1122334455667788ull, b);
    CHECK(ja_ct_equal(a, b, 32));                                    /* both sides compute the same */
    ja_mac(pw, 6, n2, 0x1122334455667788ull, b);  CHECK(!ja_ct_equal(a, b, 32));   /* another connection */
    ja_mac(pw2, 7, n1, 0x1122334455667788ull, b); CHECK(!ja_ct_equal(a, b, 32));   /* another password */
    ja_mac(pw, 6, n1, 0x1122334455667789ull, b);  CHECK(!ja_ct_equal(a, b, 32));   /* another guest */
    ja_mac(pw, 0, n1, 1, a); ja_mac(pw2, 0, n1, 1, b); CHECK(ja_ct_equal(a, b, 32)); /* no password: the key is empty either way */
    {   /* the definition, spelled out: HMAC(pw, "rf4mp-join-1" | nonce | id LE) */
        uint8_t msg[12 + 16 + 8], want[32];
        memcpy(msg, "rf4mp-join-1", 12);
        memcpy(msg + 12, n1, 16);
        for (i = 0; i < 8; i++) msg[28 + i] = (uint8_t)(0x1122334455667788ull >> (8 * i));
        hmac_sha256(pw, 6, msg, sizeof msg, NULL, 0, want);
        ja_mac(pw, 6, n1, 0x1122334455667788ull, a);
        CHECK(!memcmp(a, want, 32));
    }
    memset(a, 1, 32); memcpy(b, a, 32); b[31] ^= 0x80;
    CHECK(!ja_ct_equal(a, b, 32) && ja_ct_equal(a, a, 32));
}

static void test_limiter(void)
{
    static JlTable t;
    char key[JA_KEY_BYTES];
    uint32_t now = 0xFFFFF000u;   /* across the GetTickCount wrap */
    int i;
    ja_addr_key("203.0.113.7:51234", key);
    CHECK(!strcmp(key, "203.0.113.7"));
    ja_addr_key("240.0.0.3:1", key);
    CHECK(!strcmp(key, "240.0.0.3"));
    ja_addr_key("203.0.113.7:51234", key);
    CHECK(!jl_blocked(&t, key, now));
    for (i = 0; i < JL_MAX_FAILS - 1; i++) { jl_fail(&t, key, now + (uint32_t)i * 1000); CHECK(!jl_blocked(&t, key, now + (uint32_t)i * 1000)); }
    jl_fail(&t, key, now + 4000);
    CHECK(jl_blocked(&t, key, now + 4000));
    CHECK(jl_recent(&t, key, now + 4000) == JL_MAX_FAILS);
    CHECK(!jl_blocked(&t, "198.51.100.1", now + 4000));            /* other addresses are not affected */
    CHECK(jl_blocked(&t, key, now + 59999));                        /* the first failure is still inside the minute */
    CHECK(!jl_blocked(&t, key, now + 60000));                       /* it left the window: one try again */
    jl_fail(&t, key, now + 60001);
    CHECK(jl_blocked(&t, key, now + 60001));                        /* ... and its failure fills it again */
    CHECK(!jl_blocked(&t, key, now + 200000));
    {   /* a full table: the address whose last failure is the oldest makes room */
        char k[JA_KEY_BYTES];
        for (i = 0; i < JL_SLOTS + 4; i++) { sprintf(k, "10.0.0.%d", i); jl_fail(&t, k, now + 300000 + (uint32_t)i); }
        CHECK(jl_recent(&t, "10.0.0.0", now + 300100) == 0);       /* pushed out */
        CHECK(jl_recent(&t, "10.0.0.35", now + 300100) == 1);
    }
}

static void test_memories(void)
{
    static JaTickets s;
    static JaDeclines d;
    uint8_t t1[JA_TICKET_BYTES], t2[JA_TICKET_BYTES], nonce[JA_NONCE_BYTES], mac[32];
    int i;
    for (i = 0; i < JA_TICKET_BYTES; i++) { t1[i] = (uint8_t)(i * 7 + 1); t2[i] = (uint8_t)(i * 5 + 3); }
    memset(nonce, 9, sizeof nonce);
    /* rejoin tickets: only the game that holds the ticket of that guest id proves it */
    CHECK(!ja_ticket_find(&s, 5));
    ja_ticket_set(&s, 5, t1);
    ja_ticket_set(&s, 0, t2);                                       /* no id: nothing kept */
    CHECK(ja_ticket_find(&s, 5) && !ja_ticket_find(&s, 0));
    ja_mac(t1, JA_TICKET_BYTES, nonce, 5, mac);
    CHECK(ja_ticket_proves(&s, 5, nonce, mac));
    CHECK(!ja_ticket_proves(&s, 6, nonce, mac));                    /* another id with the same answer */
    ja_mac(t2, JA_TICKET_BYTES, nonce, 5, mac);
    CHECK(!ja_ticket_proves(&s, 5, nonce, mac));                    /* the id alone, with a guessed ticket */
    memset(mac, 0, sizeof mac);
    CHECK(!ja_ticket_proves(&s, 5, nonce, mac));                    /* no ticket sent */
    ja_ticket_set(&s, 5, t2);                                       /* a new admission: a new ticket */
    ja_mac(t1, JA_TICKET_BYTES, nonce, 5, mac);
    CHECK(!ja_ticket_proves(&s, 5, nonce, mac));                    /* the old one is no longer good */
    for (i = 0; i < JA_TICKETS + 3; i++) ja_ticket_set(&s, 1000 + (uint64_t)i, t1);
    CHECK(!ja_ticket_find(&s, 1000) && ja_ticket_find(&s, 1000 + JA_TICKETS + 2));   /* full: the oldest made room */
    ja_declined_add(&d, 77, "203.0.113.7", 100);
    CHECK(ja_declined_recently(&d, 77, "1.2.3.4", 100 + 59999));    /* by id */
    CHECK(ja_declined_recently(&d, 78, "203.0.113.7", 200));       /* by address (another id from there) */
    CHECK(!ja_declined_recently(&d, 78, "1.2.3.4", 200));
    CHECK(!ja_declined_recently(&d, 77, "203.0.113.7", 100 + 60000));   /* a minute later: asked again */
}

static void test_names(void)
{
    char out[32];
    const char nm[24] = { 'A', 'n', 'n', '\n', 'a' };
    const char *cut = "O\xC3\xA9";   /* "O" + e-acute */
    const char *cut2 = "O\xC3";      /* the e-acute cut in half */
    char full[24];
    ja_clean_name(nm, sizeof nm, out, sizeof out, "A player");      CHECK(!strcmp(out, "Ann a"));
    ja_clean_name(cut, 3, out, sizeof out, "A player");             CHECK(!strcmp(out, "O\xC3\xA9"));
    ja_clean_name(cut2, 2, out, sizeof out, "A player");            CHECK(!strcmp(out, "O"));
    ja_clean_name("", 0, out, sizeof out, "A player");              CHECK(!strcmp(out, "A player"));
    ja_clean_name("  \t", 3, out, sizeof out, "A player");          CHECK(!strcmp(out, "A player"));
    memset(full, 'x', sizeof full);   /* no NUL in the 24 bytes */
    ja_clean_name(full, sizeof full, out, sizeof out, "A player");  CHECK(strlen(out) == 24);
    ja_clean_name(full, sizeof full, out, 8, "A player");           CHECK(strlen(out) == 7);
}

int main(void)
{
    test_sha256();
    test_hmac();
    test_answer();
    test_limiter();
    test_memories();
    test_names();
    if (g_fail) { printf("joinauth_test: %d FAILED\n", g_fail); return 1; }
    printf("joinauth_test: all passed\n");
    return 0;
}
