/* Standalone test of the thrown-crate friendly-fire rules (src/pvp_crate.h; pvp.c on_puppet_hit,
 * DESIGN.md section 11 "Thrown crates"). Build + run: tests\build_tests.bat */
#include <stdio.h>
#include <string.h>
#include "../src/pvp_crate.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    static PcrSeen s;
    int i;

    /* which owners count */
    CHECK(pcr_classify(0x2042060u, 1) == PCR_HIT);            /* crate as spawned: 0x2000 | 0x2040020 | 0x40 */
    CHECK(pcr_classify(0x2002060u, 1) == PCR_HIT);            /* theatre table / chair: 0x2000 | 0x2000020 | 0x40 */
    CHECK(pcr_classify(0x3042060u, 1) == PCR_NO_DAMAGE);      /* f9 crate */
    CHECK(pcr_classify(0x00002000u, 1) == PCR_HIT);           /* a bird (any map object): armed by the throw */
    CHECK(pcr_classify(0x00002000u, 0) == PCR_NOT);
    CHECK(pcr_classify(0x2042060u, 0) == PCR_NOT);            /* thrown by someone else / not thrown */
    CHECK(pcr_classify(0x00000010u, 1) == PCR_NOT);           /* an item: item_hit's */
    CHECK(pcr_classify(0x02000010u, 1) == PCR_NOT);
    CHECK(pcr_classify(0x02000100u, 1) == PCR_NOT);           /* a projectile: its owner chain */
    CHECK(pcr_classify(0x0000000Du, 1) == PCR_NOT);           /* a monster, a player */
    CHECK(pcr_classify(0x00200000u, 1) == PCR_NOT);           /* furniture (not a map object here) */
    CHECK(pcr_classify(0u, 1) == PCR_NOT);

    /* once per flight (serial) and player */
    memset(&s, 0, sizeof s);
    CHECK(pcr_first(&s, 100, 1) == 1);
    CHECK(pcr_first(&s, 100, 1) == 0);
    CHECK(pcr_first(&s, 100, 2) == 1);                        /* the same flight may meet another player */
    CHECK(pcr_first(&s, 100, 2) == 0);
    CHECK(pcr_first(&s, 101, 1) == 1);                        /* a new throw */
    CHECK(pcr_first(&s, 0, 1) == 1);                          /* serial 0 is a real serial, the empty ring has victim 0 */
    CHECK(pcr_first(&s, 0, 1) == 0);
    /* the ring keeps the last PCR_SEEN pairs */
    memset(&s, 0, sizeof s);
    for (i = 0; i < PCR_SEEN; i++) CHECK(pcr_first(&s, 200u + (uint32_t)i, 3) == 1);
    for (i = 0; i < PCR_SEEN; i++) CHECK(pcr_first(&s, 200u + (uint32_t)i, 3) == 0);
    CHECK(pcr_first(&s, 300, 3) == 1);                        /* pushes out 200 */
    CHECK(pcr_first(&s, 200, 3) == 1);

    if (fails) { printf("pvp_crate_test: %d FAILED\n", fails); return 1; }
    printf("pvp_crate_test: ok\n");
    return 0;
}
