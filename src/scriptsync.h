/* scriptsync.c - the guest plays with the host's scripts: rf3.mc, its dialogue text and em.bin.
 * See DESIGN.md section 3 "Custom scripts". */
#pragma once
#include <stdint.h>

#define M_FILEREQ 28   /* g->h, reliable: MsgFileReq */
#define M_FILE    29   /* h->g, reliable: MsgFile + data */

#pragma pack(push, 1)
/* loc = the guest's language ("eng", "deu", ...): a language file is sent in the guest's language */
typedef struct { uint8_t type; uint16_t id; char loc[4]; uint32_t size; uint64_t hash, cached; } MsgFileReq;
enum { FILE_SAME, FILE_CACHED, FILE_DATA, FILE_KEEP };
/* FILE_SAME: the guest's own copy is the host's; FILE_CACHED: its cached copy is; FILE_DATA: data
 * follows (comp 1 = XPRESS Huffman, size = the unpacked size); FILE_KEEP: the host could not read it */
typedef struct { uint8_t type; uint16_t id; uint8_t kind, comp; uint32_t size, packed; uint64_t hash; } MsgFile;
#pragma pack(pop)

int  scriptsync_install(const char *guestDir);              /* guest: hooks the startup loads */
void scriptsync_host_request(int peer, const uint8_t *msg, int len);   /* host: answer an M_FILEREQ */
void scriptsync_host_peer_joined(int peer);                /* host: a new link starts a fresh request budget */
int  scriptsync_status(char *buf, int n);                   /* guest: which files are the host's (F9 panel) */
/* guest, joining from the title (mp.c rejoin, again or after a failed boot join): ask whether the
 * scripts loaded at boot are the host's; answer: 1 the same (or the host could not read its own),
 * 2 the host's differs and its copy is staged, 0 different and not usable (*what names the file),
 * -1 not an awaited M_FILE */
int  scriptsync_rejoin_check(void);                         /* sends the requests; returns how many */
int  scriptsync_rejoin_answer(const uint8_t *msg, int len, char *what, int n);
int  scriptsync_rejoin_pending(void);
int  scriptsync_rejoin_staged(void);                        /* how many of the host's files wait to be swapped in */
/* at the title: the staged files go into the archive entries; 0 (and *why) when the game's script state
 * is live (a world loaded), nothing changed then. dry: only check that they can */
int  scriptsync_rejoin_swap(char *why, int n, int dry);
void scriptsync_rejoin_discard(void);                       /* drop the staged files and the awaited answers */
