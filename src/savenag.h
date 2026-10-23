/* savenag.h - netsave: the host's save reminder (DESIGN.md section 14, Save reminder; the rules are
 * savenag_logic.h). A toast to the host after N game days without saving the shared world; the
 * setting is this PC's own: rf4mp.ini [options] save_reminder (0/1, default 1) and
 * save_reminder_days (1..7, default 3), edited in the F9 panel's "This PC" tab while hosting. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void savenag_init(const char *ini);        /* mp_init, with the rf4mp.ini path */
/* tick hook, game thread, host only: hostingInWorld = hosting (network up) and in a loaded world */
void savenag_frame(int hostingInWorld);
void savenag_saved(void);                  /* save_init_hook: the host's menu save of the world's slot */
int  savenag_on(void);
void savenag_set_on(int on);
int  savenag_days(void);
void savenag_set_days(int days);
/* "Last saved: Spring 5 (2 days ago)" / "Not saved since the load (Spring 3, 2 days ago)"; 0 = no
 * line (not hosting in a world) */
int  savenag_line(char *buf, int n);
int  savenag_hosting(void);                /* the last frame was the host in a loaded world */

#ifdef __cplusplus
}
#endif
