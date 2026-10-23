/* sharedfiles.c - the guest loads the host's loose override files (e.g. an Archipelago seed's
 * Bundle\mods\archipelago). See DESIGN.md section 3 "Shared files". */
#pragma once
#include <stdint.h>

#define M_SHARELIST 32   /* h->g, reliable, on connect before M_SAVES: MsgShareList + count x ShareEntry */
#define M_SHAREREQ  33   /* g->h, reliable: MsgShareReq + count x u16 index into the list */
#define M_SHAREFILE 34   /* h->g, reliable: MsgShareFile + data */

#define SHARE_NAME 64

#pragma pack(push, 1)
typedef struct { uint8_t type; uint16_t count; } MsgShareList;
typedef struct { char name[SHARE_NAME]; uint32_t size; uint64_t hash; } ShareEntry;   /* bare file name */
typedef struct { uint8_t type; uint16_t count; } MsgShareReq;
/* comp 1 = XPRESS Huffman, size = the unpacked size; hash = FNV-64 of the unpacked bytes;
 * comp SHARE_GONE = the host cannot send it (no data): the guest stops waiting for it */
#define SHARE_GONE 0xFF
typedef struct { uint8_t type; uint16_t index; uint8_t comp; uint32_t size, packed; uint64_t hash; } MsgShareFile;
#pragma pack(pop)

/* gameDir: the game folder; folders: ';'-separated folders under Bundle (host: what it shares) */
void sharedfiles_set_guest_subdir(const char *sub);   /* "guest" (default) or "guestN" (mp.c guest_slot); before init */
void sharedfiles_init(const char *gameDir, const char *folders, int guest);
int  sharedfiles_install(void);                                      /* guest: hooks the loose-file index */

/* host */
void sharedfiles_host_list(int peer);                                /* send M_SHARELIST (on connect) */
void sharedfiles_host_request(int peer, const uint8_t *msg, int len);   /* queue an M_SHAREREQ's files */
void sharedfiles_host_tick(void);                                    /* send one queued file per frame */
void sharedfiles_set_backlog(uint64_t (*fn)(int peer));             /* host: bytes queued for a peer; the tick waits over 16 MB */
void sharedfiles_peer_left(int peer);                                /* drop its queued files and its list */
void sharedfiles_session_end(void);                                  /* drop every queued file */

/* guest, inside the join (mp.c guest_join) */
void sharedfiles_guest_list(const uint8_t *msg, int len);           /* M_SHARELIST: request what is missing */
void sharedfiles_guest_file(const uint8_t *msg, int len);           /* M_SHAREFILE */
int  sharedfiles_guest_pending(void);                               /* requested files not here yet */
void sharedfiles_guest_abort(void);                                 /* join failed: use none of them */
int  sharedfiles_status(char *buf, int n);                          /* guest: "Files: ..." (F9 panel), 0 = none */

/* guest, joining again from the title (mp.c rejoin): 1 = this M_SHARELIST names the files this game
 * started with (the game's file index was built from those), 0 = it differs */
int  sharedfiles_guest_same_list(const uint8_t *msg, int len);
/* guest whose boot join failed, joining from the title: 1 = the host shares nothing, or each file it lists
 * is in this PC's own shared folders (same size and hash), so the game's index already holds them; 0 = a
 * restart is needed (mp.c then downloads them with sharedfiles_guest_list / _file and _abort, so the next
 * start joins quickly) */
int  sharedfiles_guest_own_match(const uint8_t *msg, int len);
