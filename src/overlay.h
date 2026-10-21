/* In-game options panel (overlay.cpp, Dear ImGui). */
#pragma once
void overlay_install(void);
void overlay_toggle(void);     /* F9 */
int  overlay_is_open(void);    /* the panel has the keyboard and mouse */
int  overlay_chat_open(void);  /* the chat box (T) is open */
int  overlay_wants_input(void);/* the panel or the chat box has the keyboard: mp.c clears the pad */
