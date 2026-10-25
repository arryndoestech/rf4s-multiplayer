/* charmodel.c: "play as any character" - this PC's own player wears another character's model.
 *
 * Human-rig characters (villagers, travellers, soldiers, Pico, ...) use the game's own
 * Player_TransformToCharacterById (+0x165EB0, the retail "change appearance" path): model, scale and the
 * Lest/Frey clip set of that character's gender; nothing else is needed.
 * Own-rig characters (monsters, bosses, the dragon Ventuswill) get the same transform, but the player
 * keeps a human clip set (its state machine, attack timelines and weapon tables need 14497/14255), and
 * the player's post-tick is wrapped: after the game has ticked the human clip (all gameplay timing stays
 * the human clip's), the mapped clip of the monster's own set is sampled on top of it, so the monster
 * moves with its own idle / walk / run / hurt / attack clips. Cosmetic only: hit volumes, speed and
 * timing are the player's. See DESIGN.md (play as any character). */
#pragma once
#include <stdint.h>
#include "puppet.h"

void charmodel_install(void);                 /* once, after options_load(); checks code bytes, reads [mp] model / RF4MP_TEST_MODEL */
void charmodel_tick(void);                    /* every frame from the tick hook (game thread): builds the list, applies, re-applies */
void charmodel_set(int char_id);              /* 0 = the save's own character; stored in rf4mp.ini [mp] model (any thread) */
int  charmodel_get(void);                     /* the chosen char id */

/* the panel list (empty until the first world has loaded): entry 0 is "Default" */
int         charmodel_count(void);
const char *charmodel_name(int i);
int         charmodel_id(int i);
int         charmodel_kind(int i);            /* 0 default, 1 human rig (full), 2 own rig (clips remapped) */
const char *charmodel_name_of(int char_id);   /* label of a char id ("Default" for 0) */
int         charmodel_outfit_count(void);       /* Default plus this character's available model variants */
const char *charmodel_outfit_name(int i);
int         charmodel_outfit_get(void);
void        charmodel_outfit_set(int i);
int         charmodel_map_icon_of_model(uint32_t model);   /* minimap face icon of a costume model (0 = Lest/Frey) */

/* puppet.c: the sender's state carries the clip actually drawn (the monster clip and its time) */
void charmodel_capture_anim(PuppetState *o);
/* puppet.c: never attach a texture row as a model, never bind a non-clip file as a clip (received ids) */
int  charmodel_is_model_file(uint32_t file_index);   /* path ends in .bfres */
int  charmodel_is_clip_file(uint32_t file_index);    /* path ends in .bfskl */

/* The main character, Lest or Frey (DESIGN.md section 6 "Frey or Lest"): control flag +0x238 bit 0x8000000 of
 * this PC's own player. A guest in the host's world plays its own choice, rf4mp.ini [mp] gender=lest|frey
 * (RF4MP_GENDER overrides; empty = its record's, a new character the host's); the host's and every own save's
 * player keep their gender. */
int  charmodel_gender_now(void);              /* this PC's player: 0 Lest, 1 Frey, -1 none (written by the tick) */
int  charmodel_gender_pref(void);             /* the choice: 0 Lest, 1 Frey, -1 none */
int  charmodel_gender_live(void);             /* 1: a guest in the host's world, a choice switches now */
void charmodel_set_gender(int frey);          /* panel (any thread): stores the choice; the tick switches when it is live */
int  charmodel_gender_target(void *actor, int record);   /* mp.c: the gender a character gets (record = is_frey, -1 new) */
int  charmodel_switch_gender(void *actor, int frey);     /* mp.c (game thread): the game's own switch; 0 = unavailable */
int  charmodel_hidden(int i);                 /* panel: list entry i is not offered now (a main character's own body) */

/* mp.c glue */
void charmodel_suspend(void);                 /* back to the save's character now (apply_self runs next) */
void charmodel_resume(void);                  /* re-apply the choice on the next frame */
int  charmodel_real_outfit(int current);      /* the outfit the player really wears (actor +488 is 0 while a costume is on) */
void charmodel_presave(void);                 /* around rf3BackupSaveInit: actor +488 = the real outfit ... */
void charmodel_postsave(void);                /* ... and back to 0 */
