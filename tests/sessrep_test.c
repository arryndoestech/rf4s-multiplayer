/* Standalone test of the session summary (src/sessrep_logic.h; build: tests\build_tests.bat).
 * The line classifier on lines as the mod logs them (taken from real logs and from the log formats in
 * the sources), the desync region parse, players joining and leaving, drops, the end reason, the
 * summary text's fixed keys, and the retention pick.
 * With file arguments (rf4mp_*.log), it also counts what every line of them classifies as. */
#include <stdio.h>
#include <string.h>
#include "../src/sessrep_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static SrSession s;
static SrFacts f;
static char text[48 * 1024];

static const struct { const char *line; int kind; } k_lines[] = {
    /* real lines (rf4mp logs, 2026-10-21/22) */
    { "player 2 joined (id 5D2C1B0A9F8E7D6C)", -1 },
    { "player 2 left (reason 1)", SRC_PLAYER_LEFT },
    { "net: peer 1 said goodbye (reason 1)", -1 },
    { "the game is closing: leaving the session", SRC_LEAVE },
    { "monsters: room 37 role off -> authority (alone on the room)", -1 },
    { "player 2 synced: full snapshot 137150 bytes (night 0)", -1 },
    { "patched script op 375 handler at +4FC348", -1 },
    { "chests: installed", -1 },
    /* the formats in the sources */
    { "FAULT in monsters (shared monsters): code C0000005 at RF4S.exe+1A2B3C, map 37, frame 812; switched off; restarts at the next world load (fault 1, restarts used 0 of 3). Please send this log.", SRC_FAULT },
    { "fault guard: shared monsters (monsters) runs again after the map change (restart 1 of 3)", SRC_FAULT_RESTART },
    { "DISABLED minimap markers (puppet): unexpected bytes at +12345", SRC_DISABLED },
    { "chests: not installed (unexpected code bytes); chests and crates are not shared live", SRC_UNEXPECTED },
    { "title boot hook: unexpected bytes at +1F00", SRC_UNEXPECTED },
    { "desync: player 2: crop_tiles +0x10..+0x1F (16 B) differs (guest had applied 812 host messages)", SRC_DESYNC_DIFF },
    { "desync: crop_tiles +0x10..+0x1F (16 B) differs from the host", SRC_DESYNC_DIFF },
    { "desync:   +0x10 (4 B): host 01 02 03 04 / here 00 00 00 00", -1 },
    { "desync: *** BUG SIGNAL *** player 2: clock keeps diverging (3 times within 10 minutes); something writes it", SRC_DESYNC_BUG },
    { "desync: player 2's region table differs from the host's; not compared", SRC_DESYNC_TABLE },
    { "desync: check 12: 63 regions agree with the host (2 not compared now)", -1 },
    { "desync: fetching the whole world from the host", -1 },
    { "F9 Resync or a desync check: asking the host for a full snapshot", SRC_RESYNC },
    { "world out of step; asking the host for a full snapshot", SRC_RESYNC },
    { "link back after 14 s: asking the host for a full snapshot", SRC_RESYNC },
    { "player 3 asks for the world again", SRC_RESYNC },
    { "link to player 2 quiet for 3012 ms; keeping the session up to 30 s", SRC_LINK_QUIET },
    { "link to player 2 back after 4500 ms", SRC_LINK_BACK },
    { "events: story 0001002A (chapter 3) runs on player 2's PC; skipped here", SRC_SCENE_ELSEWHERE },
    { "events: scene 0001002A op 412 skipped here (another player's copy paid it)", -1 },
    { "events: no answer from the host for 0001002A; running it anyway", SRC_SCENE_TIMEOUT },
    { "events: scene 0001002A op 412: no answer from the host; paid here", SRC_SCENE_TIMEOUT },
    { "events: deferred scene 0001002A waited 10 min; dropped", SRC_SCENE_TIMEOUT },
    { "events: skipped intro 0001002A stuck at pc 0x0123 (state 2) for 600 frames; ended", SRC_SCENE_TIMEOUT },
    { "events: festival contest of mask 6 never reported done; forgotten", SRC_SCENE_TIMEOUT },
    { "events: request 12 (talk) refused: no request is active (another player completed it)", SRC_SCENE_REFUSED },
    { "locks: no answer from the host for boxes 004", SRC_LOCK_TIMEOUT },
    { "locks: box screen 3 never opened; releasing", SRC_LOCK_TIMEOUT },
    { "chests: granted lift of object 81 (spawn 10,12) not possible any more; released", SRC_LIFT_RELEASED },
    { "locks: deposit: 3 x item 120 did not fit anywhere and is lost", SRC_ITEM_LOST },
    { "joining failed; starting solo with your own saves", SRC_JOIN_FAIL },
    { "the host refused: different mod versions", SRC_JOIN_FAIL },
    { "could not reach the host", SRC_JOIN_FAIL },
    { "joining from the title: the host did not answer", SRC_JOIN_FAIL },
    { "joining from the title: the host left before the checks passed; this PC plays its own saves again", SRC_JOIN_FAIL },
    { "joining from the title: connecting to 1.2.3.4:47774 (automatic try)", -1 },
    { "the host left while sending its saves", SRC_JOIN_FAIL },
    { "Different mod versions (host c295124, you c295125): playing anyway, expect problems", SRC_VERSION },
    { "Shift+F10: leaving the session", SRC_LEAVE },
    { "the host left; back to the title (the world was the host's)", SRC_LEAVE },
};

