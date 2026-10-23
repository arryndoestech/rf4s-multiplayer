/* sharedfiles.c - the guest loads the host's loose override files (DESIGN.md section 3 "Shared files").
 *
 * Some tools write files that change the world into a folder under Bundle: an Archipelago seed puts
 * its shuffled monster table (rf3NpcParam.bin), patched maps (.rf4m), texts and textures into
 * Bundle\mods\archipelago, generated per seed with an unseeded RNG, so only the host has them. The
 * scripts are covered by scriptsync.c; this covers the rest. The host lists the files of its shared
 * folders ([mp] share_folders, under Bundle) on connect, before M_SAVES; the guest compares them with
 * its cache (<game>\rf4mp\guest\shared), asks for what differs, and waits for it inside the join. The
 * guest's install is never written to: the files reach the game through the Bundle/** loose-file index.
 *
 * Index: MFFileSystemExtension_Standard vslot 78 (+0x279C30) lists the mount's folder tree and fills
 * its dictionary (+0xB8: MFDictionary_InsertCopiedKeyValuePair(dict, path, bare name), a later equal
 * key replaces an earlier one); the lookup (vslot 63, +0x2798A0) finds a requested file by its path or
 * its bare name and opens the stored path. After the game's own build, the guest puts the host's files
 * in with their cache paths, so they replace Bundle/** files and the .mbundles of the same name (only
 * bundlePatch1/2 mount ahead of Bundle/**, and those hold rf3.mc and Chinese textures). The build runs
 * from MFFileSystemExtension_Windows vslot 78 (+0x26E990, call at +0x26E999) and the Standard vtable
 * slot (+0x453C10); it runs lazily on the first lookup, after the join, and again when the resource
 * scale changes. A guest that did not join, the host and solo play keep the game's index as it is. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "xpress.h"
#include "sharedfiles.h"

void mp_send(int peer, int reliable, const void *msg, int len);   /* mp.c */

/* ------------------------------------------------------------------ RF4S.exe addresses (IDB 2026-10-21) */
#define RVA_FSStandard_BuildIndex      0x279C30   /* MFFileSystemExtension_Standard vslot 78 (this) */
#define SITE_FSWindows_BuildIndex      0x26E999   /* E8 in MFFileSystemExtension_Windows vslot 78 */
#define RVA_FSStandard_vtbl_slot78     0x453C10   /* ??_7MFFileSystemExtension_Standard@@6B@ (+0x4539A0) + 78*8 */
#define RVA_MFDictionary_InsertCopied  0x2554B0   /* (dict, MFString *value, MFString *key) */
#define FS_ROOT_PATH                   0x78       /* MFString: "<bundle dir>/**" for Bundle/** */
#define FS_INDEX_DICT                  0xB8
#define RVA_MFString_ctor              0x247C60
#define RVA_MFString_dtor              0x248070
#define RVA_MFString_c_str             0x248240

#define SHARE_MAX   1024
#define SHARE_FILE_MAX (60 << 20)

typedef void (__fastcall *BuildFn)(void *fs);
typedef void (__fastcall *InsertFn)(void *dict, void *value, void *key);
typedef void (__fastcall *StrCtorFn)(void *s, const char *text);
typedef void (__fastcall *StrDtorFn)(void *s);
typedef const char *(__fastcall *StrCStrFn)(void *s);

static char s_game[MAX_PATH];                 /* the game folder */
static char s_folders[512];                   /* host: shared folders under Bundle */
static char s_cache[MAX_PATH];                /* guest: <game>\rf4mp\guest\shared */

/* the host's list (host: as last sent; guest: as received), with where each file is on this PC */
static ShareEntry s_ent[SHARE_MAX];
static char      *s_path[SHARE_MAX];
static uint8_t    s_have[SHARE_MAX];          /* guest: the cached copy is the host's */
/* host: requested files, sent one per frame (a first-time guest of an Archipelago seed asks for tens of
 * megabytes; read and packed in one go the host's game stood still for seconds) */
