/* furn_logic.h - which children of g_gameMainTask are furniture actors (grounditems.c furn_park_tick,
 * DESIGN.md section 5 "Carried furniture"). Not every child of g_gameMainTask is an actor: the NPC
 * streaming controller "g_char" (NpcStreamingController_TaskInit +0xAD050) has a 72-byte work buffer
 * whose first two dwords are 1536, so treating work +0 as a task pointer and reading the name through it
 * faults. A furniture actor's task (TileObject_SpawnFurnitureVisualTask +0x191670) has the name
 * "furniture" (+0x4E5528) at task +0, and an actor's work +0 is its own task (Actor_AllocTask +0x9EBD0).
 * Both are checked here, the task's own name first. No game memory is touched beyond the pointers
 * passed in, so tests/furn_test.c runs it offline. */
#pragma once
#include <stdint.h>

#define FW_TASK_WORK   0xB0   /* Task_t +0xB0: the work buffer (the actor) */
#define FW_TASK_NEXT   0x70   /* Task_t +0x70: the next child */

/* the furniture actor of task, or NULL (name = the game's "furniture" string, compared by address) */
static __inline uint8_t *furn_task_actor(const uint8_t *task, const char *name)
{
    uint8_t *a;
    if (!task || !name || *(const char *const *)task != name) return NULL;
    a = *(uint8_t *const *)(task + FW_TASK_WORK);
    return a && *(const uint8_t *const *)a == task ? a : NULL;
}