static void count_file(const char *path)
{
    FILE *fp = fopen(path, "r");
    char line[2048];
    unsigned n[SRC_N] = { 0 }, total = 0;
    int k;
    if (!fp) { printf("%s: cannot open\n", path); return; }
    while (fgets(line, sizeof line, fp)) {
        char *p = line, *e;
        if (*p == '[' && (e = strchr(p, ']'))) p = e + 1 + (e[1] == ' ');
        p[strcspn(p, "\r\n")] = 0;
        total++;
        if ((k = sr_classify(p)) >= 0) { n[k]++; if (n[k] <= 2) printf("  %-22s %s\n", k_srKey[k], p); }
    }
    fclose(fp);
    printf("%s: %u lines;", path, total);
    for (k = 0; k < SRC_N; k++) if (n[k]) printf(" %s=%u", k_srKey[k], n[k]);
    printf("\n");
}

int main(int argc, char **argv)
{
    int i, len;
    char r[40];

    for (i = 0; i < (int)(sizeof k_lines / sizeof k_lines[0]); i++) {
        int k = sr_classify(k_lines[i].line);
        if (k != k_lines[i].kind) { printf("FAIL: \"%s\" -> %d, want %d\n", k_lines[i].line, k, k_lines[i].kind); fails++; }
    }

    sr_desync_region("desync: player 2: crop_tiles +0x10..+0x1F (16 B) differs (guest had applied 812 host messages)", r, sizeof r);
    CHECK(!strcmp(r, "crop_tiles"));
    sr_desync_region("desync: npc_friendship +0x0..+0x3 (4 B) differs from the host", r, sizeof r);
    CHECK(!strcmp(r, "npc_friendship"));
    sr_desync_region("desync: player 2: ... 3 more ranges", r, sizeof r);
    CHECK(!r[0]);

    /* nothing is counted before a record is open */
    CHECK(sr_on_line(&s, "FAULT in hud (the HUD): code", "10:00:00") == SRC_FAULT && s.c[SRC_FAULT].count == 0);

    sr_open(&s, "host", "c295124 (id E9D4BDDE29D2BE01, git sources)", "2026-10-22 18:03:11", "20261022_180311");
    s.self_index = 0;
    sr_copy(s.self_name, sizeof s.self_name, "Frey");
    sr_player(&s, 1, 0, "", "18:03:12");
    CHECK(!s.p[1].seen);
    sr_player(&s, 1, 1, "", "18:03:40");
    sr_player(&s, 1, 1, "petr", "18:03:41");
    CHECK(s.p[1].seen && s.p[1].present && s.p[1].joins == 1 && !strcmp(s.p[1].first_join, "18:03:40") && !strcmp(s.p[1].name, "petr"));
    sr_on_line(&s, "link to player 2 quiet for 3012 ms; keeping the session up to 30 s", "18:10:00");
    sr_quiet(&s, 1, 3500);
    sr_quiet(&s, 1, 4400);
    sr_on_line(&s, "link to player 2 back after 4500 ms", "18:10:04");
    CHECK(s.p[1].drops == 1 && s.p[1].returns == 1 && s.p[1].longest_drop_ms == 4500 && s.p[1].longest_quiet_ms == 4400);
    for (i = 0; i < 7; i++) sr_on_line(&s, "desync: player 2: crop_tiles +0x10..+0x1F (16 B) differs (guest had applied 812 host messages)", "18:11:00");
    sr_on_line(&s, "desync: player 2: clock +0x0..+0x3 (4 B) differs (guest had applied 900 host messages)", "18:12:00");
    CHECK(s.nregion == 2 && s.region[0].n == 7 && s.region[1].n == 1 && s.c[SRC_DESYNC_DIFF].count == 8);
    CHECK(s.c[SRC_DESYNC_DIFF].nex == SR_EX && !strcmp(s.c[SRC_DESYNC_DIFF].at[SR_EX - 1], "18:12:00"));   /* the last slot = latest */
    sr_on_line(&s, "FAULT in monsters (shared monsters): code C0000005 at RF4S.exe+1A2B3C, map 37, frame 812; switched off", "18:13:00");
    sr_on_line(&s, "player 2 left (reason 3)", "18:20:00");
    sr_player(&s, 1, 0, "petr", "18:20:00");
    CHECK(s.p[1].leaves == 1 && s.p[1].left_reason == 3 && !strcmp(s.p[1].last_leave, "18:20:00") && !s.p[1].present);
    sr_on_line(&s, "Shift+F10: leaving the session", "18:30:00");
    CHECK(!strcmp(s.end_hint, "Shift+F10"));
    sr_end(&s, "2026-10-22 18:30:00", NULL);
    CHECK(s.ended && !strcmp(s.end_reason, "Shift+F10"));
    sr_end(&s, "2026-10-22 18:31:00", "later");   /* once */
    CHECK(!strcmp(s.ended_at, "2026-10-22 18:30:00"));
    CHECK(sr_on_line(&s, "FAULT in hud (the HUD): code", "18:40:00") == SRC_FAULT && s.c[SRC_FAULT].count == 1);   /* ended: not counted */

    sr_copy(f.written, sizeof f.written, "2026-10-22 18:30:00");
    f.length_s = 1609;
    f.have_desync = 1; f.ds_reports = 30; f.ds_mismatches = 8; f.ds_repairs = 2;
    sr_copy(f.archipelago, sizeof f.archipelago, "Archipelago: slot Frey, seed 123 (host's session)");
    f.nbook = 2; f.book_off = 1; f.book_startup = 1;
    sr_copy(f.book[0], SR_LINE, "[off] shared monsters (monsters): off after an error");
    sr_copy(f.book[1], SR_LINE, "since the start: puppet: unexpected bytes");
    len = sr_format(&s, &f, text, sizeof text);
    CHECK(len > 0 && len == (int)strlen(text));
    CHECK(!strncmp(text, "RF4S multiplayer session summary\r\nformat: 1\r\n", 45));
    CHECK(strstr(text, "\r\nrole: host\r\n") && strstr(text, "\r\nthis_player: Frey (player 1)\r\n"));
    CHECK(strstr(text, "\r\nstarted: 2026-10-22 18:03:11\r\n") && strstr(text, "\r\nstate: ended\r\n") && strstr(text, "\r\nend_reason: Shift+F10\r\n"));
    CHECK(strstr(text, "\r\nlength_s: 1609\r\n") && strstr(text, "\r\nplayers_seen: 1\r\n"));
    CHECK(strstr(text, "\r\nplayer.2: name=petr; joined=18:03:40; left=18:20:00; joins=1; leaves=1; left_reason=local; drops=1; returns=1; longest_drop_ms=4500; longest_silence_ms=4400; present=no\r\n"));
    CHECK(strstr(text, "\r\nfaults: 1\r\nfaults.1: 18:13:00 FAULT in monsters"));
    CHECK(strstr(text, "\r\ndesync_differences: 8\r\n") && strstr(text, "(latest of 8) 18:12:00 desync: player 2: clock"));
    CHECK(strstr(text, "\r\ndesync_regions: crop_tiles=7, clock=1\r\n"));
    CHECK(strstr(text, "\r\ndesync_checks: reports=30; results=0;"));
    CHECK(strstr(text, "\r\narchipelago: Archipelago: slot Frey"));
    CHECK(strstr(text, "\r\nfault_book: 2 (off now 1, startup 1; since the game started)\r\nfault_book.1: [off] shared"));
    CHECK(strstr(text, "\r\njoin_failures: 0\r\n") && strstr(text, "\r\nscene_timeouts: 0\r\n") && !strstr(text, "\r\nleaves:"));
    CHECK(len >= 5 && !strcmp(text + len - 5, "end\r\n"));
    /* every line is "key: value" */
    {
        const char *p = strstr(text, "\r\n") + 2;
        while (*p) {
            const char *e = strstr(p, "\r\n"), *c = strstr(p, ": ");
            if (!e) { CHECK(!"line without CRLF"); break; }
            if (strncmp(p, "end\r\n", 5)) CHECK(c && c < e && !memchr(p, ' ', c - p));
            p = e + 2;
        }
    }
    /* a small buffer: cut, still terminated */
    len = sr_format(&s, &f, text, 100);
    CHECK(len == 99 && (int)strlen(text) == 99);

    /* a running record, a join failure as the end hint */
    sr_open(&s, "guest", "b", "2026-10-22 19:00:00", "20261022_190000");
    sr_on_line(&s, "joining from the title: the host did not answer", "19:00:05");
    CHECK(s.c[SRC_JOIN_FAIL].count == 1);
    memset(&f, 0, sizeof f);
    len = sr_format(&s, &f, text, sizeof text);
    CHECK(strstr(text, "\r\nstate: running\r\n") && !strstr(text, "end_reason") && strstr(text, "\r\nthis_player: ?\r\n")
          && strstr(text, "\r\ndesync_checks: none\r\n") && strstr(text, "\r\narchipelago: none\r\n") && strstr(text, "\r\ndesync_regions: none\r\n"));
    sr_end(&s, "2026-10-22 19:01:00", NULL);
    CHECK(!strcmp(s.end_reason, "joining from the title: the host did not answer"));

    /* retention: the newest SR_KEEP by stamp, whatever the role */
    {
        static char names[25][64];
        const char *list[25];
        uint8_t del[25];
        int n = 0, marked;
        for (i = 0; i < 23; i++) { snprintf(names[n], 64, "session_%s_202610%02d_120000.txt", i % 2 ? "host" : "guest2", i + 1); list[n] = names[n]; n++; }
        snprintf(names[n], 64, "session_host_20261023_120000_2.txt"); list[n] = names[n]; n++;   /* same stamp as day 23 */
        marked = sr_retire(list, n, SR_KEEP, del);
        CHECK(marked == 4);
        CHECK(del[0] && del[1] && del[2] && del[3] && !del[4] && !del[22] && !del[23]);
        CHECK(!strcmp(sr_stamp_of("session_guest2_20261022_062154_2.txt"), "20261022_062154_2.txt"));
        CHECK(sr_retire(list, 5, SR_KEEP, del) == 0);
    }

    for (i = 1; i < argc; i++) count_file(argv[i]);

    if (fails) { printf("sessrep_test: %d FAILED\n", fails); return 1; }
    printf("sessrep_test: all passed\n");
    return 0;
}