#define SENDQ_MAX 1024
static struct { uint8_t peer; uint16_t index; } s_sendQ[SENDQ_MAX];
static int s_sendHead, s_sendN;
/* host: the list each guest was sent (its indexes name these files): another guest's connect rebuilds
 * s_ent / s_path, and a queued index of the first guest then named another file there (refused by
 * its hash check: the guest played with its own copy of that file) */
#define SHARE_PEERS 4
static char *s_peerPath[SHARE_PEERS][SHARE_MAX];
static int   s_peerN[SHARE_PEERS];
/* secnet: the files of its list a guest asked for (each is sent once per list: an M_SHAREREQ naming
 * them again, or naming one many times, cannot make the host read and send them again and again) */
static uint8_t s_peerAsked[SHARE_PEERS][SHARE_MAX];
#define SEND_BACKLOG (16u << 20)   /* host: the next file waits while this much is queued for that guest */
static uint64_t (*s_backlog)(int peer);   /* mp.c: bytes queued for a peer (net_stats); NULL = no pacing */
void sharedfiles_set_backlog(uint64_t (*fn)(int peer)) { s_backlog = fn; }
/* host: file hashes by path, size and last write (each connect lists every file; unchanged ones are
 * not read again) */
static struct { char *path; uint32_t size; uint64_t mtime, hash; } s_hcache[SHARE_MAX];
static int s_hcacheN;
static uint8_t    s_asked[SHARE_MAX];         /* guest: requested, not here yet */
static int        s_n, s_pending, s_listed, s_active;

static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    while (n--) { h ^= *p++; h *= 0x100000001B3ull; }
    return h;
}

/* secnet (DESIGN.md section 21): a name from the host's M_SHARELIST becomes <cache>\<name> on this PC.
 * Allowed: letters, digits, bytes from 0x80 (ANSI names) and plain punctuation; never a separator,
 * a drive or stream ':', a wildcard, a quote, a control character, a name starting with '.' (the
 * host's walk skips those too, and "." / ".." are folders) or ending in '.' or ' ' (Windows drops
 * those, so the file would get another name), nor a device name (CON, NUL, COM1.txt, ...). */
#define SHARE_TOTAL_MAX (2048ull << 20)   /* bytes of the host's list a guest downloads and uses at most */
static int safe_share_name(const char *name)
{
    static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$" };
    const unsigned char *c;
    char base[16];
    size_t n = strlen(name), b, i;
    if (!n || n >= SHARE_NAME || name[0] == '.' || name[n - 1] == '.' || name[n - 1] == ' ') return 0;
    for (c = (const unsigned char *)name; *c; c++)
        if (!(*c >= 0x80 || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9')
              || strchr(" _-.()[]{}+,~!#$%&'@^=;`", *c)))
            return 0;
    for (b = 0; name[b] && name[b] != '.' && b < sizeof base - 1; b++) base[b] = name[b];
    while (b > 0 && base[b - 1] == ' ') b--;   /* "NUL .txt" is NUL too */
    base[b] = 0;
    for (i = 0; i < sizeof dev / sizeof dev[0]; i++) if (!_stricmp(base, dev[i])) return 0;
    if (b == 4 && (!_strnicmp(base, "COM", 3) || !_strnicmp(base, "LPT", 3))
        && ((base[3] >= '0' && base[3] <= '9') || (unsigned char)base[3] >= 0x80)) return 0;   /* COM1, LPT9, COM + a superscript digit */
    return 1;
}

static uint8_t *read_all(const char *path, uint32_t *size)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n, got = 0;
    uint8_t *buf;
    if (f == INVALID_HANDLE_VALUE) return NULL;
    n = GetFileSize(f, NULL);
    buf = n != INVALID_FILE_SIZE && n <= SHARE_FILE_MAX ? (uint8_t *)malloc(n ? n : 1) : NULL;
    if (buf && n && (!ReadFile(f, buf, n, &got, NULL) || got != n)) { free(buf); buf = NULL; }
    CloseHandle(f);
    if (buf) *size = n;
    return buf;
}

