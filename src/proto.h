/* Session messages (mp.c), carried by net.c. First byte = message type. See DESIGN.md section 4. */
#pragma once
#include <stdint.h>
#include "puppet.h"
#include "pvp.h"
#include "monsters.h"
#include "companions.h"
#include "npcs.h"

#define PROTO 21      /* 21: netcrypt (net.c transport proto 2: encrypted, the host authenticated); 20: JoinReply.auth / .nonce, M_JOINAUTH / M_JOINSTATE (joinauth.h, join approval) */
#define M_NPC 40      /* both, see npcs.h (NpcMsgHdr.kind NK_*) */
enum { M_SAVES = 1, M_PLAYER, M_LOADED, M_DELTA, M_FULL, M_PAYLOAD, M_TEXT, M_OPTIONS, M_PVP_HIT, M_PVP_RESULT, M_NAME, M_VITALS, M_MONSTER, M_COMPANIONS, M_PLACE };
#define M_SAVED     23     /* g->h, reliable, type byte only: the guest used its save menu (its character was just sent) */
#define M_HOSTSTATE 25     /* h->g, reliable: MsgHostState, on connect and whenever it changes (quick join) */
#define M_SAVESREQ  26     /* g->h, reliable, type byte only: send me M_SAVES again (my copy of your slot is older) */
/* 27 = M_GROUND (grounditems.h): shared ground items */
#define M_CLOCKSET  72     /* both, reliable: MsgClockSet, a scene's clock op on its PC (g->h, relayed h->g) */
#define M_PEERLEFT  50     /* h->g, reliable: MsgPeerLeft, to the other guests when a guest disconnects */
#define PF_IN_WORLD 0x01   /* arrived in the field of a loaded world */
#define PF_IN_BED   0x02   /* waiting in bed for the night (sleep.c) */
#define PF_NIGHT    0x04   /* the night is being processed */
#define PF_BED_GO   0x08   /* host: everyone is in bed, the beds start now (before the host's own fade) */
#define MAX_PEERS   4      /* peer 0 = host, 1..3 = guests */

#pragma pack(push, 1)
/* build / label / JF_IGNORE_VERSION: version.h. name = the guest's player name (UTF-8), for the host's toasts. */
#define JF_IGNORE_VERSION 0x01   /* JoinBlob.flags: the guest lets a different mod build through */
typedef struct { uint32_t proto, exeStamp, exeSize; uint64_t guestId; uint64_t build; uint8_t flags; char label[16]; char name[24]; } JoinBlob;
/* why stays at +6, where every older build reads it (an older guest's refusal message box shows it).
 * auth: JR_* (joinauth.h); nonce: the password check's challenge for this connection (joinauth_logic.h). */
typedef struct { uint32_t proto; uint8_t accepted; uint8_t you; char why[64]; uint64_t build; char label[16];
                 uint8_t auth; uint8_t nonce[16]; } JoinReply;
typedef struct { uint8_t type; uint8_t from; uint8_t flags; int16_t slotFile; PuppetState st; } MsgPlayer;
typedef struct { uint8_t type; int16_t slotFile; } MsgLoaded;
typedef struct { uint8_t type, player, reason; } MsgPeerLeft;   /* reason = NET_BYE_* (net.h) */
/* optional 4th byte of M_LOADED (3-byte messages read as 0): the guest is still in the host's world
 * and only asks for a full snapshot again (out of step, a night it slept alone); the host keeps what
 * it holds there (box locks, event tokens, tile reservations, its companions, claims) */
#define ML_RESYNC 0x01
typedef struct { uint8_t type; uint8_t hasPayload; uint32_t night; } MsgFull;            /* + snapshot */
typedef struct { uint8_t type; uint32_t bits; } MsgOptions;                  /* host's session options */
/* hpscale: M_OPTIONS with the host's session values after the bits (options.c OPTV_*), sent with
 * 6 + 2 * nvals bytes; a receiver that knows only MsgOptions reads the bits */
#define OPTV_WIRE_MAX 8
typedef struct { uint8_t type; uint32_t bits; uint8_t nvals; uint16_t vals[OPTV_WIRE_MAX]; } MsgOptionsEx;
/* The host's world: in_world = loaded and arrived; slot_file 1..40 (-1 none: at the title, or a new
 * game not saved yet); bank = the Newlywed bank (files 21..40, g_saveConfigFlags bit 0x40);
 * file_size / file_mtime = the stamp of rf4_sNN.sav (size, last-write FILETIME; 0 = no file). */
typedef struct { uint8_t type; uint8_t in_world; int16_t slot_file; uint8_t bank; uint32_t file_size; uint64_t file_mtime; } MsgHostState;
typedef struct { uint8_t type, from, to; PvpHit h; } MsgPvpHit;             /* attacker -> victim (the host relays) */
typedef struct { uint8_t type, from, to; PvpResult r; } MsgPvpResult;       /* victim -> attacker */
#define M_PVP_NUMBERS 35   /* both, reliable: MsgPvpNumbers, to everyone (the host relays a guest's) */
typedef struct { uint8_t type, from; PvpNumbers n; } MsgPvpNumbers;
#define M_PVP_HEAL 63      /* caster -> target (the host relays), reliable: MsgPartyHeal (companions.h), partyheal */
typedef struct { uint8_t type, from; char name[24]; } MsgName;                /* reliable, UTF-8 */
typedef struct { uint8_t type, from; uint16_t room; int32_t hp, hp_max, rp, rp_max;
                 uint8_t in_field, reserved[3]; } MsgVitals;                  /* unreliable, every 30 frames */
#pragma pack(pop)
