/* Session messages (mp.c), carried by net.c. First byte = message type. See DESIGN.md section 4. */
#pragma once
#include <stdint.h>
#include "puppet.h"
#include "pvp.h"
#include "monsters.h"
#include "companions.h"

#define PROTO 14
enum { M_SAVES = 1, M_PLAYER, M_LOADED, M_DELTA, M_FULL, M_PAYLOAD, M_TEXT, M_OPTIONS, M_PVP_HIT, M_PVP_RESULT, M_NAME, M_VITALS, M_MONSTER, M_COMPANIONS, M_PLACE };
#define M_SAVED     23     /* g->h, reliable, type byte only: the guest used its save menu (its character was just sent) */
#define PF_IN_WORLD 0x01   /* arrived in the field of a loaded world */
#define PF_IN_BED   0x02   /* waiting in bed for the night (sleep.c) */
#define PF_NIGHT    0x04   /* the night is being processed */
#define MAX_PEERS   4      /* peer 0 = host, 1..3 = guests */

#pragma pack(push, 1)
typedef struct { uint32_t proto, exeStamp, exeSize; uint64_t guestId; } JoinBlob;
typedef struct { uint32_t proto; uint8_t accepted; uint8_t you; char why[64]; } JoinReply;
typedef struct { uint8_t type; uint8_t from; uint8_t flags; int16_t slotFile; PuppetState st; } MsgPlayer;
typedef struct { uint8_t type; int16_t slotFile; } MsgLoaded;
typedef struct { uint8_t type; uint8_t hasPayload; uint32_t night; } MsgFull;            /* + snapshot */
typedef struct { uint8_t type; uint32_t bits; } MsgOptions;                  /* host's session options */
typedef struct { uint8_t type, from, to; PvpHit h; } MsgPvpHit;             /* attacker -> victim (the host relays) */
typedef struct { uint8_t type, from, to; PvpResult r; } MsgPvpResult;       /* victim -> attacker */
typedef struct { uint8_t type, from; char name[24]; } MsgName;                /* reliable, UTF-8 */
typedef struct { uint8_t type, from; uint16_t room; int32_t hp, hp_max, rp, rp_max;
                 uint8_t in_field, reserved[3]; } MsgVitals;                  /* unreliable, every 30 frames */
#pragma pack(pop)
