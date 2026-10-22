/* Shared helpers: logging, executable memory near the image, call hooks and byte patches. */
#pragma once
#include <stdint.h>

void     mp_log(const char *fmt, ...);
uint8_t *exec_alloc(int size);   /* executable memory within +-2 GB of RF4S.exe (rel32 reach) */
int      hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest);
int      patch_bytes(uint32_t rva, const uint8_t *expect, const uint8_t *with, int n, const char *what);
void     mp_code_mark(uint32_t rva, int n);    /* a code range the mod wrote itself (write_code does it) */
int      mp_code_owned(uint32_t rva, int n);   /* 1 = it overlaps one (apsession.c refuses to patch there) */

/* mp.c: session state for feature files */
int      mp_session_running(void);   /* someone else shares this world right now */
int      mp_others_present(void);    /* same as mp_session_running */
int      mp_local_scene(int talkToo);   /* a scene runs on this PC (talkToo 0: not a plain villager talk) */
int      mp_is_host(void);           /* this PC is the host (or local/solo) */
uint32_t mp_tick(void);              /* frames since boot (local) */
void     mp_set_in_bed(int on);      /* sleep.c: this player waits in bed */
int      mp_all_in_bed(void);        /* everyone sharing the world is in bed */
void     mp_night_begin(void);       /* Player_SleepInBed is about to run */
void     mp_night_end(void);         /* ... and has returned */
void     mp_bed_go(void);            /* host: everyone is in bed, all beds start now */
void     mp_bed_idle(void);          /* sleep.c: no bed here any more: this PC's bed flags go down (daybugs) */
int      mp_bed_night_passed(void);  /* sleep.c, guest: the host's morning came while this player was in bed */

/* fixes.c: quality-of-life patches, applied in every mode (also without multiplayer) */
void     fixes_apply(const char *ini);
