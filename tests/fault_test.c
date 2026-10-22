/* Standalone test of the fault book (src/fault_logic.h; build: tests\build_tests.bat).
 * Counting, the restart rules (map change / world load, FL_RETRIES per session, then it stays off),
 * startup disables listed once, the F9 panel lines, telling the other players (what they last heard),
 * the wire form of a report and another player's entries. */
#include <stdio.h>
#include <string.h>
#include "../src/fault_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static FlBook b;

int main(void)
{
    int i, j, k, isNew, off, changed, n;
    char line[300], wire[241], mod[FL_MODULE], feat[FL_FEATURE], sent[241];

    /* a fault: a new entry, off, counted */
    i = fl_note(&b, -1, "grounditems", "ground items", FLK_FAULT, FL_WORLD, "code C0000005 at RF4S.exe+1234, map 37", &isNew);
    CHECK(i == 0 && isNew && b.n == 1);
    CHECK(fl_is_off(&b, i) && b.e[i].faults == 1 && b.e[i].retries == 0);
    CHECK(fl_off_count(&b, 1) == 1);
    CHECK(fl_line(&b.e[i], line, sizeof line) && strstr(line, "ground items") && strstr(line, "RF4S.exe+1234")
          && strstr(line, "restarts at the next world load"));
    CHECK(fl_show_due(&b.e[i]) && fl_tell_due(&b.e[i]));

    /* a world-load module does not restart at a map change, it does when the world is left */
    CHECK(!fl_restart_due(&b, i, FLE_MAP));
    CHECK(fl_restart_due(&b, i, FLE_WORLD));

    /* FL_RETRIES restarts, each followed by another fault; the last fault keeps it off */
    for (k = 1; k <= FL_RETRIES; k++) {
        CHECK(fl_restart_due(&b, i, FLE_WORLD));
        fl_restarted(&b, i);
        CHECK(!fl_is_off(&b, i) && b.e[i].retries == k);
        CHECK(fl_line(&b.e[i], line, sizeof line) && strstr(line, "running again"));
        CHECK(!fl_restart_due(&b, i, FLE_WORLD));   /* running: nothing to restart */
        j = fl_note(&b, -1, "grounditems", "ground items", FLK_FAULT, FL_WORLD, "again", &isNew);
        CHECK(j == i && !isNew && b.n == 1 && b.e[i].faults == k + 1 && fl_is_off(&b, i));
    }
    CHECK(!fl_restart_due(&b, i, FLE_WORLD) && !fl_can_restart(&b.e[i]));
    CHECK(!strcmp(fl_next_step(&b.e[i]), "stays off for this session"));
    CHECK(fl_line(&b.e[i], line, sizeof line) && strstr(line, "stays off") && strstr(line, "3 of 3"));

    /* a map-change module restarts at either event */
    j = fl_note(&b, -1, "emotes", "emotes", FLK_FAULT, FL_MAP, "x", &isNew);
    CHECK(j == 1 && fl_restart_due(&b, j, FLE_MAP) && fl_restart_due(&b, j, FLE_WORLD));
    /* never-restart (a module's own guard) */
    k = fl_note(&b, -1, "puppet", "minimap markers", FLK_FAULT, FL_NEVER, "x", &isNew);
    CHECK(k == 2 && !fl_restart_due(&b, k, FLE_MAP) && !fl_restart_due(&b, k, FLE_WORLD));
    CHECK(!strcmp(fl_next_step(&b.e[k]), "stays off for this session"));

    /* telling the others: off once; running again only after they heard off */
    b.e[j].told = 1;
    CHECK(!fl_tell_due(&b.e[j]));
    fl_restarted(&b, j);
    CHECK(fl_tell_due(&b.e[j]));
    b.e[j].told = 2;
    CHECK(!fl_tell_due(&b.e[j]));
    b.e[j].shown = 0;
    CHECK(!fl_show_due(&b.e[j]));   /* running and never shown: no toast */

    /* startup disables: listed once, never restart, never told */
    n = b.n;
    i = fl_note(&b, -1, "monsters", "taming mirrors off", FLK_STARTUP, FL_NEVER, "monsters: X at +1 has unexpected bytes; taming mirrors off", &isNew);
    CHECK(isNew && b.n == n + 1 && b.e[i].faults == 1);
    j = fl_note(&b, -1, "monsters", "taming mirrors off", FLK_STARTUP, FL_NEVER, "again", &isNew);
    CHECK(j == i && !isNew && b.e[i].faults == 1 && !strcmp(b.e[i].why, "monsters: X at +1 has unexpected bytes; taming mirrors off"));
    CHECK(!fl_restart_due(&b, i, FLE_WORLD) && !fl_tell_due(&b.e[i]) && !fl_show_due(&b.e[i]));
    CHECK(fl_line(&b.e[i], line, sizeof line) && strstr(line, "since the start") && strstr(line, "taming"));
    CHECK(fl_find_module(&b, -1, "monsters") == i && fl_find_module(&b, -1, "pvp") < 0);

    /* the wire form */
    n = fl_wire(wire, sizeof wire, 1, "grounditems", "ground items", "ground items stopped working (an error). Please send the logs.");
    CHECK(n > 0 && wire[0] == FL_WIRE_MARK);
    CHECK(fl_unwire(wire, n, &off, mod, sizeof mod, feat, sizeof feat, sent, sizeof sent));
    CHECK(off == 1 && !strcmp(mod, "grounditems") && !strcmp(feat, "ground items") && !strncmp(sent, "ground items stopped", 20));
    n = fl_wire(wire, sizeof wire, 0, "emotes", "emotes", "emotes works again (restart 1 of 3).");
    CHECK(fl_unwire(wire, n, &off, mod, sizeof mod, feat, sizeof feat, sent, sizeof sent) && off == 0);
    CHECK(!fl_unwire("hello there", 11, &off, mod, sizeof mod, feat, sizeof feat, sent, sizeof sent));   /* a plain chat line */
    CHECK(!fl_unwire("\x01" "1abc", 5, &off, mod, sizeof mod, feat, sizeof feat, sent, sizeof sent));      /* no separators */
    {   /* a module name too long for the field is refused, not cut */
        char longm[64];
        memset(longm, 'm', 40); longm[40] = 0;
        n = fl_wire(wire, sizeof wire, 1, longm, "f", "s");
        CHECK(!fl_unwire(wire, n, &off, mod, sizeof mod, feat, sizeof feat, sent, sizeof sent));
    }
    {   /* the sentence is cut to fit, the wire never overflows */
        char big[400];
        memset(big, 'x', 399); big[399] = 0;
        n = fl_wire(wire, sizeof wire, 1, "m", "f", big);
        CHECK(n == (int)sizeof wire - 1 && (int)strlen(wire) == n);
    }

    /* another player's report: listed while off, gone when it runs again; repeats change nothing */
    n = b.n;
    i = fl_remote(&b, 1, "grounditems", "ground items", 1, &changed);
    CHECK(i == n && changed && b.e[i].player == 1 && b.e[i].kind == FLK_REMOTE);
    CHECK(fl_line(&b.e[i], line, sizeof line) && strstr(line, "Player 2") && strstr(line, "ground items"));
    CHECK(!fl_restart_due(&b, i, FLE_WORLD) && !fl_tell_due(&b.e[i]) && !fl_show_due(&b.e[i]));
    fl_remote(&b, 1, "grounditems", "ground items", 1, &changed);
    CHECK(!changed && b.n == n + 1);
    CHECK(fl_off_count(&b, 0) == fl_off_count(&b, 1) + 1);
    fl_remote(&b, 1, "grounditems", "ground items", 0, &changed);
    CHECK(changed && !b.e[i].off && !fl_line(&b.e[i], line, sizeof line));
    fl_remote(&b, 2, "x", "y", 0, &changed);
    CHECK(!changed && b.n == n + 1);   /* "running again" for something never listed: nothing */
    /* this PC's and another player's entries with the same names stay apart */
    CHECK(fl_find(&b, -1, "grounditems", "ground items") == 0 && fl_find(&b, 1, "grounditems", "ground items") == i);

    /* a full book: counted as lost, nothing overwritten */
    for (k = b.n; k < FL_MAX; k++) {
        char nm[16];
        snprintf(nm, sizeof nm, "m%d", k);
        CHECK(fl_note(&b, -1, nm, "f", FLK_FAULT, FL_MAP, "x", &isNew) == k);
    }
    CHECK(fl_note(&b, -1, "one", "more", FLK_FAULT, FL_MAP, "x", &isNew) == -1 && b.lost == 1 && b.n == FL_MAX);
    CHECK(fl_note(&b, -1, "m40", "f", FLK_FAULT, FL_MAP, "x", &isNew) == 40);   /* an existing one still counts */

    /* long names are cut, NUL-terminated */
    {
        FlBook c;
        char longf[200];
        memset(&c, 0, sizeof c);
        memset(longf, 'f', 199); longf[199] = 0;
        i = fl_note(&c, -1, "mod", longf, FLK_FAULT, FL_MAP, longf, &isNew);
        CHECK(i == 0 && strlen(c.e[0].feature) == FL_FEATURE - 1 && strlen(c.e[0].why) == FL_WHY - 1);
        CHECK(fl_note(&c, -1, "mod", longf, FLK_FAULT, FL_MAP, "y", &isNew) == 0 && !isNew && c.n == 1 && c.e[0].faults == 2);
    }

    if (fails) { printf("fault_test: %d FAILED\n", fails); return 1; }
    printf("fault_test: all passed\n");
    return 0;
}
