/* Session test with several players, offline: tests/bot_host.exe (BOT_SYNC=1, a whole host on a fake
 * memory image) with three bot guests at once (tests/bot_guest.exe), a fourth turned away, a guest whose
 * game "restarts" (a new bot with the same guest id) while the session is full, and a guest that quits.
 * DESIGN.md section 17. Build + run: cmd //c "C:\abs\path\tests\build_session_test.bat" (it builds the
 * bots first). Every process logs to build\session_test\*.log; the checks below read those logs.
 *
 * What it checks (player numbers as the HUD shows them: host = 1, the guests 2..4):
 *   - join: three guests synced with a full snapshot each, a fourth refused (full);
 *   - relaying: every guest sees the host's and the two other guests' states with the right player
 *     number and never its own; names of the others; a chat line and an emote reach the other guests;
 *   - world: a guest's +500 G reaches the host (1000 -> 1500) and, through the host, the other guests;
 *   - duplicate: the "restarted" guest gets in although the session is full, the old link is dropped
 *     (its bot sees the host leave), the others are told that player left (M_PEERLEFT);
 *   - leave: a guest that quits is announced to the others (M_PEERLEFT), its states stop;
 *   - late host (second part, its own port): a guest started before its host fails to connect and gets in
 *     once the host is up (as mp.c's join from the title retries), is synced; then its network goes dead
 *     both ways for 5 s: the link stays (no leave on the host), comes back, and a later +500 G still
 *     reaches the host (net.c short drops). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PORT  "47993"
#define PORT2 "47994"

static char s_dir[MAX_PATH], s_run[MAX_PATH];
static int  s_fail;
static HANDLE s_proc[16];
static int  s_nproc;

#define CHECK(cond, ...) do { if (!(cond)) { s_fail++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } \
                              else { printf("ok:   "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* start exe with args, stdout+stderr into <run>\<log>.log, with extra environment "K=V" pairs */
static void start(const char *exe, const char *args, const char *log, const char *const *env)
{
    char cmd[1024], path[MAX_PATH];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE out;
    int i;
    snprintf(path, sizeof path, "%s\\%s.log", s_run, log);
    out = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, NULL);
    snprintf(cmd, sizeof cmd, "\"%s\\%s\" %s", s_dir, exe, args);
    for (i = 0; env && env[i]; i++) { char k[64]; const char *eq = strchr(env[i], '='); snprintf(k, sizeof k, "%.*s", (int)(eq - env[i]), env[i]); SetEnvironmentVariableA(k, eq + 1); }
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, s_run, &si, &pi)) {
        s_proc[s_nproc++] = pi.hProcess;
        CloseHandle(pi.hThread);
    } else { printf("cannot start %s (%lu)\n", cmd, GetLastError()); s_fail++; }
    CloseHandle(out);
    for (i = 0; env && env[i]; i++) { char k[64]; const char *eq = strchr(env[i], '='); snprintf(k, sizeof k, "%.*s", (int)(eq - env[i]), env[i]); SetEnvironmentVariableA(k, NULL); }
}

static void command(const char *who, const char *line)
{
    char path[MAX_PATH];
    FILE *f;
    snprintf(path, sizeof path, "%s\\%s_cmd.txt", s_run, who);
    if ((f = fopen(path, "w"))) { fprintf(f, "%s\n", line); fclose(f); }
}

static char *read_log(const char *log)
{
    char path[MAX_PATH];
    FILE *f;
    long n;
    char *b;
    snprintf(path, sizeof path, "%s\\%s.log", s_run, log);
    if (!(f = fopen(path, "rb"))) return _strdup("");
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (char *)calloc(1, n + 1);
    fread(b, 1, n, f);
    fclose(f);
    return b;
}

static int has(const char *log, const char *text)
{
    char *b = read_log(log);
    int r = strstr(b, text) != NULL;
    free(b);
    return r;
}

static int count(const char *log, const char *text)
{
    char *b = read_log(log), *p = b;
    int n = 0;
    while ((p = strstr(p, text))) { n++; p++; }
    free(b);
    return n;
}

