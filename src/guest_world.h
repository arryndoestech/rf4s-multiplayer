/* guest_world.c: world interaction for the guest body (talking, map exits, knock-out). */
#pragma once
#include <stdint.h>

void guest_world_install(void);                 /* once, from mp_init (all hooks check their call site) */
void guest_world_tick(void);                    /* inside the lockstep tick, after inputs, before tasks */
int  guest_world_guest_owns_dialogue(void);     /* 1: a dialogue/event the guest started is up -> its pad drives the global block */
int  guest_world_guest_is_down(void);           /* 1: the guest body is knocked out and waiting to revive */
void guest_world_neutral_pad(uint8_t *block);   /* zero the edge/held/key/stick fields of a 200-byte pad block */