static int write_all(const char *path, const uint8_t *p, uint32_t n)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD put = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    WriteFile(f, p, n, &put, NULL);
    CloseHandle(f);
    if (put != n) { DeleteFileA(path); return 0; }
    return 1;
}

static void clear_list(void)
{
    int i;
    for (i = 0; i < s_n; i++) { free(s_path[i]); s_path[i] = NULL; }
    s_n = s_pending = 0;
    memset(s_have, 0, sizeof s_have);
    memset(s_asked, 0, sizeof s_asked);
}

static char s_sub[16] = "guest";            /* guest: <game>\rf4mp\<s_sub> (mp.c guest_slot) */
void sharedfiles_set_guest_subdir(const char *sub) { if (sub && sub[0]) snprintf(s_sub, sizeof s_sub, "%s", sub); }

void sharedfiles_init(const char *gameDir, const char *folders, int guest)
{
    snprintf(s_game, sizeof s_game, "%s", gameDir);
    snprintf(s_folders, sizeof s_folders, "%s", folders ? folders : "");
    if (guest) snprintf(s_cache, sizeof s_cache, "%s\\rf4mp\\%s\\shared", gameDir, s_sub);
}

/* ------------------------------------------------------------------ host */

static int listed(const char *name)
{
    int i;
    for (i = 0; i < s_n; i++) if (!strcmp(s_ent[i].name, name)) return 1;   /* names are case-sensitive in the index */
    return 0;
}