int main(void)
{
    char exe[MAX_PATH], args[512], *slash, save[MAX_PATH];
    int i;
    static const char *const hostEnv[] = { "BOT_SYNC=1", "BOT_CMD=host_cmd.txt", NULL };
    static const char *const g1Env[] = { "BOT_NAME=g1", "BOT_CMD=g1_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=6", NULL };
    static const char *const g2Env[] = { "BOT_NAME=g2", "BOT_CMD=g2_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=0", NULL };
    static const char *const g3Env[] = { "BOT_NAME=g3", "BOT_CMD=g3_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=0", NULL };
    static const char *const g4Env[] = { "BOT_NAME=g4", "BOT_CMD=g4_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=0", NULL };
    static const char *const g2bEnv[] = { "BOT_NAME=g2b", "BOT_CMD=g2b_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=0", NULL };
    static const char *const host2Env[] = { "BOT_SYNC=1", "BOT_CMD=host2_cmd.txt", NULL };
    static const char *const g5Env[] = { "BOT_NAME=g5", "BOT_CMD=g5_cmd.txt", "BOT_BED_AT=0", "BOT_GOLD_AT=11", "BOT_RETRY=15", NULL };

    GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
    if ((slash = strrchr(s_dir, '\\'))) *slash = 0;
    snprintf(s_run, sizeof s_run, "%s\\session_test", s_dir);
    CreateDirectoryA(s_run, NULL);
    snprintf(save, sizeof save, "%s\\save", s_run);
    CreateDirectoryA(save, NULL);
    {   /* a stand-in save folder (never a real save): one slot file */
        char path[MAX_PATH];
        FILE *f;
        snprintf(path, sizeof path, "%s\\rf4_s03.sav", save);
        if ((f = fopen(path, "wb"))) { for (i = 0; i < 4096; i++) fputc(i & 0xFF, f); fclose(f); }
    }
    snprintf(exe, sizeof exe, "%s\\bot_host.exe", s_dir);   /* the "game" identity both sides read */

    printf("session test: host + 3 bot guests on UDP %s, then a late host on %s (about 60 s)\n", PORT, PORT2);
    snprintf(args, sizeof args, "\"%s\" \"%s\" 3 %s 34", exe, save, PORT);
    start("bot_host.exe", args, "host", hostEnv);
    Sleep(1000);
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 32 00000000000000A1", exe, PORT);
    start("bot_guest.exe", args, "g1", g1Env);
    Sleep(300);
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 32 00000000000000A2", exe, PORT);
    start("bot_guest.exe", args, "g2", g2Env);
    Sleep(300);
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 32 00000000000000A3", exe, PORT);
    start("bot_guest.exe", args, "g3", g3Env);
    Sleep(3000);
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 5 00000000000000A4", exe, PORT);
    start("bot_guest.exe", args, "g4", g4Env);   /* a fourth guest: the session is full */
    Sleep(5000);
    command("g1", "chat hello from g1");
    command("g2", "emote 6");
    Sleep(4000);
    /* g2's game "restarts": a new bot with g2's guest id while the session is full */
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 18 00000000000000A2", exe, PORT);
    start("bot_guest.exe", args, "g2b", g2bEnv);
    Sleep(6000);
    command("g3", "quit");   /* g3 leaves */
    Sleep(6000);
    command("host", "quit");
    WaitForMultipleObjects(s_nproc, s_proc, TRUE, 20000);
    for (i = 0; i < s_nproc; i++) { TerminateProcess(s_proc[i], 1); CloseHandle(s_proc[i]); }
    s_nproc = 0;

    /* second part: the guest is up before its host; then a 5 s network drop */
    snprintf(args, sizeof args, "\"%s\" 3 127.0.0.1 %s 24 00000000000000A5", exe, PORT2);
    start("bot_guest.exe", args, "g5", g5Env);
    Sleep(4500);
    snprintf(args, sizeof args, "\"%s\" \"%s\" 3 %s 30", exe, save, PORT2);
    start("bot_host.exe", args, "host2", host2Env);
    Sleep(5000);
    command("g5", "drop 5");
    Sleep(11000);
    command("host2", "quit");
    WaitForMultipleObjects(s_nproc, s_proc, TRUE, 20000);
    for (i = 0; i < s_nproc; i++) { TerminateProcess(s_proc[i], 1); CloseHandle(s_proc[i]); }

    printf("\nchecks:\n");
    /* join */
    CHECK(has("host", "player 2 synced") && has("host", "player 3 synced") && has("host", "player 4 synced"), "host: three guests synced");
    CHECK(has("g1", "joined as player 2") && has("g2", "joined as player 3") && has("g3", "joined as player 4"), "guests: players 2, 3, 4");
    CHECK(has("g1", "full snapshot") && has("g2", "full snapshot") && has("g3", "full snapshot"), "guests: a full snapshot each");
    CHECK(has("g4", "join failed (-1)"), "a fourth guest is refused: the session is full");
    /* relaying */
    CHECK(has("g1", "states from player 1") && has("g1", "states from player 3") && has("g1", "states from player 4"), "g1 sees the host, g2 and g3");
    CHECK(has("g2", "states from player 1") && has("g2", "states from player 2") && has("g2", "states from player 4"), "g2 sees the host, g1 and g3");
    CHECK(has("g3", "states from player 1") && has("g3", "states from player 2") && has("g3", "states from player 3"), "g3 sees the host, g1 and g2");
    CHECK(!has("g1", "bad relay") && !has("g2", "bad relay") && !has("g3", "bad relay") && !has("g2b", "bad relay"), "no guest gets its own state or a bad player number");
    CHECK(has("g1", "player 3 is named g2") && has("g1", "player 4 is named g3") && has("g3", "player 2 is named g1"), "names of the other guests");
    CHECK(has("g2", "chat from player 2: hello from g1") && has("g3", "chat from player 2: hello from g1") && !has("g1", "chat from player 2"), "chat reaches the other guests, not the sender");
    CHECK(has("g1", "emote from player 3: icon 6") && has("g3", "emote from player 3: icon 6"), "emote reaches the other guests");
    /* world */
    CHECK(has("host", "host gold 1000 -> 1500 (from player 2)"), "a guest's +500 G reaches the host");
    CHECK(has("g2", "gold now 1500") && has("g3", "gold now 1500"), "and through the host the other guests");
    CHECK(!has("g1", "gold now 2000"), "the sender does not get its own change back");
    /* duplicate connection in a full session */
    CHECK(has("host", "connected again (session full); the old link was dropped"), "host: the restarted guest replaces its old link although full");
    CHECK(has("g2", "host left"), "the old link of g2 is dropped");
    CHECK(has("g2b", "joined as player 3") && has("g2b", "full snapshot"), "the restarted guest joins as player 3 and is synced");
    CHECK(has("g1", "player 3 left the session (reason 2)") && has("g3", "player 3 left the session (reason 2)"), "the others are told the old link left (replaced)");
    CHECK(has("g2b", "states from player 2") && has("g2b", "states from player 4"), "the restarted guest sees the others");
    /* leave */
    CHECK(has("host", "player 4 left (reason 1)"), "host: g3 quit");
    CHECK(has("g1", "player 4 left the session (reason 1)") && has("g2b", "player 4 left the session (reason 1)"), "the others are told g3 left");
    CHECK(has("g1", "states from player 4 stopped"), "g3's states stop at g1");
    CHECK(count("host", "player 3 joined") == 2, "player 3 joined twice (g2, then its restart)");
    /* late host */
    CHECK(has("g5", "connect attempt 1: no answer") && has("g5", "joined as player 2"), "late host: the guest's first tries fail, a later one gets in");
    CHECK(has("host2", "player 2 synced") && has("g5", "full snapshot"), "late host: the guest is synced");
    /* short drop */
    CHECK(has("g5", "network dead for 5 s") && has("g5", "link quiet") && has("g5", "link back"), "drop: the guest's link goes quiet and comes back");
    CHECK(!has("host2", "player 2 left") || has("host2", "player 2 left (reason 1)"), "drop: the host keeps the guest (no timeout leave)");
    CHECK(!has("g5", "host left (reason 0)"), "drop: the guest keeps the host");
    CHECK(has("host2", "host gold 1000 -> 1500 (from player 2)"), "drop: the guest's +500 G after the drop reaches the host");

    printf(s_fail ? "\n%d CHECK(S) FAILED (logs in %s)\n" : "\nALL PASSED\n", s_fail, s_run);
    return s_fail ? 1 : 0;
}
