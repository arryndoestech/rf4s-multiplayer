/* noescape.h - noescape: the host's "Disable Escape" session value (DESIGN.md section 14, Disable
 * Escape). The value is options.c OPTV_NO_ESCAPE (noescape_logic.h NE_*); this module hooks Escape's
 * gate in RF4S.exe and refuses this PC's player's Escape the way the game refuses it. */
#pragma once

void noescape_install(void);   /* mp_init: the two ways into Player_BeginToolUseOrCancel (+0x176170) */
