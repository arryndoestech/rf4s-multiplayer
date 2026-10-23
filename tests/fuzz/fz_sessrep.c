/* fz_sessrep - sessrep_logic.h, the session summary fed by every log line (mp_log's tap: sr_on_line,
 * which classifies a line and copies parts of it, e.g. the desync region name and player numbers, and the
 * texts of other players' names and messages can reach the log), then the summary text (sr_format) into
 * a normal and a small buffer, and the file retention (sr_stamp_of / sr_retire). The input is log lines
 * separated by '\n'. Seeds: lines of each kind sessrep_test.c classifies. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/sessrep_logic.h"

const char *fuzz_name(void) { return "sessrep"; }

void fuzz_init(void)
{
    static const char seed[] =
        "FAULT in monsters.c (shared monsters): access violation\n"
        "fault guard: shared monsters runs again\n"
        "DISABLED locks (locks.c): unexpected bytes\n"
        "desync: player 2: fish_dex +0x10..+0x18 (8 B) differs, repaired\n"
        "desync: *** BUG SIGNAL *** gold keeps diverging\n"
        "link to player 3 quiet for 4000 ms\n"
        "link to player 3 back after 5200 ms\n"
        "player 2 left (reason 1)\n"
        "events: scene 12 runs on player 2; skipped here\n"
        "Different mod versions\n"
        "the host left: leaving the session\n";
    fuzz_seed(seed, sizeof seed - 1);
    fuzz_token("desync: ", 8); fuzz_token("player ", 7); fuzz_token(" +0x", 4); fuzz_token(" differs", 8);
    fuzz_token("link to player ", 15); fuzz_token(" back after ", 12); fuzz_token(" left (reason ", 14);
    fuzz_token("FAULT in ", 9); fuzz_token("session_host_20261022_180311.txt", 33);
    fuzz_set_max(8192);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    static SrSession s;
    static SrFacts f;
    static char out[32768], small[64];
    const char *names[8];
    char line[1024], nm[8][48];
    uint8_t del[8];
    size_t i = 0;
    int k = 0, len;
    memset(&s, 0, sizeof s);
    memset(&f, 0, sizeof f);
    sr_open(&s, "host", "build", "2026-10-22 18:03:11", "20261022_180311");
    while (i < n) {
        int o = 0;
        while (i < n && data[i] != '\n' && o < (int)sizeof line - 1) line[o++] = (char)data[i++];
        line[o] = 0;
        while (i < n && data[i] != '\n') i++;
        i++;
        sr_on_line(&s, line, "12:00:00");
        if (k < 8) { snprintf(nm[k], sizeof nm[k], "%s", line); names[k] = nm[k]; k++; }
        sr_player(&s, (int)(o % 6) - 1, o & 1, line, "12:00:01");
    }
    sr_quiet(&s, (int)(n % 5), (int)n * 100);
    sr_end(&s, "2026-10-22 19:00:00", k ? names[0] : "");
    len = sr_format(&s, &f, out, sizeof out);
    if (len < 0 || len >= (int)sizeof out || out[len]) fuzz_fail("sr_format gave %d", len);
    len = sr_format(&s, &f, small, sizeof small);
    if (len < 0 || len >= (int)sizeof small) fuzz_fail("sr_format into 64 bytes gave %d", len);
    if (k) sr_retire(names, k, 2, del);
}
