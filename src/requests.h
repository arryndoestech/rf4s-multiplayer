/* requests.h - requests and Prince Point orders in a shared world (requests.c, DESIGN.md section 5
 * "Shops, requests and orders"). */
#pragma once
#include <stdint.h>

/* g->h, reliable: a guest's Prince Point order changed host-only state (MsgOrder). The guest has paid
 * (prince_points is a SUM region); the host applies the effect to its own copy, which the region then
 * brings back to everyone. Effects: 94 / 95 = typhoon sooner / later (weather work +0x4C, part of the
 * host-only region weather_state). */
#define M_ORDER 45

#pragma pack(push, 1)
typedef struct { uint8_t type; uint8_t effect; } MsgOrder;
#pragma pack(pop)

/* Once at load (mp.c): the kill-count hooks and the order hook. 0 = something did not match; what
 * did install still works on its own. */
int  requests_install(void);
/* every frame (mp.c session_frame): tells the players when the shared purse was overspent */
void requests_tick(void);
/* host: an M_ORDER from synced guest `from` */
void requests_on_message(int from, const uint8_t *msg, int len);
