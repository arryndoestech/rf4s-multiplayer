/* netstats_logic.h - netsave: the link verdict of the F9 panel's connection statistics (DESIGN.md
 * section 4, Link statistics). Pure logic, no game or socket access: tests/netstats_test.c.
 *
 * Inputs are what net.c's netc_stats reports for one peer: the smoothed round trip and its variation,
 * the time since the last datagram, and the last ~10 s window's pings / pongs (a PING every 250 ms,
 * answered by the other side's net thread, so a pong that never came is a datagram lost one way or the
 * other) and reliable fragments / resends.
 *
 * Verdict (the first rule that matches):
 *   lost      no datagram for NET_QUIET_DROP_MS (3 s) or more (the link waits up to link_timeout)
 *   measuring under NSV_MIN_PINGS pings in the window (the link just came up)
 *   bad       loss >= 10 %, or ping >= 400 ms, or resends >= 15 % of >= 20 fragments
 *   unstable  loss >= 2 %, or ping >= 200 ms, or jitter >= 60 ms, or resends >= 5 % of >= 20
 *             fragments, or no datagram for 1 s or more
 *   good      everything else
 * Loss is 1 - pongs / pings over the window; a pong of a ping sent before the window can make pongs
 * exceed pings by one: clamped at 0. */
#pragma once
#include <stdint.h>

enum { NSV_GOOD, NSV_UNSTABLE, NSV_BAD, NSV_LOST, NSV_MEASURING };

#define NSV_MIN_PINGS        8      /* 2 s of pings */
#define NSV_LOST_MS          3000   /* = NET_QUIET_DROP_MS */
#define NSV_BAD_LOSS_PM      100    /* per mille */
#define NSV_BAD_RTT_MS       400
#define NSV_BAD_RESEND_PM    150
#define NSV_UNST_LOSS_PM     20
#define NSV_UNST_RTT_MS      200
#define NSV_UNST_JITTER_MS   60
#define NSV_UNST_RESEND_PM   50
#define NSV_UNST_QUIET_MS    1000
#define NSV_MIN_FRAGS        20     /* fewer reliable fragments in the window: the resend rate is not judged */

typedef struct {
    int rttMs, jitterMs, quietMs;
    uint64_t pings, pongs, frags, resends;
} NsInput;

/* lost round trips in per mille of the pings in the window (0 with no pings) */
static __inline int ns_loss_pm(uint64_t pings, uint64_t pongs)
{
    if (!pings || pongs >= pings) return 0;
    return (int)((pings - pongs) * 1000 / pings);
}

/* resends in per mille of the fragments sent the first time; -1 = too few fragments to judge */
static __inline int ns_resend_pm(uint64_t frags, uint64_t resends)
{
    if (frags < NSV_MIN_FRAGS) return -1;
    return resends >= frags ? 1000 : (int)(resends * 1000 / frags);
}

static __inline int ns_verdict(const NsInput *in)
{
    int loss, rs;
    if (in->quietMs >= NSV_LOST_MS) return NSV_LOST;
    if (in->pings < NSV_MIN_PINGS) return NSV_MEASURING;
    loss = ns_loss_pm(in->pings, in->pongs);
    rs = ns_resend_pm(in->frags, in->resends);
    if (loss >= NSV_BAD_LOSS_PM || in->rttMs >= NSV_BAD_RTT_MS || rs >= NSV_BAD_RESEND_PM) return NSV_BAD;
    if (loss >= NSV_UNST_LOSS_PM || in->rttMs >= NSV_UNST_RTT_MS || in->jitterMs >= NSV_UNST_JITTER_MS
        || rs >= NSV_UNST_RESEND_PM || in->quietMs >= NSV_UNST_QUIET_MS) return NSV_UNSTABLE;
    return NSV_GOOD;
}

static __inline const char *ns_verdict_word(int v)
{
    switch (v) {
    case NSV_GOOD:     return "good";
    case NSV_UNSTABLE: return "unstable";
    case NSV_BAD:      return "bad";
    case NSV_LOST:     return "connection lost";
    default:           return "measuring";
    }
}

/* bytes over ms as bytes per second (0 for an empty window) */
static __inline uint64_t ns_rate(uint64_t bytes, int ms)
{
    return ms > 0 ? bytes * 1000 / (uint64_t)ms : 0;
}
