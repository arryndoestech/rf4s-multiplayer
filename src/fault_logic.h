/* fault_logic.h - the book of what switched itself off (DESIGN.md section 3, "Fault guards").
 * mp.c keeps one FlBook: every fault guard (GUARDED and the modules' own __try guards, through
 * mp_fault_report), every startup "unexpected bytes" disable (mp_fault_disabled) and every other
 * player's report (M_CHAT with FL_WIRE_MARK) is an entry. An entry of this PC that a fault switched off
 * may restart at the next map change or world load, at most FL_RETRIES times a session; the F9 panel
 * lists the entries (fl_line). Pure logic, no game memory: tests/fault_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FL_MAX      64
#define FL_RETRIES  3      /* restarts per entry and session; one more fault after the last: it stays off */
#define FL_MODULE   24
#define FL_FEATURE  64
#define FL_WHY      160

enum { FL_NEVER = 0, FL_MAP, FL_WORLD };          /* when an entry may restart */
enum { FLK_FAULT = 1, FLK_STARTUP, FLK_REMOTE };  /* a fault here, a startup disable here, another player's */
enum { FLE_MAP = 1, FLE_WORLD = 2 };              /* events: a map change; the world was left (title / reload) */

typedef struct {
    char    module[FL_MODULE];
    char    feature[FL_FEATURE];
    char    why[FL_WHY];   /* the last reason ("code C0000005 at RF4S.exe+1A2B3C, map 37", or the log line) */
    int8_t  player;        /* -1 = this PC, else the network player (0..3) who reported it */
    uint8_t kind, restart, off;
    uint8_t faults;        /* times it went off (stops at 255) */
    uint8_t retries;       /* restarts used */
    uint8_t told;          /* what the other players last heard: 0 nothing, 1 off, 2 running again */
    uint8_t shown;         /* what this player was last shown (a toast), same values */
} FlEntry;

typedef struct { FlEntry e[FL_MAX]; int n; int lost; } FlBook;

static __inline void fl_copy(char *d, int n, const char *s)
{
    int i = 0;
    if (n <= 0) return;
    if (s) for (; s[i] && i < n - 1; i++) d[i] = s[i];
    d[i] = 0;
}

static __inline int fl_find(const FlBook *b, int player, const char *module, const char *feature)
{
    int i;
    for (i = 0; i < b->n; i++)   /* names longer than the fields compare by what was kept of them */
        if (b->e[i].player == player && !strncmp(b->e[i].module, module, FL_MODULE - 1)
            && !strncmp(b->e[i].feature, feature, FL_FEATURE - 1)) return i;
    return -1;
}

/* any entry of this module (the install's own summary line is left out when the module named its feature) */
static __inline int fl_find_module(const FlBook *b, int player, const char *module)
{
    int i;
    for (i = 0; i < b->n; i++) if (b->e[i].player == player && !strncmp(b->e[i].module, module, FL_MODULE - 1)) return i;
    return -1;
}

/* something went off: the entry (found or new) is off with this reason. Returns its index (-1: the book
 * is full, counted in lost); *isNew = 1 for a new entry. A startup disable already listed stays as it is. */
static __inline int fl_note(FlBook *b, int player, const char *module, const char *feature, int kind, int restart,
                            const char *why, int *isNew)
{
    int i = fl_find(b, player, module, feature);
    FlEntry *e;
    if (isNew) *isNew = 0;
    if (i < 0) {
        if (b->n >= FL_MAX) { b->lost++; return -1; }
        i = b->n++;
        e = &b->e[i];
        memset(e, 0, sizeof *e);
        fl_copy(e->module, FL_MODULE, module);
        fl_copy(e->feature, FL_FEATURE, feature);
        e->player = (int8_t)player;
        e->kind = (uint8_t)kind;
        e->restart = (uint8_t)restart;
        if (isNew) *isNew = 1;
    } else if (kind == FLK_STARTUP) return i;
    e = &b->e[i];
    e->off = 1;
    if (e->faults < 255) e->faults++;
    fl_copy(e->why, FL_WHY, why);
    return i;
}

/* this PC's fault entry that may still restart */
static __inline int fl_can_restart(const FlEntry *e)
{
    return e->player < 0 && e->kind == FLK_FAULT && e->off && e->restart != FL_NEVER && e->retries < FL_RETRIES;
}

/* restart it at this event? (a world load also restarts the map-change ones) */
static __inline int fl_restart_due(const FlBook *b, int i, int event)
{
    const FlEntry *e = &b->e[i];
    if (i < 0 || i >= b->n || !fl_can_restart(e)) return 0;
    return e->restart == FL_MAP || (e->restart == FL_WORLD && event == FLE_WORLD);
}

