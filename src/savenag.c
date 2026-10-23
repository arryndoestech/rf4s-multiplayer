/* savenag.c - netsave: the host's save reminder; see savenag.h and DESIGN.md section 14 (Save
 * reminder). The rules are savenag_logic.h (offline-tested); this file reads the game clock, asks
 * net.c whether a guest is connected, keeps the setting in rf4mp.ini and shows the toast. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "rf4s.h"
#include "savenag.h"
#include "savenag_logic.h"
#include "hud.h"
#include "net.h"

void mp_log(const char *fmt, ...);

/* g_calendarTask (Task_t*, +0xE96008; region "clock", state_regions.h): its work buffer (task +0xB0,
 * TASK_WORK_BUFFER) = {u32 sec Q12, minute, hour, day 1..30, season 0..3, year}; events.c reads it the
 * same way (clock_work) */
#define SN_RVA_g_calendarTask 0xE96008

static char s_ini[MAX_PATH];
static volatile LONG s_on = 1, s_days = SN_DAYS_DEF;
static SnState s_st;
static volatile LONG s_hosting;     /* the last frame: hosting in a world (the panel's line) */
static volatile LONG s_dayNow;      /* the last frame's game day */
static volatile LONG s_dayRef, s_refSaved;

static const uint32_t *clock_work(void)
{
    uint8_t *task = RF4V(uint8_t *, SN_RVA_g_calendarTask);
    return task ? *(const uint32_t **)(task + TASK_WORK_BUFFER) : NULL;
}

void savenag_init(const char *ini)
{
    snprintf(s_ini, sizeof s_ini, "%s", ini);
    s_on = GetPrivateProfileIntA("options", "save_reminder", 1, s_ini) != 0;
    s_days = sn_days_clamp(GetPrivateProfileIntA("options", "save_reminder_days", SN_DAYS_DEF, s_ini));
    sn_reset(&s_st);
}

int  savenag_on(void)   { return (int)s_on; }
int  savenag_days(void) { return (int)s_days; }
int  savenag_hosting(void) { return (int)s_hosting; }

void savenag_set_on(int on)
{
    on = on != 0;
    if (s_on == on) return;
    s_on = on;
    if (s_ini[0]) WritePrivateProfileStringA("options", "save_reminder", on ? "1" : "0", s_ini);
}

void savenag_set_days(int days)
{
    char v[8];
    days = sn_days_clamp(days);
    if (s_days == days) return;
    s_days = days;
    snprintf(v, sizeof v, "%d", days);
    if (s_ini[0]) WritePrivateProfileStringA("options", "save_reminder_days", v, s_ini);
}

static int guest_connected(void)
{
    int i;
    for (i = 1; i < NET_MAX_PEERS; i++) if (net_peer_connected(i)) return 1;
    return 0;
}

void savenag_frame(int hostingInWorld)
{
    const uint32_t *w = hostingInWorld ? clock_work() : NULL;
    int32_t day = w ? sn_day_key(w[3], w[4], w[5], w[2]) : 0;
    int wasIn = s_st.inWorld;
    if (sn_frame(&s_st, w != NULL, day, w && guest_connected(), (int)s_on, (int)s_days, GetTickCount())) {
        int n = sn_days_since(&s_st, day);
        hud_toastf("%d game day%s without saving. Only the host's save keeps the shared world and the guests' progress.", n, n == 1 ? "" : "s");
        mp_log("savenag: %d game days since the %s (reminder every %d)", n, s_st.saved ? "last save" : "load", (int)s_days);
    }
    if (s_st.inWorld && !wasIn) mp_log("savenag: world day %ld, the reminder counts from here", (long)day);
    s_hosting = s_st.inWorld;
    s_dayNow = day;
    s_dayRef = s_st.refDay;
    s_refSaved = s_st.saved;
}

void savenag_saved(void)
{
    const uint32_t *w;
    if (!s_st.inWorld || !(w = clock_work())) return;
    sn_saved(&s_st, sn_day_key(w[3], w[4], w[5], w[2]));
    s_dayRef = s_st.refDay;
    s_refSaved = 1;
}

static void day_name(int32_t key, char *buf, int n)
{
    static const char *const season[4] = { "Spring", "Summer", "Autumn", "Winter" };
    int32_t d = key % 120;
    if (d < 0) d += 120;
    snprintf(buf, n, "%s %d", season[d / 30], (int)(d % 30) + 1);
}

int savenag_line(char *buf, int n)
{
    char dn[32], ag[24];
    int32_t ref = (int32_t)s_dayRef, now = (int32_t)s_dayNow;
    int ago = now > ref ? (int)(now - ref) : 0;
    if (!s_hosting) return 0;
    day_name(ref, dn, sizeof dn);
    if (ago == 0) snprintf(ag, sizeof ag, "today");
    else snprintf(ag, sizeof ag, "%d day%s ago", ago, ago == 1 ? "" : "s");
    if (s_refSaved) snprintf(buf, n, "Last saved: %s (%s)", dn, ag);
    else snprintf(buf, n, "Not saved since the load (%s, %s)", dn, ag);
    return 1;
}