/* every file under dir (pre-order), first of a bare name wins */
static void walk(const char *dir)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.') continue;   /* the game's lister drops these too */
        /* the Archipelago session file (and the client's temporary copy of it) goes by its own message
         * (apsession.c): listed here, every new revision made a guest's join from the title a restart */
        if (!_strnicmp(fd.cFileName, "ap_session.json", 15)) continue;
        snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { walk(path); continue; }
        if (s_n >= SHARE_MAX || strlen(fd.cFileName) >= SHARE_NAME || listed(fd.cFileName)) continue;
        {
            uint64_t mt = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;
            uint32_t size = 0;
            uint64_t hash = 0;
            int c, hit = 0;
            for (c = 0; c < s_hcacheN; c++)
                if (!_stricmp(s_hcache[c].path, path) && s_hcache[c].size == fd.nFileSizeLow && s_hcache[c].mtime == mt) {
                    size = s_hcache[c].size; hash = s_hcache[c].hash; hit = 1; break;
                }
            if (!hit) {
                uint8_t *data = read_all(path, &size);
                if (!data) { mp_log("shared files: cannot read %s", path); continue; }
                hash = fnv64(data, size);
                free(data);
                for (c = 0; c < s_hcacheN && _stricmp(s_hcache[c].path, path); c++) {}
                if (c == s_hcacheN && s_hcacheN < SHARE_MAX) s_hcache[s_hcacheN++].path = _strdup(path);
                if (c < s_hcacheN) { s_hcache[c].size = size; s_hcache[c].mtime = mt; s_hcache[c].hash = hash; }
            }
            memset(&s_ent[s_n], 0, sizeof s_ent[s_n]);
            strcpy(s_ent[s_n].name, fd.cFileName);
            s_ent[s_n].size = size;
            s_ent[s_n].hash = hash;
            s_path[s_n] = _strdup(path);
            s_n++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

void sharedfiles_host_list(int peer)
{
    char folders[512], *tok, *ctx = NULL, dir[MAX_PATH];
    MsgShareList *m;
    uint32_t total = 0;
    int i, len;
    clear_list();
    snprintf(folders, sizeof folders, "%s", s_folders);
    for (tok = strtok_s(folders, ";", &ctx); tok; tok = strtok_s(NULL, ";", &ctx)) {
        while (*tok == ' ' || *tok == '\\' || *tok == '/') tok++;
        if (!*tok) continue;
        snprintf(dir, sizeof dir, "%s\\Bundle\\%s", s_game, tok);
        walk(dir);
    }
    len = (int)sizeof *m + s_n * (int)sizeof(ShareEntry);
    if (!(m = (MsgShareList *)malloc(len))) return;
    m->type = M_SHARELIST;
    m->count = (uint16_t)s_n;
    memcpy(m + 1, s_ent, s_n * sizeof(ShareEntry));
    if (peer >= 0 && peer < SHARE_PEERS) {   /* what this guest's indexes mean */
        for (i = 0; i < s_peerN[peer]; i++) { free(s_peerPath[peer][i]); s_peerPath[peer][i] = NULL; }
        for (i = 0; i < s_n; i++) s_peerPath[peer][i] = s_path[i] ? _strdup(s_path[i]) : NULL;
        s_peerN[peer] = s_n;
        memset(s_peerAsked[peer], 0, sizeof s_peerAsked[peer]);
    }
    mp_send(peer, 1, m, len);
    free(m);
    for (i = 0; i < s_n; i++) total += s_ent[i].size;
    if (s_n) mp_log("shared files: %d file%s (%u bytes) listed for player %d", s_n, s_n > 1 ? "s" : "", total, peer + 1);
}

void sharedfiles_host_request(int peer, const uint8_t *msg, int len)
{
    const MsgShareReq *q = (const MsgShareReq *)msg;
    const uint16_t *idx = (const uint16_t *)(q + 1);
    int i, dups = 0;
    if (len < (int)sizeof *q || len < (int)sizeof *q + 2 * q->count) return;
    for (i = 0; i < q->count; i++) {
        if (peer >= 0 && peer < SHARE_PEERS && idx[i] < SHARE_MAX) {   /* secnet: once per list */
            if (s_peerAsked[peer][idx[i]]) { dups++; continue; }
            s_peerAsked[peer][idx[i]] = 1;
        }
        if (s_sendN >= SENDQ_MAX) {   /* no room: tell it now, so it does not wait out the join for these */
            MsgShareFile g;
            memset(&g, 0, sizeof g);
            g.type = M_SHAREFILE; g.index = idx[i]; g.comp = SHARE_GONE;
            mp_send(peer, 1, &g, sizeof g);
            continue;
        }
        s_sendQ[(s_sendHead + s_sendN) % SENDQ_MAX].peer = (uint8_t)peer;
        s_sendQ[(s_sendHead + s_sendN) % SENDQ_MAX].index = idx[i];
        s_sendN++;
    }
    if (dups) mp_log("shared files: player %d asked again for %d file(s) of its list; not sent twice", peer + 1, dups);
}

void sharedfiles_peer_left(int peer)
{
    int i, j = 0;
    for (i = 0; i < s_sendN; i++) {
        int k = (s_sendHead + i) % SENDQ_MAX;
        if (s_sendQ[k].peer != peer) s_sendQ[(s_sendHead + j++) % SENDQ_MAX] = s_sendQ[k];
    }
    if (j != s_sendN) mp_log("shared files: %d queued file(s) for player %d dropped (it left)", s_sendN - j, peer + 1);
    s_sendN = j;
    if (peer >= 0 && peer < SHARE_PEERS) {
        for (i = 0; i < s_peerN[peer]; i++) { free(s_peerPath[peer][i]); s_peerPath[peer][i] = NULL; }
        s_peerN[peer] = 0;
        memset(s_peerAsked[peer], 0, sizeof s_peerAsked[peer]);
    }
}

void sharedfiles_session_end(void) { s_sendN = 0; }

/* the answer for one requested file; every request gets one (SHARE_GONE when it cannot be sent), so
 * the guest never waits for a file that will not come */
static void send_one(int peer, int k)
{
    {
        uint32_t size = 0, psize = 0;
        uint8_t *data, *packed;
        MsgShareFile *r;
        int n;
        const char *path = peer >= 0 && peer < SHARE_PEERS && k < s_peerN[peer] ? s_peerPath[peer][k] : NULL, *name;
        if (!path || !(data = read_all(path, &size))) {
            MsgShareFile g;
            memset(&g, 0, sizeof g);
            g.type = M_SHAREFILE; g.index = (uint16_t)k; g.comp = SHARE_GONE;
            mp_send(peer, 1, &g, sizeof g);
            mp_log("shared files: player %d asked for file %d, which is not readable; told it", peer + 1, k);
            return;
        }
        name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
        packed = xpress_pack(data, size, &psize);
        n = (int)sizeof *r + (int)(packed ? psize : size);
        if ((r = (MsgShareFile *)malloc(n)) != NULL) {
            memset(r, 0, sizeof *r);
            r->type = M_SHAREFILE; r->index = (uint16_t)k; r->comp = packed != NULL;
            r->size = size; r->packed = packed ? psize : size; r->hash = fnv64(data, size);
            memcpy(r + 1, packed ? packed : data, r->packed);
            mp_send(peer, 1, r, n);
            mp_log("shared files: %s sent to player %d (%u bytes%s)", name, peer + 1, r->packed, packed ? ", packed" : "");
            free(r);
        }
        free(packed);
        free(data);
    }
}

void sharedfiles_host_tick(void)
{
    if (!s_sendN) return;
    /* secnet: one file per frame, but not faster than the link takes them (up to 60 MB each were queued
     * in memory every frame while the network sent the first) */
    if (s_backlog && s_backlog(s_sendQ[s_sendHead].peer) > SEND_BACKLOG) return;
    send_one(s_sendQ[s_sendHead].peer, s_sendQ[s_sendHead].index);
    s_sendHead = (s_sendHead + 1) % SENDQ_MAX;
    s_sendN--;
}

/* ------------------------------------------------------------------ guest */

/* cached files the host does not list any more */
static void prune_cache(void)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s\\*", s_cache);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY || listed(fd.cFileName)) continue;
        snprintf(path, sizeof path, "%s\\%s", s_cache, fd.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

void sharedfiles_guest_list(const uint8_t *msg, int len)
{
    const MsgShareList *m = (const MsgShareList *)msg;
    const ShareEntry *e = (const ShareEntry *)(m + 1);
    MsgShareReq *q;
    uint16_t *idx;
    char base[MAX_PATH];
    int i, cached = 0;
    uint64_t total = 0;
    if (!s_cache[0] || len < (int)sizeof *m || m->count > SHARE_MAX || len < (int)sizeof *m + m->count * (int)sizeof *e) return;
    clear_list();
    s_listed = 1;
    snprintf(base, sizeof base, "%s\\rf4mp", s_game);  CreateDirectoryA(base, NULL);
    snprintf(base, sizeof base, "%s\\rf4mp\\%s", s_game, s_sub);  CreateDirectoryA(base, NULL);
    CreateDirectoryA(s_cache, NULL);
    if (!(q = (MsgShareReq *)malloc(sizeof *q + 2 * (size_t)m->count))) return;
    idx = (uint16_t *)(q + 1);
    q->type = M_SHAREREQ;
    q->count = 0;
    for (i = 0; i < m->count; i++) {
        char path[MAX_PATH];
        uint32_t size = 0;
        uint8_t *data;
        s_ent[i] = e[i];
        s_ent[i].name[SHARE_NAME - 1] = 0;
        if (!safe_share_name(s_ent[i].name)) {   /* a bare name, nothing else (secnet) */
            mp_log("shared files: the host lists a file name this PC does not write (%.63s); skipped", s_ent[i].name);
            continue;
        }
        if (total + s_ent[i].size > SHARE_TOTAL_MAX) {   /* secnet: a host cannot fill this PC's disk */
            mp_log("shared files: the host lists more than %u MB; %.63s and the rest are not downloaded", (unsigned)(SHARE_TOTAL_MAX >> 20), s_ent[i].name);
            continue;
        }
        total += s_ent[i].size;
        snprintf(path, sizeof path, "%s\\%s", s_cache, s_ent[i].name);
        s_path[i] = _strdup(path);
        if ((data = read_all(path, &size)) != NULL) {
            s_have[i] = size == s_ent[i].size && fnv64(data, size) == s_ent[i].hash;
            free(data);
        }
        if (s_have[i]) cached++;
        else { s_asked[i] = 1; idx[q->count++] = (uint16_t)i; }
    }
    s_n = m->count;
    s_pending = q->count;
    prune_cache();
    if (q->count) mp_send(0, 1, q, (int)(sizeof *q + 2 * (size_t)q->count));
    free(q);
    if (s_n) mp_log("shared files: the host has %d; %d cached, %d to download", s_n, cached, s_pending);
}

void sharedfiles_guest_file(const uint8_t *msg, int len)
{
    const MsgShareFile *r = (const MsgShareFile *)msg;
    uint8_t *raw = NULL;
    const uint8_t *p;
    uint32_t avail;
    int k;
    if (len < (int)sizeof *r || (k = r->index) >= s_n || !s_asked[k]) return;
    s_asked[k] = 0;   /* answered, whatever it holds: the join stops waiting for it */
    s_pending--;
    avail = (uint32_t)len - (uint32_t)sizeof *r;
    if (r->comp == SHARE_GONE) { mp_log("shared files: the host could not send %s; this PC uses its own", s_ent[k].name); return; }
    if (r->packed > avail || r->size > SHARE_FILE_MAX || (r->comp != 1 && r->size != r->packed)) {
        mp_log("shared files: %s arrived malformed; this PC uses its own", s_ent[k].name);
        return;
    }
    p = r->comp ? (raw = xpress_unpack((const uint8_t *)(r + 1), r->packed, r->size)) : (const uint8_t *)(r + 1);
    /* the file this PC was listed, not just any intact file: another guest's connect rebuilds the host's
     * list, so an index queued earlier can name another file there */
    if (p && r->size == s_ent[k].size && r->hash == s_ent[k].hash && fnv64(p, r->size) == r->hash
        && s_path[k] && write_all(s_path[k], p, r->size)) {
        s_have[k] = 1;
        s_ent[k].size = r->size; s_ent[k].hash = r->hash;
    } else mp_log("shared files: %s arrived damaged; this PC uses its own", s_ent[k].name);
    free(raw);
}

int sharedfiles_guest_pending(void) { return s_pending; }

void sharedfiles_guest_abort(void) { clear_list(); s_listed = 0; }

/* the host's files go into the Bundle/** index, over the game's own entries */
static void inject(uint8_t *fs)
{
    __declspec(align(16)) uint8_t val[64], key[64];
    const char *root;
    char path[MAX_PATH], *c;
    size_t rl;
    int i, n = 0;
    if (!s_listed || !s_n) return;
    __try {
        root = ((StrCStrFn)RF4(RVA_MFString_c_str))(fs + FS_ROOT_PATH);
        if (!root || (rl = strlen(root)) < 2 || strcmp(root + rl - 2, "**")) return;   /* not the Bundle/** mount */
        for (i = 0; i < s_n; i++) {
            if (!s_have[i] || !s_path[i]) continue;
            snprintf(path, sizeof path, "%s", s_path[i]);
            for (c = path; *c; c++) if (*c == '\\') *c = '/';   /* the index's own separator */
            ((StrCtorFn)RF4(RVA_MFString_ctor))(val, path);
            ((StrCtorFn)RF4(RVA_MFString_ctor))(key, s_ent[i].name);
            ((InsertFn)RF4(RVA_MFDictionary_InsertCopied))(fs + FS_INDEX_DICT, val, key);
            ((StrDtorFn)RF4(RVA_MFString_dtor))(key);
            ((StrDtorFn)RF4(RVA_MFString_dtor))(val);
            n++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { mp_log("shared files: index update failed"); return; }
    s_active = n;
    mp_log("shared files: %d of the host's files are in the game's file index (%s)", n, root);
}

static void __fastcall build_hook(void *fs)
{
    ((BuildFn)RF4(RVA_FSStandard_BuildIndex))(fs);
    inject((uint8_t *)fs);
}

int sharedfiles_install(void)
{
    uint64_t expect = (uint64_t)(g_base + RVA_FSStandard_BuildIndex), with = (uint64_t)build_hook;
    int ok = hook_call(SITE_FSWindows_BuildIndex, RVA_FSStandard_BuildIndex, (void *)build_hook);
    ok += patch_bytes(RVA_FSStandard_vtbl_slot78, (const uint8_t *)&expect, (const uint8_t *)&with, 8, "loose-file index build");
    if (ok != 2) mp_log("shared files: index hooks %d/2; the host's files may not be used", ok);
    return ok == 2;
}

int sharedfiles_status(char *buf, int n)
{
    if (!s_listed || !s_n) return 0;
    /* what is in the game's index, not what was downloaded: an index built before the join uses none */
    if (s_active == s_n) snprintf(buf, n, "Files: the host's %d shared file%s", s_n, s_n > 1 ? "s" : "");
    else snprintf(buf, n, "Files: %d of the host's %d shared files in use (the rest are this PC's)", s_active, s_n);
    return 1;
}

/* Joining again from the title: the file index was built once with the list of the first join (and
 * resident files were read from it), so a host that shares other files can only be joined after a
 * restart. Nothing is requested or written here. */
int sharedfiles_guest_same_list(const uint8_t *msg, int len)
{
    const MsgShareList *m = (const MsgShareList *)msg;
    const ShareEntry *e = (const ShareEntry *)(m + 1);
    int i;
    if (len < (int)sizeof *m || m->count > SHARE_MAX || len < (int)sizeof *m + m->count * (int)sizeof *e) return 0;
    if (m->count != (s_listed ? s_n : 0)) return 0;
    for (i = 0; i < m->count; i++)
        if (strncmp(e[i].name, s_ent[i].name, SHARE_NAME - 1) || e[i].size != s_ent[i].size || e[i].hash != s_ent[i].hash) return 0;
    return 1;
}

/* Joining from the title after the boot join failed (mp.c): the game's index was built from this PC's
 * own Bundle, with none of the host's files in it. That is the host's world only when the host shares
 * nothing, or when each file it lists is in this PC's own shared folders ([mp] share_folders, walked as
 * the host walks its own) with the same size and hash. Files of this PC's that the host does not list
 * stay in its index, as after a boot join (the known gap in DESIGN.md section 3). Nothing is written. */
int sharedfiles_guest_own_match(const uint8_t *msg, int len)
{
    const MsgShareList *m = (const MsgShareList *)msg;
    const ShareEntry *e = (const ShareEntry *)(m + 1);
    char folders[512], *tok, *ctx = NULL, dir[MAX_PATH];
    int i, j, ok = 1;
    if (len < (int)sizeof *m || m->count > SHARE_MAX || len < (int)sizeof *m + m->count * (int)sizeof *e) return 0;
    if (!m->count) return 1;
    if (s_listed) return 0;                      /* the boot join's list is in the index: sharedfiles_guest_same_list */
    clear_list();
    snprintf(folders, sizeof folders, "%s", s_folders);
    for (tok = strtok_s(folders, ";", &ctx); tok; tok = strtok_s(NULL, ";", &ctx)) {
        while (*tok == ' ' || *tok == '\\' || *tok == '/') tok++;
        if (!*tok) continue;
        snprintf(dir, sizeof dir, "%s\\Bundle\\%s", s_game, tok);
        walk(dir);
    }
    for (i = 0; i < m->count && ok; i++) {
        for (j = 0; j < s_n; j++)
            if (!strncmp(e[i].name, s_ent[j].name, SHARE_NAME - 1)) break;
        ok = j < s_n && e[i].size == s_ent[j].size && e[i].hash == s_ent[j].hash;
        if (!ok) mp_log("shared files: the host's %.63s is %s on this PC", e[i].name, j < s_n ? "another file" : "not");
    }
    if (ok) mp_log("shared files: the host's %d file%s are this PC's own", m->count, m->count > 1 ? "s" : "");
    clear_list();
    return ok;
}
