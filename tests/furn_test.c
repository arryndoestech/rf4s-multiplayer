/* Standalone test of the furniture task walk (src/furn_logic.h; build: tests\build_tests.bat).
 * The walk over g_gameMainTask's children must not read through a work buffer that is no actor: the
 * NPC streaming controller "g_char" keeps two dwords 1536 at work +0 (reading through them faulted the
 * whole ground items module off on the first carried piece of furniture, 2026-10-22). */
#include <stdio.h>
#include <string.h>
#include "../src/furn_logic.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static const char s_furniture[] = "furniture", s_char[] = "char", s_gchar[] = "g_char";

typedef struct { uint8_t b[224]; } Task;
typedef struct { uint8_t b[600]; } Work;

static void set_ptr(void *at, const void *p) { memcpy(at, &p, sizeof p); }

int main(void)
{
    static Task t[5];
    static Work w[5];
    uint32_t gchar[18];
    uint8_t *found[5];
    int i, n = 0;

    memset(gchar, 0, sizeof gchar);
    gchar[0] = gchar[1] = gchar[2] = 1536;   /* NpcStreamingController_TaskInit: work[0..2] = 1536 */
    gchar[11] = 0x4346D400u;

    /* 0: g_char (work +0 = 0x0000060000000600, no pointer); 1: a furniture actor; 2: a "char" actor;
     * 3: a furniture-named task whose work +0 is not its task; 4: a furniture actor without work */
    set_ptr(t[0].b, s_gchar);     set_ptr(t[0].b + FW_TASK_WORK, gchar);
    set_ptr(t[1].b, s_furniture); set_ptr(t[1].b + FW_TASK_WORK, w[1].b); set_ptr(w[1].b, t[1].b);
    set_ptr(t[2].b, s_char);      set_ptr(t[2].b + FW_TASK_WORK, w[2].b); set_ptr(w[2].b, t[2].b);
    set_ptr(t[3].b, s_furniture); set_ptr(t[3].b + FW_TASK_WORK, w[3].b); set_ptr(w[3].b, t[0].b);
    set_ptr(t[4].b, s_furniture);
    for (i = 0; i < 5; i++) set_ptr(t[i].b + FW_TASK_NEXT, t[(i + 1) % 5].b);

    {   /* the walk as furn_park_tick does it: around the ring once */
        const uint8_t *first = t[0].b, *cur = first;
        int guard = 0;
        do {
            uint8_t *a = furn_task_actor(cur, s_furniture);
            if (a && n < 5) found[n++] = a;
            cur = *(uint8_t *const *)(cur + FW_TASK_NEXT);
        } while (cur && cur != first && ++guard < 8192);
    }
    CHECK(n == 1);
    CHECK(n >= 1 && found[0] == w[1].b);
    CHECK(furn_task_actor(t[0].b, s_furniture) == NULL);   /* g_char: its work buffer is never read */
    CHECK(furn_task_actor(t[2].b, s_furniture) == NULL);   /* another actor */
    CHECK(furn_task_actor(t[3].b, s_furniture) == NULL);   /* work +0 is not this task */
    CHECK(furn_task_actor(t[4].b, s_furniture) == NULL);   /* no work buffer */
    CHECK(furn_task_actor(NULL, s_furniture) == NULL);
    CHECK(furn_task_actor(t[1].b, NULL) == NULL);
    {   /* the name is compared by address (the game's own string), not by text */
        static const char copy[] = "furniture";
        CHECK(furn_task_actor(t[1].b, copy) == NULL);
    }

    if (fails) { printf("furn_test: %d failure(s)\n", fails); return 1; }
    printf("furn_test: all passed\n");
    return 0;
}
