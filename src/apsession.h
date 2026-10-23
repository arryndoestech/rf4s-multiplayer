/* apsession.c - an Archipelago seed's in-memory patches for the guests (DESIGN.md section 3,
 * "Archipelago session"). The Archipelago client patches only the host's game; it writes what it
 * applied into <game>\Bundle\mods\archipelago\ap_session.json (format 1, apsession_logic.h). The host's
 * mod sends that file to the guests (M_APSESSION); a guest applies the same patches and code caves to
 * its own game while it plays the host's world, and takes them out again when it leaves. */
#pragma once
#include <stdint.h>

#define M_APSESSION 37   /* h->g, reliable: MsgApSession + the file (size 0 = the host has no session) */

#pragma pack(push, 1)
/* comp 1 = XPRESS Huffman; size = the file's size (at most AP_MAX_FILE); hash = FNV-64 of the file */
typedef struct { uint8_t type, comp; uint32_t size, packed; uint64_t hash; } MsgApSession;
#pragma pack(pop)

void apsession_init(const char *gameDir, int host, int guest);   /* mp_init; guest: hooks the patch-bundle mount */
/* every frame on the game thread. host: polls the file (every 2 s); link: this PC is in a session (a
 * guest: connected to its host); ready: a guest's join has passed its checks (not joining from the title) */
void apsession_tick(int host, int link, int ready);
void apsession_host_peer_joined(int peer);                   /* host: send the session (after M_SHARELIST) */
void apsession_host_peer_left(int peer);
void apsession_guest_msg(const uint8_t *msg, int len);       /* guest: M_APSESSION (also inside the boot join) */
void apsession_shutdown(void);                               /* the game is closing: restore everything */
int  apsession_status(char *buf, int n);                     /* F9 panel line; 0 = nothing to say */
/* guest: the host's session holds code this mod does not know (apsession_logic.h ap_filter): 1 = the
 * player must answer (count, the first unknown entry, seconds until it counts as Deny) */
int  apsession_prompt(int *count, char *what, int n, int *secsLeft);
void apsession_prompt_answer(int allow);                     /* 1 Allow for this session, 0 Deny */