static __inline void fl_restarted(FlBook *b, int i) { if (i >= 0 && i < b->n) { b->e[i].off = 0; b->e[i].retries++; } }

static __inline int fl_is_off(const FlBook *b, int i) { return i >= 0 && i < b->n && b->e[i].off; }

/* entries off now (local = 1: this PC's only) */
static __inline int fl_off_count(const FlBook *b, int local)
{
    int i, n = 0;
    for (i = 0; i < b->n; i++) if (b->e[i].off && (!local || b->e[i].player < 0)) n++;
    return n;
}

/* what happens next to this PC's entry */
static __inline const char *fl_next_step(const FlEntry *e)
{
    if (e->kind == FLK_STARTUP) return "off for this session";
    if (!fl_can_restart(e)) return "stays off for this session";
    return e->restart == FL_MAP ? "restarts at the next map change" : "restarts at the next world load";
}

/* the other players should hear about this entry now (off, or running again after they heard "off") */
static __inline int fl_tell_due(const FlEntry *e)
{
    return e->player < 0 && e->kind == FLK_FAULT && (e->off ? e->told != 1 : e->told == 1);
}

/* this player should be shown this entry now (a fault here went off, or runs again after being shown off) */
static __inline int fl_show_due(const FlEntry *e)
{
    return e->player < 0 && e->kind == FLK_FAULT && (e->off ? e->shown != 1 : e->shown == 1);
}

/* the F9 panel's line; 0 = nothing to show (another player's entry that runs again) */
static __inline int fl_line(const FlEntry *e, char *buf, int n)
{
    if (e->player >= 0) {
        if (!e->off) return 0;
        snprintf(buf, n, "Player %d: %s stopped working there", e->player + 1, e->feature);
        return 1;
    }
    if (e->kind == FLK_STARTUP) snprintf(buf, n, "since the start: %s", e->why);
    else if (e->off)
        snprintf(buf, n, "%s (%s): off after an error (%s); %s (restarts used: %d of %d)", e->feature, e->module, e->why,
                 fl_next_step(e), e->retries, FL_RETRIES);
    else snprintf(buf, n, "%s (%s): running again after an error (restart %d of %d)", e->feature, e->module, e->retries, FL_RETRIES);
    return 1;
}

/* ---- the other players: an M_CHAT line whose text starts with FL_WIRE_MARK (mp.c) ----
 * text = MARK, '1' off / '0' running again, module, FL_WIRE_SEP, feature, FL_WIRE_SEP, the sentence */
#define FL_WIRE_MARK '\x01'
#define FL_WIRE_SEP  '\x1F'

static __inline int fl_wire(char *buf, int n, int off, const char *module, const char *feature, const char *sentence)
{
    int k = snprintf(buf, n, "%c%c%s%c%s%c%s", FL_WIRE_MARK, off ? '1' : '0', module, FL_WIRE_SEP, feature, FL_WIRE_SEP, sentence);
    return k < 0 ? 0 : k >= n ? n - 1 : k;
}

/* 1 = a well-formed report (module / feature / sentence copied out, NUL-terminated) */
static __inline int fl_unwire(const char *t, int len, int *off, char *module, int mn, char *feature, int fn, char *sentence, int sn)
{
    int a, part = 0, start[3], end[3];
    if (len < 4 || t[0] != FL_WIRE_MARK || (t[1] != '0' && t[1] != '1')) return 0;
    start[0] = 2;
    for (a = 2; a < len && part < 2; a++)
        if (t[a] == FL_WIRE_SEP) { end[part] = a; start[++part] = a + 1; }
    if (part != 2) return 0;
    end[2] = len;
    if (end[0] == start[0] || end[0] - start[0] >= mn || end[1] - start[1] >= fn) return 0;
    memcpy(module, t + start[0], end[0] - start[0]); module[end[0] - start[0]] = 0;
    memcpy(feature, t + start[1], end[1] - start[1]); feature[end[1] - start[1]] = 0;
    a = end[2] - start[2];
    if (a >= sn) a = sn - 1;
    memcpy(sentence, t + start[2], a); sentence[a] = 0;
    *off = t[1] == '1';
    return 1;
}

/* another player's report: its entry goes off, or (running again) is no longer listed */
static __inline int fl_remote(FlBook *b, int player, const char *module, const char *feature, int off, int *changed)
{
    int i = fl_find(b, player, module, feature);
    if (changed) *changed = 0;
    if (off) {
        int isNew, was = i >= 0 && b->e[i].off;
        i = fl_note(b, player, module, feature, FLK_REMOTE, FL_NEVER, "", &isNew);
        if (changed) *changed = i >= 0 && !was;
        return i;
    }
    if (i >= 0 && b->e[i].off) { b->e[i].off = 0; if (changed) *changed = 1; }
    return i;
}
