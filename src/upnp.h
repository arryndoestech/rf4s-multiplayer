/* Automatic port forwarding for the host: UPnP IGD, NAT-PMP as the fallback (upnp.c).
 *
 * upnp_start returns at once; discovery, mapping and lease renewal run on a background thread with
 * short timeouts, so the game thread never waits on the router. upnp_stop removes the mapping.
 * Every function is safe to call from any thread. The guest never calls any of this: only the host
 * receives unsolicited packets, so only the host needs a mapping.
 */
#pragma once
#include <stdint.h>

enum {
    UPNP_OFF,          /* not started, upnp=0, or stopped */
    UPNP_WORKING,      /* asking the router */
    UPNP_MAPPED,       /* the router forwards the port to this PC */
    UPNP_UNAVAILABLE,  /* no UPnP or NAT-PMP router answered */
    UPNP_FAILED        /* a router answered but refused or broke (upnp_status says why) */
};

typedef void (*upnp_log_fn)(const char *fmt, ...);

/* Host side, after net_host succeeded. enabled = 0 (upnp=0) only records the LAN address, so the
 * join address and the manual-forwarding hint still work. log may be NULL; it is called from the
 * background thread. Returns 1 if the background thread was started. */
int  upnp_start(uint16_t port, int enabled, upnp_log_fn log);
/* Removes the mapping (bounded: about 2.5 s for the thread plus one router request) and stops the
 * thread. Safe at process exit from DllMain: the deletion runs on the calling thread. */
void upnp_stop(void);
int  upnp_state(void);                    /* UPNP_* */
/* "Port forwarding: ..." one line; returns UPNP_*. */
int  upnp_status(char *buf, int n);
/* "Join address: <ip>:<port> ..." what a guest types into host= / port=. Returns 1 when it is an
 * internet address (mapped, public), 0 when it only works on the same network. */
int  upnp_join_address(char *buf, int n);
/* What the host should do by hand ("forward UDP 47774 to 192.168.1.20 ..."); returns 0 and an
 * empty string when nothing is needed or the router is still being asked. */
int  upnp_hint(char *buf, int n);
