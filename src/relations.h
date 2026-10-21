/* relations.c: dating, confessions, proposals, marriage and children are the host's (DESIGN.md
 * section 10c). The world has one spouse, one dating bit per villager, one date appointment and one
 * child, all synced; a guest in the host's world is kept out of all of it: the romance and family talks
 * are not chosen for it, its invite menu has no date or confession rows, the ring is refused, and its
 * scenes' romance writes and ops 275 / 281 / 292 do nothing. Its map entries skip the daily child bump.
 * Every hook passes everything through on the host, in solo play and on a guest of its own world. */
#pragma once
#include <stdint.h>

void relations_install(void);   /* from npcs_install; every site byte-checked (logs what is on) */
