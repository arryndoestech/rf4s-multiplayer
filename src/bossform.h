/* bossform.h: the pure decisions behind boss form changes on mirrors (DESIGN.md section 10, "Form
 * changes"), shared by monsters.c and tests/bossform_test.c. No game memory is read here.
 *
 * Three boss scripted actions of g_npcScriptedActionTable (+0x4D9EC0) change the char of the SAME actor
 * (an offline scan of RF4S.exe .text for `mov dword [reg+8], imm` with a boss char finds exactly these
 * three writes):
 *   slot 11 ScriptedAction11_TransformIntoChar229WithBarrageAndReloadScript (+0x8F3F0, write +0x8F52F):
 *           Ambrosia's pupa 228 -> the butterfly 229 (AI_mb40_1)
 *   slot  2 ScriptedAction02_TransformActorIntoNpc220 (+0x8CB40, write +0x8CD4D): Raccoon 189 -> Magnuto 220
 *   slot  0 ScriptedAction00_TransformIntoNpc221AttackAndRevert (+0x8C180, write +0x8C3B0): -> Magnuto 221
 *           (AI_mb30, the DLC raid boss; despite the IDB name the char is not written back)
 * Each sets actor +0x08 = the new char, Char_GetTemplate + Actor_RecomputeAllStats, keeps some stats, and
 * at the end of its cinematic swaps the model with Actor_SpawnCharacterChangeTransformTask (+0xA6900;
 * its task CharChangeTask_TickDelayedAttachAndCleanup +0xA69F0 attaches the new model 2 frames later).
 * Slot 11 holds stats +172 bit 0x100 from the char write to the model swap; slots 0/2 swap in the frame
 * of the write (slot 0 holds 0x100 too). Every other boss phase is a new actor a scene spawns (Ethelberd
 * 239 -> Ethelwill 236 -> 237, story bank 222) or a post-tick visual (Crystal Mammoth, Ancient Bone). */
#pragma once
#include <stdint.h>

#define BF_STATUS_TRANSFORMING 0x100u   /* stats +172: a form-change cinematic is between char write and model swap */

/* the form line of a char: chars of one actor's forms share it */
static __inline uint16_t bf_line(uint16_t c)
{
    if (c == 229) return 228;                       /* Ambrosia: pupa 228 -> butterfly 229 */
    if (c == 220 || c == 221) return 189;           /* Raccoon 189 -> Magnuto 220 / 221 */
    return c;
}
static __inline int bf_same_line(uint16_t a, uint16_t b) { return bf_line(a) == bf_line(b); }

/* the char the authority streams for a tracked actor: the displayed form. It follows actor +0x08 once
 * no form-change cinematic holds stats +172 bit 0x100 (the model is swapped at that moment), so the
 * mirrors change model when the authority's model changes, not at the start of the cinematic. */
static __inline uint16_t bf_shown(uint16_t shown, uint16_t charNow, uint32_t status)
{
    if (charNow == shown || (status & BF_STATUS_TRANSFORMING)) return shown;
    return charNow;
}

/* how a mirror replays a form change into `to` (the game's own recipe of the action that makes it) */
enum { BF_NONE = 0,
       BF_REFORM = 1,     /* slot 11 (229): recompute, level up to the old level by days, keep +444 / +8 / +218 */
       BF_KEEP = 2 };     /* slots 0 / 2 (220 / 221, and any other): keep stats +0x1A0..+0x203, +0, +8, +0x10..+0x1B,
                             carry the combat deltas +28..+43 over to the new template */
static __inline int bf_recipe(uint16_t from, uint16_t to)
{
    if (from == to || to < 48 || to > 253) return BF_NONE;
    return to == 229 ? BF_REFORM : BF_KEEP;
}

/* ticks a streamed boss waits for this PC's own event boss before a plain mirror is shown. After a story
 * defeat on this place (MEF_STORY: Ethelberd 239 -> Ethelwill 236 -> 237 in room 347, Boss_BeginDefeatSequence
 * +0xA8020 queues game event 27 and a story-bank 222 scene spawns the next phase) the next phase comes
 * from that one-PC scene, which never spawns one here: show it at once (an own one that appears later
 * still takes the mirror's place, boss_mirror_tick) */
static __inline uint32_t bf_bind_wait(int storyDefeatSeen, uint32_t normalWait)
{
    return storyDefeatSeen ? 0 : normalWait;
}

/* a mirror's own boss (boss_bind) may be an earlier form of the streamed one (a player who arrives
 * after the change: its event spawned the pupa): bind it, the next state then changes its form */
static __inline int bf_bind_ok(uint16_t ownChar, uint16_t streamedChar)
{
    return ownChar == streamedChar || bf_same_line(ownChar, streamedChar);
}
