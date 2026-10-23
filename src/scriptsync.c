/* scriptsync.c - the guest plays with the host's scripts (DESIGN.md section 3 "Custom scripts").
 *
 * Scripts are three archives that the game loads once at boot (Game_PreloadAllArchives) and keeps
 * resident: rf3.mc (15209, the script banks), its dialogue text rf3mc.<language> (15213) and em.bin
 * (15207, the Event Manager). A host with edited scripts would otherwise run different scenes, flags
 * and lines than its guests. The guest's three preload calls are redirected here: after the game
 * loaded its own copy, the guest sends its hash to the host and waits. The host reads the same file
 * through the game's own lookup (so Bundle/00_mods, loose files and the patch bundles count as they
 * do for the game) and answers "same", "same as your cached copy", or sends the file (compressed).
 * The guest puts the host's bytes into the archive entry before anything parses it; received files
 * are cached in <game>\rf4mp\guest\files, so they travel once. The dialogue text is sent in the
 * guest's language, from the host's install.
 *
 * em.bin's size is read from the file system, not the entry (CondScript_LoadSceneSpec*: +0x1D5E10,
 * +0x1D5EB0, +0x1D6450 call nsFileArchiveIndexGetFileSize), so those three calls are redirected too.
 * rf3.mc and the text carry their sizes in their headers. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "net.h"
#include "joinwin.h"
#include "scriptsync.h"
#include "xpress.h"

/* mp.c */
void mp_send(int peer, int reliable, const void *msg, int len);
int  mp_guest_link_up(void);              /* a guest connected to its host */
void mp_defer_event(const NetEvent *ev);  /* a network event for the game loop, taken out while waiting here */

/* ------------------------------------------------------------------ RF4S.exe addresses (IDB 2026-10-20) */
#define RVA_nsFileArchive_Load            0x241A50   /* (id, flags, ...) -> data; cached in the entry */
#define RVA_nsFileArchiveIndexGetFileSize 0x241E40   /* (id) -> size of the file the game would open */
#define RVA_g_currentFileArchive          0xE9E538   /* +16 TOC (UTF-16 paths, 256 B each), +24 entries (24 B: +0 data) */
#define RVA_MageEngine_OpenLocalizedResource 0x3C0EA0 /* (&handle, "rom:/...", 1) -> 0 found */
#define RVA_NX_FileSystem_GetFileSize     0x3C0AF0   /* (&size, handle) */
#define RVA_NX_FileSystem_ReadAt          0x3C0B40   /* (&got, handle, offset, dst, size) */
#define RVA_NX_FileSystem_Close           0x3C0940   /* (handle) */
#define RVA_MFFileManager_Get             0x256180   /* -> manager; vtable +0x200 = open(mgr, MFString *path, mode 0, 0) */
#define RVA_MFString_ctor                 0x247C60   /* (MFString *, const char *) */
#define RVA_MFString_dtor                 0x248070
#define RVA_MFString_c_str                0x248240
#define RVA_MageEngine_GetCurrentLocale   0x25A400   /* -> language table */
#define RVA_Locale_GetCode                0x25A920   /* (table, MFString *out) -> out: "en", "de", ... */
#define RVA_IAT_aligned_malloc            0x443648   /* the game's CRT: archive buffers are freed with it */
#define RVA_g_currentSceneContext         0xE3CB10   /* +0: the SceneState (NULL at the title: Game_OnSceneUnload_TeardownNpcAiAndSceneState +0x1F6800) */
#define RVA_g_emfContext                  0x9EC7E0   /* {+0 em.bin data, +8 u32 size}: 0 until CondScript_LoadSceneSpec* (+0x1D5E10) loads it */
/* call sites */
#define SITE_PRELOAD_TEXT   0x84FDF   /* Game_PreloadAllArchives: nsFileArchive_Load(15213) */
#define SITE_PRELOAD_MC     0x84FEB   /* ... (15209) */
#define SITE_PRELOAD_EM     0x85297   /* ... (15207) */
static const uint32_t s_sizeSites[] = { 0x1D5E2B, 0x1D5ECB, 0x1D645B };   /* nsFileArchiveIndexGetFileSize(15207) */

#define ID_EM   15207
#define ID_MC   15209
#define ID_TEXT 15213

