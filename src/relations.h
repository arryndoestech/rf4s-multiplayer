/* relations.c: dating, confessions, proposals, marriage and children are the host's (DESIGN.md
 * section 10c). The world has one spouse, one dating bit per villager, one date appointment and one
 * child, all synced; a guest in the host's world is kept out of all of it: the romance and family talks
 * are not chosen for it, its invite menu has no date or confession rows, the ring is refused, and its
 * scenes' romance writes and ops 275 / 281 / 292 do nothing. Its map entries skip the travellers' daily
 * friendship bump and keep the host's daily travellers; it is not asked out on festival eves, and the
 * player's birthday talk is the host's.
 * Every hook passes everything through on the host, in solo play and on a guest of its own world. */
#pragma once
#include <stdint.h>

void relations_install(void);   /* from npcs_install; every site byte-checked (logs what is on) */

/* npcs.c, for the guest's traveller records (relations.c roster_reconcile, chars 24..47): */
int  npcs_traveller_busy(int c);   /* 1 = held for a talk here: keep its record */
void npcs_traveller_gone(int c);   /* its record was destroyed: forget what npcs.c put into it */
