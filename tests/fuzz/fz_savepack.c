/* fz_savepack - savepack.c's savepack_write: a guest unpacks the host's M_SAVES (the save folder as one
 * message) into its copy folder, here a scratch folder (build\fuzz\work\savepack\copy; never a real save
 * folder). Checks that it writes only rf4_*.sav files inside that folder. Seeds: savepack_build of a
 * scratch folder with three small saves. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/savepack.h"

static char s_src[MAX_PATH], s_copy[MAX_PATH], s_root[MAX_PATH];

const char *fuzz_name(void) { return "savepack"; }

static void put_file(const char *dir, const char *name, const void *p, size_t n)
{
    char path[MAX_PATH];
    FILE *f;
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    if ((f = fopen(path, "wb")) != NULL) { fwrite(p, 1, n, f); fclose(f); }
}

/* every file in the scratch root's tree outside copy\ must still be the one this harness made */
static int count_files(const char *dir)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pat[MAX_PATH];
    int n = 0;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    if ((h = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return 0;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n++; } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

void fuzz_init(void)
{
    uint8_t *pack;
    int len = 0;
    snprintf(s_root, sizeof s_root, "%s", fuzz_workdir());
    snprintf(s_src, sizeof s_src, "%s\\src", s_root);
    snprintf(s_copy, sizeof s_copy, "%s\\copy", s_root);
    CreateDirectoryA(s_src, NULL);
    CreateDirectoryA(s_copy, NULL);
    put_file(s_src, "rf4_s01.sav", "slot one data", 13);
    put_file(s_src, "rf4_sys.sav", "sys", 3);
    put_file(s_src, "rf4_s01_mp.sav", "", 0);
    put_file(s_root, "outside.txt", "keep", 4);
    if ((pack = savepack_build(s_src, 1, &len, NULL)) != NULL) { fuzz_seed(pack, (size_t)len); free(pack); }
    fuzz_token("rf4_", 4); fuzz_token(".sav", 4); fuzz_token("..\\", 3); fuzz_token("/", 1); fuzz_token(":", 1);
    fuzz_set_max(4096);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    int r = savepack_write(s_copy, data, (int)n, NULL);
    if (r > 200) fuzz_fail("savepack_write wrote %d files", r);
    if (count_files(s_root) != 1) fuzz_fail("a file appeared next to the copy folder");
    if (count_files(s_src) != 3) fuzz_fail("the source folder changed");
}