typedef void   *(__fastcall *LoadFn)(int id, char flags, int64_t a3, int64_t a4);
typedef int64_t (__fastcall *SizeFn)(int id);
typedef int     (__fastcall *OpenFn)(int64_t *handle, const char *path, int mode);
typedef int64_t (__fastcall *GetSizeFn)(int64_t *size, int64_t handle);
typedef int64_t (__fastcall *ReadAtFn)(int64_t *got, int64_t handle, int64_t offset, void *dst, int64_t size);
typedef void    (__fastcall *CloseFn)(int64_t handle);
typedef void   *(__fastcall *PtrFn)(void);
typedef void    (__fastcall *StrCtorFn)(void *s, const char *text);
typedef void    (__fastcall *StrDtorFn)(void *s);
typedef const char *(__fastcall *StrCStrFn)(void *s);
typedef void   *(__fastcall *LocaleCodeFn)(void *table, void *out);
typedef int64_t (__fastcall *MgrOpenFn)(void *mgr, void *path, int mode, int64_t zero);
typedef void   *(__cdecl *AlignedMallocFn)(size_t size, size_t align);

static char s_dir[MAX_PATH];                 /* <game>\rf4mp\guest\files */
static struct { int id; uint32_t size; int host; uint64_t hash; } s_got[3];   /* host = the host's copy is in use; hash = FNV-64 of the copy in use */
static uint32_t s_emSize;                    /* em.bin's size when the host's copy is in */

static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    while (n--) { h ^= *p++; h *= 0x100000001B3ull; }
    return h;
}

/* ------------------------------------------------------------------ names */

