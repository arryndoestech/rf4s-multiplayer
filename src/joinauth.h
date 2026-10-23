/* Join approval and the session password (joinauth.c, joinauth_logic.h; DESIGN.md section 3 "Join
 * approval and the session password", section 4 for the messages).
 *
 * Host: a guest the transport accepted is not a player yet. It is "pending" until its M_JOINAUTH arrives
 * and (1) matches the session password ([mp] password, when one is set), and (2) the host lets it in from
 * the prompt ("Ask before a new player joins", [mp] ask_join, default on), unless it proves the rejoin
 * ticket the host gave that guest id when it let it in before during this run (a guest id alone, sent in
 * clear, proves nothing). Nothing of the world is sent to a pending guest (mp.c send_to drops it), its
 * messages wait here (reliable ones, bounded) and are handed to mp.c once it is in. A refusal sends
 * M_JOINSTATE JS_DENIED with the reason and drops the link a few seconds later.
 * Guest: answers the host's nonce, shows "waiting for the host" and takes a refusal. */
#pragma once
#include <stdint.h>

#define M_JOINAUTH  70   /* g->h, reliable: MsgJoinAuth, right after every ACCEPT (the answers to JoinReply.nonce) */
#define M_JOINSTATE 71   /* h->g, reliable: MsgJoinState, while the guest is pending (waiting, refused) */

#define JR_PASSWORD 0x01  /* JoinReply.auth: this host has a session password (MsgJoinAuth.mac must answer it) */
#define JR_ASK      0x02  /* JoinReply.auth: this host asks before letting a new player in */

#define JA_HAS_PASSWORD 0x01   /* MsgJoinAuth.flags: mac answers the nonce with this PC's password (else zero) */
#define JA_HAS_TICKET   0x02   /* MsgJoinAuth.flags: tmac answers it with the rejoin ticket this host gave (else zero) */

enum { JS_WAITING = 1, JS_DENIED = 2, JS_ADMITTED = 3 };   /* MsgJoinState.state */
enum { JD_DECLINED = 1, JD_TIMEOUT, JD_NO_PASSWORD, JD_WRONG_PASSWORD, JD_LOCKED, JD_NO_ANSWER, JD_RECENT, JD_IN_SESSION };   /* .code */

#pragma pack(push, 1)
typedef struct { uint8_t type, flags; uint8_t mac[32], tmac[32]; } MsgJoinAuth;                       /* 66 B */
/* why: UTF-8, NUL-terminated (JS_DENIED); ticket: JS_ADMITTED, the guest's proof for its next connections */
typedef struct { uint8_t type, state, code, secs; char why[64]; uint8_t ticket[16]; } MsgJoinState;   /* 84 B */
#pragma pack(pop)

#ifdef __cplusplus
extern "C" {
#endif

/* mp_init. ini: rf4mp.ini ([mp] password, ask_join; RF4MP_PASSWORD / RF4MP_ASK_JOIN override). admit:
 * mp.c's welcome of a guest (M_OPTIONS, ..., M_SAVES), called on the game thread; replay: one message the
 * guest sent while pending, handed over after admit. */
typedef void (*joinauth_admit_fn)(int peer, const uint8_t *blob, int len);
typedef void (*joinauth_replay_fn)(int peer, uint8_t *msg, int len);
void joinauth_init(const char *ini, int isHost, joinauth_admit_fn admit, joinauth_replay_fn replay);

/* ---- host */
/* accept_guest (network thread), for an accepted peer 1..3: the nonce and the JR_* flags into the reply */
void joinauth_host_fill_reply(int peer, uint8_t *auth, uint8_t nonce[16]);
/* NET_EV_CONNECT on the game thread: 1 = let it in now (call admit yourself), 0 = pending */
int  joinauth_host_connect(int peer, const uint8_t *blob, int len);
/* every message from a guest 1..3 first: 1 = taken here (M_JOINAUTH, or the peer is pending) */
int  joinauth_host_gate(int peer, const uint8_t *msg, int len, int reliable);
/* NET_EV_DISCONNECT: 1 = the peer was never let in (mp.c skips the player's leave) */
int  joinauth_host_disconnect(int peer);
int  joinauth_host_pending(int peer);       /* 1 = not let in yet (mp.c send_to drops world messages to it) */
void joinauth_tick(void);                   /* game thread, every frame: answers, timeouts, drops */

/* the prompt (overlay.cpp, any thread) */
typedef struct { unsigned serial; char name[32]; char addr[64]; int secsLeft, more; } JoinPrompt;
int  joinauth_prompt(JoinPrompt *out);       /* 1 = one waits for an answer (the oldest) */
void joinauth_prompt_answer(unsigned serial, int accept);
int  joinauth_is_host(void);
int  joinauth_ask(void);                     /* "Ask before a new player joins" */
void joinauth_set_ask(int on);               /* kept in rf4mp.ini [mp] ask_join */
int  joinauth_has_password(void);            /* a session password is set on this PC */
int  joinauth_password(uint8_t *out, int cap);   /* netcrypt: its UTF-8 bytes (for net_set_password), the length */

/* ---- guest */
/* mp_init: where this guest game keeps the host's rejoin ticket (rf4mp\<guest>\join_ticket.bin) */
void joinauth_guest_ticket_file(const char *path);
/* right after net_connect returned NET_OK (any thread): answers the host's nonce (M_JOINAUTH) */
void joinauth_guest_connected(const void *reply, int replyLen, uint64_t guestId);
/* M_JOINSTATE: returns its state (JS_*), 0 = not understood; a refusal's reason goes into why */
int  joinauth_guest_state(const uint8_t *msg, int len, char *why, int n);

#ifdef __cplusplus
}
#endif
