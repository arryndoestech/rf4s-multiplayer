/* The host's save folder as one message, and slot-file stamps (savepack.h). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "savepack.h"

static int is_save_file(const char *name)
{
    size_t n = strlen(name);
    return !_strnicmp(name, "rf4_", 4) && n > 8 && !_stricmp(name + n - 4, ".sav");
}

/* secnet (DESIGN.md section 21): a name from the network names a file in the guest's save folder only:
 * rf4_*.sav (is_save_file) made of letters, digits, the punctuation a Windows copy adds (" - Copy (2)")
 * and bytes from 0x80 (ANSI names). No separator, drive or stream ':', wildcard, quote or control
 * character; "rf4_" in front rules out device names such as CON or NUL. */
static int safe_save_name(const char *name)
{
    const unsigned char *c;
    if (!is_save_file(name)) return 0;
    for (c = (const unsigned char *)name; *c; c++)
        if (!(*c >= 0x80 || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')
              || strchr(" _-.()[]{}+,~!#$%&'@^=;`", *c)))
            return 0;
    return 1;
}

static uint64_t ft64(FILETIME ft) { return (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime; }

uint8_t *savepack_build(const char *folder, uint8_t type, int *outLen, savepack_log_fn log)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    uint32_t count = 0, total = 5, off, listed;
    uint8_t *buf;
    snprintf(pattern, sizeof pattern, "%s\\rf4_*.sav", folder);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) { if (log) log("no saves in %s", folder); return NULL; }
    do {
        if (is_save_file(fd.cFileName) && strlen(fd.cFileName) < SAVEPACK_NAME) { count++; total += SAVEPACK_ENTRY + fd.nFileSizeLow; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (total > SAVEPACK_MAX || !(buf = (uint8_t *)malloc(total))) return NULL;
    buf[0] = type;
    off = 5 + count * SAVEPACK_ENTRY;
    listed = count;
    count = 0;
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) { free(buf); return NULL; }
    do {
        FILE *f;
        uint8_t *ent;
        uint32_t got;
        uint64_t mt = ft64(fd.ftLastWriteTime);
        /* the folder can change between the two passes (a save being written): no more entries than
         * the first pass made room for */
        if (count >= listed || !is_save_file(fd.cFileName) || strlen(fd.cFileName) >= SAVEPACK_NAME || off + fd.nFileSizeLow > total) continue;
        snprintf(path, sizeof path, "%s\\%s", folder, fd.cFileName);
        if (!(f = fopen(path, "rb"))) continue;
        ent = buf + 5 + count * SAVEPACK_ENTRY;
        memset(ent, 0, SAVEPACK_NAME);
        strcpy((char *)ent, fd.cFileName);
        got = (uint32_t)fread(buf + off, 1, fd.nFileSizeLow, f);
        fclose(f);
        memcpy(ent + SAVEPACK_NAME, &got, 4);
        memcpy(ent + SAVEPACK_NAME + 4, &mt, 8);
        off += got;
        count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (count < listed) {   /* a file went missing: the data must follow the entries directly */
        memmove(buf + 5 + count * SAVEPACK_ENTRY, buf + 5 + listed * SAVEPACK_ENTRY, off - (5 + listed * SAVEPACK_ENTRY));
        off -= (listed - count) * SAVEPACK_ENTRY;
    }
    memcpy(buf + 1, &count, 4);
    *outLen = (int)off;
    if (log) log("save folder packed: %u files, %u bytes", count, off);
    return buf;
}

static void delete_old_saves(const char *folder)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s\\rf4_*.sav", folder);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        snprintf(path, sizeof path, "%s\\%s", folder, fd.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

int savepack_write(const char *folder, const uint8_t *buf, int len, savepack_log_fn log)
{
    uint32_t count, i, off;
    char path[MAX_PATH];
    if (len < 5 || len > SAVEPACK_MAX) return -1;   /* secnet: savepack_build never makes a bigger one */
    memcpy(&count, buf + 1, 4);
    off = 5 + count * SAVEPACK_ENTRY;
    if (count > 200 || off > (uint32_t)len) return -1;
    for (i = 0; i < count; i++) {   /* validate everything before deleting anything */
        const uint8_t *ent = buf + 5 + i * SAVEPACK_ENTRY;
        char name[SAVEPACK_NAME];
        uint32_t size;
        memcpy(name, ent, SAVEPACK_NAME); name[SAVEPACK_NAME - 1] = 0;
        memcpy(&size, ent + SAVEPACK_NAME, 4);
        if (size > (uint32_t)len || off + size > (uint32_t)len || !safe_save_name(name)) {
            if (log) log("the host's save folder holds a bad entry (%.47s, %u bytes); not written", name, size);
            return -1;
        }
        off += size;
    }
    delete_old_saves(folder);
    off = 5 + count * SAVEPACK_ENTRY;
    for (i = 0; i < count; i++) {
        const uint8_t *ent = buf + 5 + i * SAVEPACK_ENTRY;
        char name[SAVEPACK_NAME];
        uint32_t size;
        uint64_t mt;
        HANDLE f;
        DWORD wrote = 0;
        memcpy(name, ent, SAVEPACK_NAME); name[SAVEPACK_NAME - 1] = 0;
        memcpy(&size, ent + SAVEPACK_NAME, 4);
        memcpy(&mt, ent + SAVEPACK_NAME + 4, 8);
        snprintf(path, sizeof path, "%s\\%s", folder, name);
        f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f == INVALID_HANDLE_VALUE) { if (log) log("could not write %s", path); return -1; }
        WriteFile(f, buf + off, size, &wrote, NULL);
        if (mt) {
            FILETIME ft;
            ft.dwLowDateTime = (DWORD)mt; ft.dwHighDateTime = (DWORD)(mt >> 32);
            SetFileTime(f, NULL, NULL, &ft);
        }
        CloseHandle(f);
        off += size;
    }
    if (log) log("host save folder written: %u files", count);
    return (int)count;
}

int savepack_stamp(const char *folder, int fileNo, uint32_t *size, uint64_t *mtime)
{
    char path[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a;
    *size = 0; *mtime = 0;
    if (fileNo < 1 || fileNo > 40) return 0;
    snprintf(path, sizeof path, "%s\\rf4_s%02d.sav", folder, fileNo);
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &a)) return 0;
    *size = a.nFileSizeLow;
    *mtime = ft64(a.ftLastWriteTime);
    return 1;
}
