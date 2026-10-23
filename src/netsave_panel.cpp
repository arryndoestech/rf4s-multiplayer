/* netsave_panel.cpp - netsave: the F9 panel's link statistics and save reminder (DESIGN.md section 4
 * Link statistics, section 14 Save reminder). Drawn by overlay.cpp: netstats_draw and the save line
 * in the Session tab, savenag_draw in the This PC tab.
 *
 * Link statistics: one block per connected peer (a guest: its link to the host; the host: every
 * guest) from net_stats, judged by netstats_logic.h. Nothing is sent for it: the PINGs net.c sends
 * every 250 ms anyway give the round trips and the loss, the counters cost a few adds. */
#include "imgui.h"
#include <stdio.h>
#include <string.h>

extern "C" {
#include "net.h"
#include "upnp.h"
#include "hud.h"
#include "netstats_logic.h"
#include "savenag.h"
#include "savenag_logic.h"
}

static const char *ns_link_name(int link, int host)
{
    switch (link) {
    case NET_LINK_PUNCHED: return "punched through";
    case NET_LINK_RELAYED: return "relayed";
    case NET_LINK_DIRECT:  return host && upnp_state() == UPNP_MAPPED ? "direct (UPnP)" : "direct";
    default:               return "?";
    }
}

static ImVec4 ns_color(int v)
{
    switch (v) {
    case NSV_GOOD:     return ImVec4(0.45f, 0.90f, 0.45f, 1.0f);
    case NSV_UNSTABLE: return ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
    case NSV_BAD:
    case NSV_LOST:     return ImVec4(1.00f, 0.40f, 0.35f, 1.0f);
    default:           return ImVec4(0.70f, 0.70f, 0.70f, 1.0f);
    }
}

static void ns_rate_text(char *buf, int n, uint64_t bps)
{
    if (bps >= 1024 * 1024) snprintf(buf, n, "%.1f MB/s", bps / (1024.0 * 1024.0));
    else if (bps >= 1024) snprintf(buf, n, "%.1f KB/s", bps / 1024.0);
    else snprintf(buf, n, "%u B/s", (unsigned)bps);
}

static void ns_age_text(char *buf, int n, int ms)
{
    if (ms < 0) snprintf(buf, n, "none yet");
    else if (ms < 1000) snprintf(buf, n, "just now");
    else if (ms < 60000) snprintf(buf, n, "%.1f s ago", ms / 1000.0);
    else snprintf(buf, n, "%d min ago", ms / 60000);
}

static void ns_peer(int peer, int host)
{
    NetStats s;
    NsInput in;
    char who[64], line[256], rin[24], rout[24], age[24];
    const char *name;
    int v, loss, rs, up;
    if (!net_stats(peer, &s)) return;
    in.rttMs = s.rttMs;
    in.jitterMs = s.rttVarMs;
    in.quietMs = s.quietMs;
    in.pings = s.winPings;
    in.pongs = s.winPongs;
    in.frags = s.winFrags;
    in.resends = s.winResends;
    v = ns_verdict(&in);
    name = hud_player_name(peer);
    if (!host) snprintf(who, sizeof who, "The host");
    else if (name && name[0]) snprintf(who, sizeof who, "Player %d (%s)", peer + 1, name);
    else snprintf(who, sizeof who, "Player %d", peer + 1);
    overlay_note_text(who);   /* a name's characters into the font atlas */
    ImGui::Bullet();
    ImGui::TextUnformatted(who);
    ImGui::SameLine();
    ImGui::TextColored(ns_color(v), "%s", ns_verdict_word(v));
    ImGui::SameLine();
    ImGui::TextDisabled("- %s", ns_link_name(net_link(peer), host));
    ImGui::Indent();
    loss = ns_loss_pm(in.pings, in.pongs);
    rs = ns_resend_pm(in.frags, in.resends);
    if (s.lastRttMs >= 0)
        snprintf(line, sizeof line, "Ping %d ms (now %d, average %d, jitter %d); lost %d.%d%%",
                 s.rttMs, s.lastRttMs, s.avgRttMs, s.rttVarMs, loss / 10, loss % 10);
    else snprintf(line, sizeof line, "Ping: measuring");
    if (rs >= 0) { size_t k = strlen(line); snprintf(line + k, sizeof line - k, ", resent %d.%d%%", rs / 10, rs % 10); }
    ImGui::TextDisabled("%s", line);
    ns_rate_text(rin, sizeof rin, ns_rate(s.winRecv, s.winMs));
    ns_rate_text(rout, sizeof rout, ns_rate(s.winSent, s.winMs));
    ns_age_text(age, sizeof age, s.dataQuietMs);
    snprintf(line, sizeof line, "In %s, out %s; last message %s", rin, rout, age);
    ImGui::TextDisabled("%s", line);
    up = s.upMs / 1000;
    snprintf(line, sizeof line, "Connected %d:%02d:%02d; drops survived %u, address changes %u",
             up / 3600, up / 60 % 60, up % 60, s.drops, s.moves);
    ImGui::TextDisabled("%s", line);
    ImGui::Unindent();
}

extern "C" void netstats_draw(void)
{
    int me = net_my_id(), i, any = 0;
    if (me < 0) return;
    for (i = me == 0 ? 1 : 0; i < (me == 0 ? NET_MAX_PEERS : 1); i++) any |= net_peer_connected(i);
    if (!any) return;
    if (!ImGui::CollapsingHeader("Connection quality", ImGuiTreeNodeFlags_DefaultOpen)) return;
    if (me == 0) { for (i = 1; i < NET_MAX_PEERS; i++) if (net_peer_connected(i)) ns_peer(i, 1); }
    else ns_peer(0, 0);
    ImGui::TextDisabled("Over the last %d s. Good: ping under 200 ms, under 2%% lost.", NET_STATS_WINDOW_S);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Unstable: ping 200 ms or more, jitter 60 ms or more, 2%% or more lost, 5%% or more resent,\n"
                          "or silent for a second. Bad: ping 400 ms or more, 10%% or more lost, 15%% or more resent.\n"
                          "Connection lost: nothing heard for 3 s (the session waits for the link to come back).");
}

/* the host's "Last saved" line (Session tab) */
extern "C" void savenag_line_draw(void)
{
    char line[128];
    if (!savenag_line(line, sizeof line)) return;
    ImGui::TextDisabled("%s", line);
}

/* the host's save reminder setting (This PC tab) */
extern "C" void savenag_draw(void)
{
    bool on;
    int d;
    if (net_my_id() != 0) return;   /* hosting only: only the host's save keeps the world */
    ImGui::Separator();
    on = savenag_on() != 0;
    if (ImGui::Checkbox("Remind me to save", &on)) savenag_set_on(on);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Only your saves keep the shared world and the guests' progress.\n"
                          "A message after this many game days without saving, then once a day until you save.");
    if (!on) return;
    ImGui::SameLine();
    d = savenag_days();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    if (ImGui::SliderInt("##savedays", &d, SN_DAYS_MIN, SN_DAYS_MAX, d == 1 ? "after %d day" : "after %d days",
                         ImGuiSliderFlags_AlwaysClamp))
        savenag_set_days(d);
}
