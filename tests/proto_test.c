/* Session protocol layout test (DESIGN.md section 4 "Session messages"): every message type is used
 * by one module only, and the wire structs keep the sizes the other side's build expects. A change
 * here is a protocol change: bump PROTO (proto.h) or the struct's version, then update the numbers
 * below and DESIGN.md. Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "proto.h"
#include "locks.h"
#include "events.h"
#include "world.h"
#include "grounditems.h"
#include "emotes.h"
#include "chat.h"
#include "barnsync.h"
#include "scriptsync.h"
#include "sharedfiles.h"
#include "apsession.h"
#include "hud.h"
#include "requests.h"
#include "net.h"
#include "state_sync.h"
#include "flight_logic.h"
#include "desync.h"
#include "stats.h"
#include "joinauth.h"

#define M_CHESTS 30   /* chests.c keeps its own define */

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)
#define SIZE(t, n) CHECK(sizeof(t) == (n), #t " is %d bytes, expected %d", (int)sizeof(t), (n))

int main(void)
{
    static const struct { int id; const char *name; } ids[] = {
        { M_SAVES, "M_SAVES" }, { M_PLAYER, "M_PLAYER" }, { M_LOADED, "M_LOADED" }, { M_DELTA, "M_DELTA" },
        { M_FULL, "M_FULL" }, { M_PAYLOAD, "M_PAYLOAD" }, { M_TEXT, "M_TEXT" }, { M_OPTIONS, "M_OPTIONS" },
        { M_PVP_HIT, "M_PVP_HIT" }, { M_PVP_RESULT, "M_PVP_RESULT" }, { M_NAME, "M_NAME" }, { M_VITALS, "M_VITALS" },
        { M_MONSTER, "M_MONSTER" }, { M_COMPANIONS, "M_COMPANIONS" }, { M_PLACE, "M_PLACE" },
        { M_LOCK, "M_LOCK" }, { M_LOCKREPLY, "M_LOCKREPLY" }, { M_DEPOSIT, "M_DEPOSIT" }, { M_DEPOSITBACK, "M_DEPOSITBACK" },
        { M_EVENT, "M_EVENT" }, { M_EVENTREPLY, "M_EVENTREPLY" }, { M_EVENTNOTE, "M_EVENTNOTE" },
        { M_SAVED, "M_SAVED" }, { M_WALLOC, "M_WALLOC" }, { M_HOSTSTATE, "M_HOSTSTATE" }, { M_SAVESREQ, "M_SAVESREQ" },
        { M_GROUND, "M_GROUND" }, { M_FILEREQ, "M_FILEREQ" }, { M_FILE, "M_FILE" }, { M_CHESTS, "M_CHESTS" },
        { M_EMOTE, "M_EMOTE" }, { M_SHARELIST, "M_SHARELIST" }, { M_SHAREREQ, "M_SHAREREQ" }, { M_SHAREFILE, "M_SHAREFILE" },
        { M_PVP_NUMBERS, "M_PVP_NUMBERS" }, { M_CHAT, "M_CHAT" }, { M_NPC, "M_NPC" }, { M_BARN, "M_BARN" },
        { M_ORDER, "M_ORDER" },
        { M_WOBJ, "M_WOBJ" },
        { M_PEERLEFT, "M_PEERLEFT" },
        { M_FLIGHT, "M_FLIGHT" },
        { M_SYNCCHK, "M_SYNCCHK" },
        { M_PVP_HEAL, "M_PVP_HEAL" },
        { M_APSESSION, "M_APSESSION" },
        { M_STATS, "M_STATS" },
        { M_JOINAUTH, "M_JOINAUTH" }, { M_JOINSTATE, "M_JOINSTATE" },
    };
    int n = (int)(sizeof ids / sizeof ids[0]), i, j;

    /* 1. one module per message type, all in a byte, none 0 */
    for (i = 0; i < n; i++) {
        CHECK(ids[i].id > 0 && ids[i].id < 256, "%s = %d", ids[i].name, ids[i].id);
        for (j = i + 1; j < n; j++) CHECK(ids[i].id != ids[j].id, "%s and %s are both %d", ids[i].name, ids[j].name, ids[i].id);
    }
    CHECK(M_PLACE == 15 && M_SAVES == 1, "proto.h enum moved (M_SAVES %d, M_PLACE %d)", M_SAVES, M_PLACE);

    /* 2. versions this test was written against (DESIGN.md) */
    CHECK(PROTO == 20, "PROTO %d", PROTO);
    printf("PROTO %d, PuppetState v%d, companions v%d, monsters v%d, villagers v%d\n",
           PROTO, PUPPET_STATE_VER, COMP_VER, MON_VER, NPC_VER);

    /* 3. struct sizes (packed, little-endian) */
    SIZE(JoinBlob, 69);
    SIZE(JoinReply, 111);
    CHECK(offsetof(JoinReply, why) == 6, "JoinReply.why moved (older builds read it at +6)");
    SIZE(MsgJoinAuth, 66);
    SIZE(MsgJoinState, 84);
    SIZE(MsgPlayer, 5 + 64);
    SIZE(PuppetState, 64);
    CHECK(offsetof(PuppetState, carrier) == 61 && offsetof(PuppetState, lifted) == 62, "PuppetState carrier/lifted moved");
    SIZE(MsgLoaded, 3);
    SIZE(MsgPeerLeft, 3);
    SIZE(MsgApSession, 18);
    SIZE(MsgFull, 6);
    SIZE(MsgOptions, 5);
    SIZE(MsgOptionsEx, 22);   /* hpscale: sent as 6 + 2 * nvals */
    SIZE(MsgHostState, 17);
    SIZE(MsgName, 26);
    SIZE(MsgVitals, 24);
    SIZE(PvpHit, 112);
    SIZE(PvpResult, 12);
    SIZE(MsgPvpHit, 3 + 112);
    SIZE(MsgPvpResult, 3 + 12);
    SIZE(CompState, 124);
    SIZE(MsgPlace, 40);
    SIZE(MonMazeRun, 28);
    SIZE(MsgGround, 56);
    SIZE(MsgFlightHdr, 12);
    SIZE(FlightRec, 24);
    SIZE(MsgWorldAlloc, 18);
    SIZE(MsgWorldObj, 36);
    SIZE(MsgShareList, 3);
    SIZE(ShareEntry, 76);
    SIZE(MsgShareReq, 3);
    SIZE(MsgShareFile, 20);
    SIZE(MsgOrder, 2);

    /* 4. M_CHAT: the text length is a u8; a line and a name fit the HUD's buffers */
    CHECK(CHAT_TEXT_BYTES - 1 <= 255, "CHAT_TEXT_BYTES %d does not fit the u8 length", CHAT_TEXT_BYTES);
    CHECK(CHAT_MAX_CHARS * 2 >= CHAT_TEXT_BYTES - 1, "CHAT_MAX_CHARS %d", CHAT_MAX_CHARS);
    {
        MsgName m;
        ChatLine l;
        CHECK(sizeof m.name == HUD_NAME_BYTES && sizeof l.name == HUD_NAME_BYTES && sizeof ((JoinBlob *)0)->name == HUD_NAME_BYTES,
              "name buffers differ (MsgName %d, ChatLine %d, JoinBlob %d, HUD %d)", (int)sizeof m.name, (int)sizeof l.name,
              (int)sizeof ((JoinBlob *)0)->name, HUD_NAME_BYTES);
    }

    /* 5. one number of players (host + 3 guests): the transport, the session, the puppets, the monsters,
     * the state sync and the wire arrays sized per player agree (DESIGN.md section 19 lists the rest) */
    CHECK(NET_MAX_PEERS == MAX_PEERS && MON_PLAYERS == MAX_PEERS && PUPPET_MAX_PEERS == MAX_PEERS - 1
          && SS_MAX_PEERS == MAX_PEERS - 1, "player limits differ (net %d, session %d, monsters %d, puppets %d, state sync %d)",
          NET_MAX_PEERS, MAX_PEERS, MON_PLAYERS, PUPPET_MAX_PEERS, SS_MAX_PEERS);
    CHECK(sizeof ((NpcOwners *)0)->ack / sizeof ((NpcOwners *)0)->ack[0] == MAX_PEERS, "NpcOwners.ack is not per player");

    if (g_fail) { printf("%d FAILURES\n", g_fail); return 1; }
    printf("all passed (%d message types)\n", n);
    return 0;
}
