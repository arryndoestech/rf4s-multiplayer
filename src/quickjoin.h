/* quickjoin.h - guest quick join: Story Mode on the title loads the host's slot at once (quickjoin.c).
 * See DESIGN.md section 3 "Quick join". */
#pragma once
#include <stdint.h>

/* why Story Mode does or does not join (mp_quickjoin_state) */
enum {
    QJ_READY,              /* guest, connected, host in its world, our copy of its slot file is current */
    QJ_OFF,                /* not a guest in a session (host, solo, local, joining failed): normal title */
    QJ_NOT_CONNECTED,      /* a guest whose host left */
    QJ_HOST_AT_TITLE,      /* the host is not in a world */
    QJ_HOST_UNSAVED,       /* the host plays a new game it has not saved yet: there is no file to load */
    QJ_FETCHING            /* our copy is missing or older than the host's file: M_SAVESREQ is out */
};

/* mp.c */
int      mp_quickjoin_state(int *slotFile);     /* QJ_*; *slotFile = the host's file 1..40 when known */
uint64_t mp_quickjoin_load(unsigned region);    /* rf3BackupLoadJustInit(region) through the sidecar hook */
void     mp_quickjoin_fetch(void);              /* ask the host for its save folder now (rate-limited) */

/* quickjoin.c */
int  quickjoin_install(void);                   /* patches the title's Story Mode dispatch; 0 = bytes differ */
int  quickjoin_at_title(void);                  /* title screen up, no transition, load or save running */
int  quickjoin_reload_system(void);             /* re-read rf4_sys.sav into the system buffer (title only) */
void quickjoin_tick(void);                      /* every frame: join once a waited-for host becomes ready */
void quickjoin_cancel(void);                    /* forget a Story Mode press that waits (the join was given up) */
