/* Controller support (pad.cpp): the F9 panel and the emote wheel on the game's own SDL controller. */
#pragma once
void pad_install(void);                    /* overlay_install: the two SDL2 controller imports, rf4mp.ini [ui] pad_* */
void pad_tick(int menuOk, int emoteOk);    /* mp.c tick hook, after the game's input tick (and blank_pad) */
int  pad_connected(void);                  /* the game read a controller in the last half second */
int  pad_wants_frame(void);                /* the emote wheel is up: overlay.cpp starts an ImGui frame */
void pad_imgui_feed(int panelOpen);        /* overlay.cpp, between the backends' NewFrame and ImGui::NewFrame */
void pad_draw(void);                       /* overlay.cpp: the emote wheel (foreground draw list) */
int  pad_emote_button(int icon, const char *label, float w);   /* overlay.cpp Emotes tab: picture + name (emoteicons) */
void pad_panel_hint(void);                 /* overlay.cpp: the panel's controller line (only with a controller) */
