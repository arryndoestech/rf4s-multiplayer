/* guest_sleep.c: beds with a guest body present (only the host saves; the night passes when both are in bed). */
#pragma once
void guest_sleep_install(void);   /* once, from mp_init after the other hooks */
void guest_sleep_tick(void);      /* every lockstep tick, after inputs are applied, before tasks run */
