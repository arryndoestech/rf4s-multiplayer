/* natpanel.cpp - the F9 panel's NAT traversal lines (DESIGN.md section 4 NAT punch-through and relay,
 * section 14). Drawn by overlay.cpp's Session tab under the port forwarding lines.
 *
 * Host: the join code (with Copy) for guests behind routers, the STUN / relay status, a field for a
 * guest's reply code ("Let in" starts the punch packets, net_punch), and how each guest is linked:
 * direct (UPnP when upnp.c mapped the port), punched or relayed. Guest: how its link to the host came up. */
#include "imgui.h"
#include <stdio.h>
#include <string.h>

extern "C" {
#include "net.h"
#include "upnp.h"
}

static const char *link_name(int link, int host)
{
    switch (link) {
    case NET_LINK_PUNCHED: return "punched through";
    case NET_LINK_RELAYED: return "through the relay";
    case NET_LINK_DIRECT:  return host && upnp_state() == UPNP_MAPPED ? "direct (UPnP)" : "direct";
    default:               return "?";
    }
}

/* Session tab, first line (host): the join code with Copy, what a guest needs before anything else */
extern "C" void natpanel_code_row(void)
{
    char code[NET_JOINCODE_LEN];
    if (net_my_id() != 0 || !net_join_code(code, sizeof code)) return;
    ImGui::Text("Join code: %s", code);
    ImGui::SameLine();
    if (ImGui::SmallButton("Copy##joincode_top")) ImGui::SetClipboardText(code);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Give this code to the other players: they enter it when they join.\nA guest behind a router then shows a reply code: enter it under Connection.");
    ImGui::Separator();
}

extern "C" void natpanel_draw(void)
{
    static char reply[64], note[160];
    char line[256], code[NET_JOINCODE_LEN];
    int me = net_my_id(), i, n = 0;
    if (me < 0) return;
    if (me > 0) {
        snprintf(line, sizeof line, "Link to the host: %s, encrypted", link_name(net_link(0), 0));
        ImGui::TextDisabled("%s", line);
        if (net_identity_line(line, sizeof line)) ImGui::TextDisabled("%s", line);   /* netcrypt: how the host was checked */
        return;
    }
    if (net_identity_line(line, sizeof line)) {   /* netcrypt: what a guest checks after a key-change warning */
        ImGui::Text("%s", line);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Guests that join by address remember it. If one is warned that your identity changed,\n"
                              "it can check it against this. It is kept in rf4mp\\host_key.bin: never share that file.");
    }
    if (net_join_code(code, sizeof code)) {
        ImGui::Text("Join code: %s", code);
        ImGui::SameLine();
        if (ImGui::SmallButton("Copy##joincode")) ImGui::SetClipboardText(code);
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
        ImGui::TextDisabled("For a guest behind a router: it puts the code in host= of its rf4mp.ini. Its join window then shows a reply code: enter it here.");
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
        ImGui::InputTextWithHint("##replycode", "a guest's reply code", reply, sizeof reply);
        ImGui::SameLine();
        if (ImGui::SmallButton("Paste")) {
            const char *t = ImGui::GetClipboardText();
            if (t) snprintf(reply, sizeof reply, "%s", t);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Let in")) {
            if (net_punch(reply, note, sizeof note)) reply[0] = 0;
        }
        if (note[0]) ImGui::TextDisabled("%s", note);
    }
    if (net_nat_line(line, sizeof line)) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30);
        ImGui::TextDisabled("%s", line);
        ImGui::PopTextWrapPos();
    }
    line[0] = 0;
    for (i = 1; i < NET_MAX_PEERS; i++) {
        size_t k = strlen(line);
        if (!net_peer_connected(i)) continue;
        snprintf(line + k, sizeof line - k, "%sPlayer %d %s", n++ ? ", " : "Links: ", i + 1, link_name(net_link(i), 1));
    }
    if (n) ImGui::TextDisabled("%s", line);
}