/* The archive's file name for an id ("rf3.mc", "rf3mc.jpn", "em.bin"); 0 if unknown. */
static int toc_name(int id, char *out, int n)
{
    uint8_t *arc = RF4V(uint8_t *, RVA_g_currentFileArchive);
    const wchar_t *w, *slash;
    if (!arc) return 0;
    __try {
        w = (const wchar_t *)(*(uint8_t **)(arc + 16) + ((size_t)id << 8));
        slash = wcsrchr(w, L'/');
        return WideCharToMultiByte(CP_UTF8, 0, slash ? slash + 1 : w, -1, out, n, NULL, NULL) > 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static int toc_path(int id, char *out, int n)
{
    uint8_t *arc = RF4V(uint8_t *, RVA_g_currentFileArchive);
    if (!arc) return 0;
    __try {
        return WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)(*(uint8_t **)(arc + 16) + ((size_t)id << 8)), -1, out, n, NULL, NULL) > 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

static const char *const s_locs[][2] = { { "de", "deu" }, { "en", "eng" }, { "fr", "fra" }, { "ja", "jpn" },
                                         { "ko", "kor" }, { "zh-hk", "twn" }, { "zh-cn", "chn" } };

static int is_loc3(const char *ext)
{
    int i;
    for (i = 0; i < 7; i++) if (!strcmp(ext, s_locs[i][1])) return 1;
    return 0;
}

/* This PC's language as the file extension the game uses ("eng"); "eng" if unknown. */
static void my_loc3(char out[4])
{
    __declspec(align(16)) uint8_t s[64];
    void *table = ((PtrFn)RF4(RVA_MageEngine_GetCurrentLocale))();
    int i;
    strcpy(out, "eng");
    if (!table) return;
    __try {
        const char *code;
        ((LocaleCodeFn)RF4(RVA_Locale_GetCode))(table, s);
        code = ((StrCStrFn)RF4(RVA_MFString_c_str))(s);
        for (i = 0; code && i < 7; i++) if (!_stricmp(code, s_locs[i][0])) strcpy(out, s_locs[i][1]);
        ((StrDtorFn)RF4(RVA_MFString_dtor))(s);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* "rf3mc.jpn" in language loc -> "rf3mc.eng"; other names stay */
static void localize(char *name, const char *loc)
{
    char *dot = strrchr(name, '.');
    if (dot && is_loc3(dot + 1)) strcpy(dot + 1, loc);
}

/* ------------------------------------------------------------------ reading through the game */

static uint8_t *read_handle(int64_t h, uint32_t *size)
{
    int64_t sz = 0, got = 0;
    uint8_t *buf;
    ((GetSizeFn)RF4(RVA_NX_FileSystem_GetFileSize))(&sz, h);
    if (sz <= 0 || sz > (64 << 20) || !(buf = (uint8_t *)malloc((size_t)sz))) { ((CloseFn)RF4(RVA_NX_FileSystem_Close))(h); return NULL; }
    ((ReadAtFn)RF4(RVA_NX_FileSystem_ReadAt))(&got, h, 0, buf, sz);
    ((CloseFn)RF4(RVA_NX_FileSystem_Close))(h);
    if (got != sz) { free(buf); return NULL; }
    *size = (uint32_t)sz;
    return buf;
}

/* The file the game would load for archive id, in language loc (host side). For this PC's own
 * language and for files without one, the game's own lookup (MageEngine_OpenLocalizedResource); for
 * another language the bundle path it ends in, Bundle/<base>.<loc>, through the file manager's mounts. */
static uint8_t *game_read(int id, const char *loc, uint32_t *size)
{
    char path[300], name[260], mine[4], *dot;
    int64_t h = 0;
    if (!toc_path(id, path, sizeof path) || !toc_name(id, name, sizeof name)) return NULL;
    my_loc3(mine);
    dot = strrchr(name, '.');
    __try {
        if (!dot || !is_loc3(dot + 1) || !strcmp(loc, mine)) {
            if (((OpenFn)RF4(RVA_MageEngine_OpenLocalizedResource))(&h, path, 1) || !h) return NULL;
        } else {
            __declspec(align(16)) uint8_t s[64];
            void *mgr = ((PtrFn)RF4(RVA_MFFileManager_Get))();
            localize(name, loc);
            snprintf(path, sizeof path, "Bundle/%s", name);
            ((StrCtorFn)RF4(RVA_MFString_ctor))(s, path);
            h = ((MgrOpenFn)(*(void ***)mgr)[0x200 / 8])(mgr, s, 0, 0);
            ((StrDtorFn)RF4(RVA_MFString_dtor))(s);
            if (!h) return NULL;
        }
        return read_handle(h, size);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return NULL; }
}

/* ------------------------------------------------------------------ host */

/* secnet (DESIGN.md section 21): every M_FILEREQ makes the host read (and maybe pack and send) a file of
 * up to 64 MB on the game thread. An honest guest asks three times at boot and three times per join from
 * the title; a guest asking without end would stall the host's game. A budget per link: REQ_BURST
 * answers, one more every REQ_REFILL_MS; past it the answer is FILE_KEEP (the guest keeps its own copy). */
#define REQ_BURST     9
#define REQ_REFILL_MS 5000
static struct { int tokens; DWORD at; int logged; } s_reqBudget[NET_MAX_PEERS];

void scriptsync_host_peer_joined(int peer)
{
    if (peer < 0 || peer >= NET_MAX_PEERS) return;
    s_reqBudget[peer].tokens = REQ_BURST;
    s_reqBudget[peer].at = GetTickCount();
    s_reqBudget[peer].logged = 0;
}

static int request_allowed(int peer)
{
    DWORD now = GetTickCount();
    int add;
    if (peer < 0 || peer >= NET_MAX_PEERS) return 0;
    if (!s_reqBudget[peer].at) scriptsync_host_peer_joined(peer);
    add = (int)((now - s_reqBudget[peer].at) / REQ_REFILL_MS);
    if (add > 0) {
        s_reqBudget[peer].tokens = s_reqBudget[peer].tokens + add > REQ_BURST ? REQ_BURST : s_reqBudget[peer].tokens + add;
        s_reqBudget[peer].at += (DWORD)add * REQ_REFILL_MS;
    }
    if (s_reqBudget[peer].tokens > 0) { s_reqBudget[peer].tokens--; s_reqBudget[peer].logged = 0; return 1; }
    if (!s_reqBudget[peer].logged) mp_log("scripts: player %d asks for files too often; answered with \"keep yours\"", peer + 1);
    s_reqBudget[peer].logged = 1;
    return 0;
}

void scriptsync_host_request(int peer, const uint8_t *msg, int len)
{
    const MsgFileReq *q = (const MsgFileReq *)msg;
    MsgFile *r;
    uint8_t *data, *packed = NULL;
    uint32_t size = 0, psize = 0;
    char loc[4], name[260];
    int n;
    if (len < (int)sizeof *q || (q->id != ID_MC && q->id != ID_TEXT && q->id != ID_EM)) return;
    memcpy(loc, q->loc, 3); loc[3] = 0;
    if (!is_loc3(loc)) strcpy(loc, "eng");
    if (!toc_name(q->id, name, sizeof name)) strcpy(name, "?");
    localize(name, loc);
    {
        int allowed = request_allowed(peer);
        data = allowed ? game_read(q->id, loc, &size) : NULL;
        if (!data) {
            MsgFile k;
            memset(&k, 0, sizeof k);
            k.type = M_FILE; k.id = q->id; k.kind = FILE_KEEP;
            mp_send(peer, 1, &k, sizeof k);
            if (allowed) mp_log("scripts: could not read %s for player %d; it keeps its own", name, peer + 1);
            return;
        }
    }
    {
        uint64_t h = fnv64(data, size);
        int kind = h == q->hash && size == q->size ? FILE_SAME : h == q->cached ? FILE_CACHED : FILE_DATA;
        if (kind == FILE_DATA) packed = xpress_pack(data, size, &psize);
        n = (int)sizeof *r + (kind != FILE_DATA ? 0 : packed ? (int)psize : (int)size);
        r = (MsgFile *)malloc(n);
        if (!r) { free(data); free(packed); return; }
        memset(r, 0, sizeof *r);
        r->type = M_FILE; r->id = q->id; r->kind = (uint8_t)kind; r->size = size; r->hash = h;
        if (kind == FILE_DATA) {
            r->comp = packed != NULL;
            r->packed = packed ? psize : size;
            memcpy(r + 1, packed ? packed : data, r->packed);
        }
        mp_send(peer, 1, r, n);
        mp_log("scripts: %s for player %d: %s (%u bytes%s)", name, peer + 1,
               kind == FILE_SAME ? "same as theirs" : kind == FILE_CACHED ? "same as their cached copy" : "sent",
               kind == FILE_DATA ? r->packed : size, kind == FILE_DATA && packed ? ", packed" : "");
        free(r);
    }
    free(data);
    free(packed);
}

/* ------------------------------------------------------------------ guest */

static uint8_t *read_file(const char *path, uint32_t *size)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n, got = 0;
    uint8_t *buf;
    if (f == INVALID_HANDLE_VALUE) return NULL;
    n = GetFileSize(f, NULL);
    buf = n && n != INVALID_FILE_SIZE ? (uint8_t *)malloc(n) : NULL;
    if (buf && (!ReadFile(f, buf, n, &got, NULL) || got != n)) { free(buf); buf = NULL; }
    CloseHandle(f);
    if (buf) *size = n;
    return buf;
}

static void write_file(const char *path, const uint8_t *p, uint32_t n)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD put = 0;
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, p, n, &put, NULL);
    CloseHandle(f);
    if (put != n) DeleteFileA(path);
}

/* Put bytes into archive id's entry, in a buffer from the game's own allocator (sized as the
 * loader sizes it), so a later release frees it like one the game read. Returns the new buffer. */
static void *install(int id, const uint8_t *p, uint32_t n)
{
    uint8_t *arc = RF4V(uint8_t *, RVA_g_currentFileArchive), *entry;
    AlignedMallocFn am = RF4V(AlignedMallocFn, RVA_IAT_aligned_malloc);
    uint8_t *buf;
    if (!arc || !am) return NULL;
    buf = (uint8_t *)am(((size_t)(n + 15) & ~(size_t)15) + 0x1040, 0x1000);
    if (!buf) return NULL;
    memcpy(buf, p, n);
    memset(buf + n, 0, 16);
    entry = *(uint8_t **)(arc + 24) + 24 * (size_t)(id - 1);
    *(void **)entry = buf;   /* the game's copy stays allocated: nothing frees a preloaded archive */
    return buf;
}

static void note(int id, uint32_t size, int host, uint64_t hash)
{
    int i = id == ID_MC ? 0 : id == ID_TEXT ? 1 : 2;
    s_got[i].id = id; s_got[i].size = size; s_got[i].host = host; s_got[i].hash = hash;
}

/* Ask the host for archive id; the game just loaded its own copy into `mine`. */
static void *exchange(int id, void *mine)
{
    MsgFileReq q;
    NetEvent ev;
    char name[260], cache[MAX_PATH], line[200];
    uint8_t *cached = NULL;
    uint32_t size, csize = 0;
    DWORD start;
    void *result = mine;
    if (!mine || !toc_name(id, name, sizeof name)) return mine;
    size = (uint32_t)((SizeFn)RF4(RVA_nsFileArchiveIndexGetFileSize))(id);
    if (!size) return mine;
    if (!mp_guest_link_up()) {   /* the join failed: note this PC's copy, so a join from the title can ask
                                  * the host whether it plays the same one (scriptsync_rejoin_check) */
        __try { note(id, size, 0, fnv64((const uint8_t *)mine, size)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return mine;
    }
    memset(&q, 0, sizeof q);
    q.type = M_FILEREQ; q.id = (uint16_t)id; q.size = size;
    my_loc3(q.loc);
    localize(name, q.loc);
    __try { q.hash = fnv64((const uint8_t *)mine, size); } __except (EXCEPTION_EXECUTE_HANDLER) { return mine; }
    snprintf(cache, sizeof cache, "%s\\%s", s_dir, name);
    if ((cached = read_file(cache, &csize)) != NULL) q.cached = fnv64(cached, csize);
    mp_send(0, 1, &q, sizeof q);
    snprintf(line, sizeof line, "Checking the host's scripts (%s) ...", name);
    joinwin_open(line);
    start = GetTickCount();
    for (;;) {
        if (!net_poll(&ev)) {
            if (GetTickCount() - start > 180000) { mp_log("scripts: no answer for %s within 3 minutes; using this PC's copy", name); break; }
            if (GetTickCount() - start > 1500) { snprintf(line, sizeof line, "Getting the host's scripts (%s) ...", name); joinwin_set(line); }
            Sleep(5);
            continue;
        }
        if (ev.type == NET_EV_MSG && ev.peer == 0 && ev.len >= (int)sizeof(MsgFile) && ev.data[0] == M_FILE
            && ((MsgFile *)ev.data)->id == id) {
            const MsgFile *r = (const MsgFile *)ev.data;
            if (r->kind == FILE_SAME) { note(id, size, 1, q.hash); mp_log("scripts: %s is the host's", name); }
            else if (r->kind == FILE_CACHED && cached) {
                result = install(id, cached, csize);
                note(id, csize, 1, q.cached);
                mp_log("scripts: %s - the host's (cached copy, %u bytes)", name, csize);
            } else if (r->kind == FILE_DATA && r->packed <= (uint32_t)(ev.len - (int)sizeof *r) && r->size && r->size <= (64u << 20)
                       && (r->comp || r->size == r->packed)) {   /* secnet: never an empty file (em.bin's size would come from the disk, past the buffer) */   /* raw data: the hash below reads size bytes of the message */
                uint8_t *raw = r->comp ? xpress_unpack((const uint8_t *)(r + 1), r->packed, r->size) : NULL;
                const uint8_t *p = r->comp ? raw : (const uint8_t *)(r + 1);
                if (p && fnv64(p, r->size) == r->hash) {
                    CreateDirectoryA(s_dir, NULL);
                    write_file(cache, p, r->size);
                    result = install(id, p, r->size);
                    note(id, r->size, 1, r->hash);
                    mp_log("scripts: %s - the host's (%u bytes received)", name, r->size);
                } else mp_log("scripts: %s arrived damaged; using this PC's copy", name);
                free(raw);
            } else mp_log("scripts: the host kept %s to this PC's copy", name);
            if (!result) result = mine;
            if (id == ID_EM && result != mine) s_emSize = s_got[2].size;
            net_free(ev.data);
            break;
        }
        mp_defer_event(&ev);   /* everything else is the game loop's: it keeps the data */
        if (ev.type == NET_EV_DISCONNECT && ev.peer == 0) { mp_log("scripts: the host left; using this PC's %s", name); break; }
    }
    joinwin_close();
    free(cached);
    if (result == mine && !s_got[id == ID_MC ? 0 : id == ID_TEXT ? 1 : 2].host) note(id, size, 0, q.hash);
    return result;
}

static void *__fastcall load_hook(int id, char flags, int64_t a3, int64_t a4)
{
    void *mine = ((LoadFn)RF4(RVA_nsFileArchive_Load))(id, flags, a3, a4);
    return exchange(id, mine);
}

static int64_t __fastcall size_hook(int id)
{
    if (id == ID_EM && s_emSize) return s_emSize;
    return ((SizeFn)RF4(RVA_nsFileArchiveIndexGetFileSize))(id);
}

int scriptsync_install(const char *guestDir)
{
    int i, ok;
    snprintf(s_dir, sizeof s_dir, "%s\\files", guestDir);
    ok = hook_call(SITE_PRELOAD_TEXT, RVA_nsFileArchive_Load, (void *)load_hook)
       & hook_call(SITE_PRELOAD_MC, RVA_nsFileArchive_Load, (void *)load_hook)
       & hook_call(SITE_PRELOAD_EM, RVA_nsFileArchive_Load, (void *)load_hook);
    for (i = 0; i < 3; i++) ok &= hook_call(s_sizeSites[i], RVA_nsFileArchiveIndexGetFileSize, (void *)size_hook);
    if (!ok) mp_log("scripts: hooks not placed (unexpected code bytes); the guest uses its own scripts");
    return ok;
}

int scriptsync_status(char *buf, int n)
{
    static const char *const what[3] = { "rf3.mc", "text", "em.bin" };
    int i, any = 0, host = 0;
    for (i = 0; i < 3; i++) { any |= s_got[i].id != 0; host += s_got[i].host; }
    if (!any) return 0;
    if (host == 3) snprintf(buf, n, "Scripts: the host's (rf3.mc, text, em.bin)");
    else {
        int k = snprintf(buf, n, "Scripts: this PC's own");
        for (i = 0; i < 3 && k < n; i++) if (s_got[i].id && !s_got[i].host) k += snprintf(buf + k, n - k, " %s", what[i]);
    }
    return 1;
}

/* ------------------------------------------------------------------ joining from the title (mp.c)
 *
 * The scripts stay resident from boot: a guest that joins a host from the title (again, or for the first
 * time after its join at boot failed) plays with the copies it loaded then. It asks the host whether those
 * are its files: an M_FILEREQ per file with the hash noted at boot (never a hash of the resident bytes,
 * which the game may have changed) and the hash of its cached copy. The host answers as at boot. Another
 * file (CACHED or DATA) is staged; once every answer is in, mp.c swaps the staged files in
 * (scriptsync_rejoin_swap), the way the boot puts them in: into the archive entry. That is all the game
 * reads them through at the title: Game_OnSceneUnload_TeardownNpcAiAndSceneState (+0x1F6800) clears the
 * SceneState (g_currentSceneContext +0xE3CB10, which caches the rf3.mc header and holds the bank buffers)
 * and em.bin's {data, size} (g_emfContext +0x9EC7E0) when the world is left; the next world parses the
 * header again (SceneState_ParseMycfHeaderAndInstallReaders +0x23DAB0, from the entry) and loads em.bin
 * again through nsFileArchive_Load (the entry's pointer) with the size from size_hook; every dialogue line
 * is read from the text entry (Text_LoadStringFromArchive +0x232290). With either still set (not at the
 * title), nothing is swapped: the game must then be restarted to join. */
static uint8_t s_rjWait;   /* bit i: the answer for s_got[i] is awaited */
static struct { uint8_t *data; uint32_t size; uint64_t hash; } s_stage[3];   /* the host's copy, to swap in */

static int slot_of(int id) { return id == ID_MC ? 0 : id == ID_TEXT ? 1 : id == ID_EM ? 2 : -1; }
static int id_of(int i) { return i == 0 ? ID_MC : i == 1 ? ID_TEXT : ID_EM; }

void scriptsync_rejoin_discard(void)
{
    int i;
    for (i = 0; i < 3; i++) { free(s_stage[i].data); s_stage[i].data = NULL; }
    s_rjWait = 0;
}

int scriptsync_rejoin_check(void)
{
    int i, n = 0;
    scriptsync_rejoin_discard();
    for (i = 0; i < 3; i++) {
        MsgFileReq q;
        char name[260], cache[MAX_PATH];
        uint8_t *cached;
        uint32_t csize = 0;
        if (!s_got[i].id) continue;
        memset(&q, 0, sizeof q);
        q.type = M_FILEREQ; q.id = (uint16_t)s_got[i].id; q.size = s_got[i].size; q.hash = s_got[i].hash;
        my_loc3(q.loc);
        if (toc_name(s_got[i].id, name, sizeof name)) {   /* our cached copy: the host answers CACHED for it */
            localize(name, q.loc);
            snprintf(cache, sizeof cache, "%s\\%s", s_dir, name);
            if ((cached = read_file(cache, &csize)) != NULL) { q.cached = fnv64(cached, csize); free(cached); }
        }
        mp_send(0, 1, &q, sizeof q);
        s_rjWait |= (uint8_t)(1u << i);
        n++;
    }
    return n;
}

int scriptsync_rejoin_answer(const uint8_t *msg, int len, char *what, int n)
{
    const MsgFile *r = (const MsgFile *)msg;
    char name[260], cache[MAX_PATH], loc[4];
    int i;
    if (len < (int)sizeof *r) return -1;
    i = slot_of(r->id);
    if (i < 0 || !(s_rjWait & (1u << i))) return -1;
    s_rjWait &= (uint8_t)~(1u << i);
    if (r->kind == FILE_SAME || r->kind == FILE_KEEP) return 1;
    if (what) snprintf(what, n, "%s", i == 0 ? "rf3.mc" : i == 1 ? "the dialogue text" : "em.bin");
    if (!toc_name(r->id, name, sizeof name)) return 0;
    my_loc3(loc);
    localize(name, loc);
    snprintf(cache, sizeof cache, "%s\\%s", s_dir, name);
    if (r->kind == FILE_CACHED) {
        uint32_t csize = 0;
        uint8_t *c = read_file(cache, &csize);
        if (!c || fnv64(c, csize) != r->hash) { free(c); mp_log("scripts: %s - the host's is our cached copy, which changed since; not usable", name); return 0; }
        s_stage[i].data = c; s_stage[i].size = csize; s_stage[i].hash = r->hash;
        mp_log("scripts: %s - the host's is our cached copy (%u bytes); staged", name, csize);
        return 2;
    }
    if (r->kind == FILE_DATA && r->packed <= (uint32_t)(len - (int)sizeof *r) && r->size && r->size <= (64u << 20)
        && (r->comp || r->size == r->packed)) {   /* secnet: never an empty file */
        uint8_t *raw = r->comp ? xpress_unpack((const uint8_t *)(r + 1), r->packed, r->size) : NULL;
        const uint8_t *p = r->comp ? raw : (const uint8_t *)(r + 1);
        uint8_t *copy = p && fnv64(p, r->size) == r->hash ? (uint8_t *)malloc(r->size ? r->size : 1) : NULL;
        if (copy) {
            memcpy(copy, p, r->size);
            CreateDirectoryA(s_dir, NULL);
            write_file(cache, copy, r->size);
            s_stage[i].data = copy; s_stage[i].size = r->size; s_stage[i].hash = r->hash;
            mp_log("scripts: %s - the host's (%u bytes received); staged", name, r->size);
        } else mp_log("scripts: %s arrived damaged", name);
        free(raw);
        return copy ? 2 : 0;
    }
    return 0;
}

int scriptsync_rejoin_pending(void) { return s_rjWait != 0; }

int scriptsync_rejoin_staged(void)
{
    int i, n = 0;
    for (i = 0; i < 3; i++) n += s_stage[i].data != NULL;
    return n;
}

int scriptsync_rejoin_swap(char *why, int n, int dry)
{
    int i, k = 0;
    if (!scriptsync_rejoin_staged()) return 1;
    __try {
        if (RF4V(void *, RVA_g_currentSceneContext) || RF4V(void *, RVA_g_emfContext)) {
            snprintf(why, n, "the game's scripts are in use (not at the title)");
            return 0;
        }
        if (!RF4V(uint8_t *, RVA_g_currentFileArchive)) { snprintf(why, n, "the game's file archive is not loaded"); return 0; }
    } __except (EXCEPTION_EXECUTE_HANDLER) { snprintf(why, n, "the game's script state could not be read"); return 0; }
    if (dry) return 1;
    for (i = 0; i < 3; i++) {
        int id = id_of(i);
        if (!s_stage[i].data) continue;
        __try {
            if (!install(id, s_stage[i].data, s_stage[i].size)) { snprintf(why, n, "no memory for the host's scripts"); return 0; }
        } __except (EXCEPTION_EXECUTE_HANDLER) { snprintf(why, n, "the host's scripts could not be put in"); return 0; }
        note(id, s_stage[i].size, 1, s_stage[i].hash);
        if (id == ID_EM) s_emSize = s_stage[i].size;   /* size_hook: CondScript_LoadSceneSpec* read it from the file system */
        free(s_stage[i].data);
        s_stage[i].data = NULL;
        k++;
    }
    mp_log("scripts: %d of the host's files swapped in at the title", k);
    return 1;
}
