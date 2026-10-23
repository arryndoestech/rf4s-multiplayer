/* apsession.c - an Archipelago seed's in-memory patches for the guests (DESIGN.md section 3,
 * "Archipelago session").
 *
 * The Archipelago client (rune4 apworld) runs on the host only. Besides its files (Bundle\mods\
 * archipelago, sent by sharedfiles.c) it patches the host's RF4S.exe in memory: shop order flags, EXP
 * and friendship multipliers, the free doctor, the shuffled chest table (+0x9EFA60), the item patches
 * it switches on mid-game, and eight code caves (generate_inject: mov reg, imm64; call reg; nops). It
 * writes all of that into Bundle\mods\archipelago\ap_session.json (format 1, apsession_logic.h), whole
 * and by an atomic rename, with a revision that grows on every rewrite.
 *
 * Host: reads the file when the session starts and polls its last-write time every 2 s (one
 * GetFileAttributesEx; read and parsed only when it changed, a failed open is retried at the next
 * poll), and sends it (M_APSESSION, XPRESS-packed when smaller) to every guest: on its connect, right
 * after M_SHARELIST and before M_SAVES, so a guest joining at boot has it before the game mounts its
 * patch bundles, and again whenever the revision changes. A file that is gone for three polls ends the
 * session (an empty M_APSESSION). The host never applies it: the client already did.
 *
 * Guest: parses it (a broken file is refused whole) and, once its join has passed its checks, applies
 * every entry that is not host_only, on the game thread (apsession_logic.h ap_sync): a patch only where
 * the game holds its `original` bytes, a cave only where the site still holds RF4S.exe's own bytes as
 * the file on disk has them, never over a site the mod itself patched (mp.c write_code registry). What
 * it wrote is kept with what was there; a later revision that drops an entry gets the original back, and
 * leaving the session (the link gone, a refused join from the title, the game closing) restores all.
 *
 * bundlePatch1.mbundle (it holds only rf3.mc): the client moves it out of the host's Bundle folder so its
 * patched loose rf3.mc is used. MageApplication_ctor (+0x19900) mounts bundlePatch1/2 right after
 * BundleManager_LoadManifest (+0x3E5D10), whose MageEngine_GetStoragePath call (+0x3E5D99) is where a
 * guest joins at boot (mp.c storage_settle). The guest therefore knows "bundlePatch1_moved" before the
 * mount and leaves its own patch bundle out too: MFBundle_Open (+0x258790) returns NULL for it at the two
 * calls of the mount loop (+0x19AF5 in MageApplication_ctor, +0x1A24B in the vtable method
 * MageApplication_RegisterAndLoadBundles), as for a missing file (the loop skips BundleManager_AddBundle). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "patch.h"
#include "rf4s.h"
#include "xpress.h"
#include "apsession.h"
#include "apsession_logic.h"
#include "state_sync.h"   /* ap_regions: the AP-only regions on or off */

void mp_send(int peer, int reliable, const void *msg, int len);   /* mp.c */
int  mp_code_owned(uint32_t rva, int n);                           /* mp.c: a site the mod patched */

/* ------------------------------------------------------------------ RF4S.exe addresses (IDB 2026-10-22) */
#define RVA_MFBundle_Open           0x258790   /* (MFString *path, char createIfMissing, int mode, MFDictionary *toc) -> MFBundle* or NULL */
#define SITE_BundlePatchOpen_Ctor   0x19AF5    /* E8 in MageApplication_ctor's bundlePatch%d loop */
#define SITE_BundlePatchOpen_Reload 0x1A24B    /* E8 in MageApplication_RegisterAndLoadBundles (.rdata +0x4BAA20) */
#define RVA_MFString_c_str_ap       0x248240

#define AP_PATH_TAIL   "\\Bundle\\mods\\archipelago\\ap_session.json"
#define AP_POLL_FRAMES 120        /* 2 s at 60 fps */
#define AP_GONE_POLLS  3
#define AP_CAVE_BUDGET 0x2000     /* of the mod's 64 KB thunk pool (mp.c THUNK_POOL; ~4.3 KB used by the hooks); a seed's eight caves are ~0x170 B */
#define AP_PEERS       4

typedef void *(__fastcall *BundleOpenFn)(void *path, char create, int mode, void *toc);
typedef const char *(__fastcall *StrCStrFn)(void *s);

static char s_path[MAX_PATH];             /* <game>\Bundle\mods\archipelago\ap_session.json */
static char s_exe[MAX_PATH];              /* RF4S.exe (the guest's pristine bytes) */
static int  s_host, s_guest;

/* host: the last good file */
static uint8_t  *s_file;
static uint32_t  s_fileLen, s_rev;
static int       s_have, s_npatch, s_ninject, s_gone, s_polls;
static char      s_seed[AP_SEED];
static FILETIME  s_stamp;
static DWORD     s_stampSize;
static int       s_stampSet;
static uint8_t   s_peers;                 /* bit per connected guest */
static char      s_hostWhy[160];          /* why the current file is not used (logged once per change) */

/* guest */
static ApSession *s_pending;              /* received, not applied yet (NULL = nothing new) */
static int        s_pendingNone;          /* received "no session" */
static ApSession *s_cur;                  /* applied now */
static ApState    s_state;
static ApResult   s_last;
static int        s_bp1Moved, s_bp1Skipped, s_bp1Told;
static char       s_guestWhy[160];

/* the F9 line, written on the game thread and read by the panel's draw */
static char          s_status[2][200];
static volatile LONG s_statusAt = -1;
static void set_status(const char *fmt, ...)
{
    int k = s_statusAt == 0 ? 1 : 0;
    va_list ap;
    if (!fmt) { InterlockedExchange(&s_statusAt, -1); return; }
    va_start(ap, fmt);
    vsnprintf(s_status[k], sizeof s_status[k], fmt, ap);
    va_end(ap);
    InterlockedExchange(&s_statusAt, k);
}

static uint64_t fnv64(const uint8_t *p, size_t n) { return ap_fnv(0xCBF29CE484222325ull, p, n); }

/* ------------------------------------------------------------------ host */

static void send_session(int peer)
{
    MsgApSession *m;
    uint8_t *packed = NULL;
    uint32_t psize = 0;
    int n;
    if (s_have && s_file) packed = xpress_pack(s_file, s_fileLen, &psize);
    n = (int)sizeof *m + (int)(s_have ? (packed ? psize : s_fileLen) : 0);
    if (!(m = (MsgApSession *)malloc(n))) { free(packed); return; }
    memset(m, 0, sizeof *m);
    m->type = M_APSESSION;
    if (s_have) {
        m->comp = packed != NULL;
        m->size = s_fileLen;
        m->packed = packed ? psize : s_fileLen;
        m->hash = fnv64(s_file, s_fileLen);
        memcpy(m + 1, packed ? packed : s_file, m->packed);
    }
    mp_send(peer, 1, m, n);
    free(m);
    free(packed);
    if (s_have) mp_log("Archipelago: session revision %u (%d patches, %d caves) sent to player %d", s_rev, s_npatch, s_ninject, peer + 1);
    else mp_log("Archipelago: told player %d the session ended", peer + 1);
}

static void broadcast(void)
{
    int i;
    for (i = 1; i < AP_PEERS; i++) if (s_peers & (1 << i)) send_session(i);
}

/* read the file whole; NULL when it cannot be opened now (the client's rename in progress) */
static uint8_t *read_file(const char *path, uint32_t *size)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD n, got = 0;
    uint8_t *buf = NULL;
    if (f == INVALID_HANDLE_VALUE) return NULL;
    n = GetFileSize(f, NULL);
    if (n != INVALID_FILE_SIZE && n <= AP_MAX_FILE && (buf = (uint8_t *)malloc(n ? n : 1)) != NULL)
        if (n && (!ReadFile(f, buf, n, &got, NULL) || got != n)) { free(buf); buf = NULL; }
    CloseHandle(f);
    if (buf) *size = n;
    return buf;
}

static void host_poll(void)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    uint8_t *data;
    uint32_t size = 0;
    ApSession *s;
    char why[160];
    if (!GetFileAttributesExA(s_path, GetFileExInfoStandard, &fa)) {
        if (s_have && ++s_gone >= AP_GONE_POLLS) {
            mp_log("Archipelago: %s is gone; the guests take the session's patches out", s_path);
            s_have = 0; s_stampSet = 0; s_gone = 0;
            free(s_file); s_file = NULL; s_fileLen = 0;
            broadcast();
            set_status(NULL);
        }
        return;
    }
    s_gone = 0;
    if (s_stampSet && !CompareFileTime(&fa.ftLastWriteTime, &s_stamp) && fa.nFileSizeLow == s_stampSize) return;
    if (!(data = read_file(s_path, &size))) return;   /* the client is replacing it: next poll */
    if (!(s = (ApSession *)malloc(sizeof *s))) { free(data); return; }
    /* a file that does not parse is read again at the next poll (a writer that is not atomic may have
     * been caught halfway, and its finished file can carry the same time and size); logged once per reason */
    if (!ap_parse((const char *)data, size, s, why, sizeof why)) {
        if (strcmp(why, s_hostWhy)) mp_log("Archipelago: %s not used: %s", s_path, why);
        snprintf(s_hostWhy, sizeof s_hostWhy, "%s", why);
        set_status("Archipelago: ap_session.json not used (%s)%s", why, s_have ? "; the guests keep the last good one" : "");
        free(data); free(s);
        return;
    }
    s_hostWhy[0] = 0;
    s_stamp = fa.ftLastWriteTime; s_stampSize = fa.nFileSizeLow; s_stampSet = 1;
    if (s_have && s->revision == s_rev && !strcmp(s->seed, s_seed) && size == s_fileLen && !memcmp(data, s_file, size)) { free(data); free(s); return; }
    free(s_file);
    s_file = data; s_fileLen = size; s_rev = s->revision; s_have = 1;
    snprintf(s_seed, sizeof s_seed, "%s", s->seed);
    {
        int i;
        s_npatch = 0;
        for (i = 0; i < s->npatch; i++) if (!s->patch[i].host_only) s_npatch++;
        s_ninject = s->ninject;
    }
    mp_log("Archipelago: session %s revision %u: %d patches (%d host only), %d caves%s%s; %d repeated entries dropped", s->seed,
           s->revision, s->npatch, s->npatch - s_npatch, s->ninject, s->bp1_moved ? ", bundlePatch1 moved" : "",
           s->no_format ? ", no \"format\" (read as 1)" : "", s->dups);
    set_status("Archipelago: revision %u for the guests (%d patches, %d caves)", s_rev, s_npatch, s_ninject);
    free(s);
    broadcast();
}

void apsession_host_peer_joined(int peer)
{
    if (!s_host || peer < 1 || peer >= AP_PEERS) return;
    host_poll();                         /* the newest file for it (a change goes to the others) */
    s_peers |= (uint8_t)(1 << peer);
    if (s_have) send_session(peer);      /* no session: nothing to send */
}

void apsession_host_peer_left(int peer)
{
    if (peer >= 1 && peer < AP_PEERS) s_peers &= (uint8_t)~(1 << peer);
}

/* ------------------------------------------------------------------ guest: memory access (ApEnv) */

static IMAGE_NT_HEADERS *nt_headers(void) { return (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew); }

static int env_read(void *ctx, uint32_t rva, uint8_t *buf, int n)
{
    (void)ctx;
    __try { memcpy(buf, g_base + rva, n); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return 1;
}

static int env_write(void *ctx, uint32_t rva, const uint8_t *buf, int n)
{
    DWORD old;
    uint8_t *site = g_base + rva;
    (void)ctx;
    if (!VirtualProtect(site, n, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(site, buf, n);
    VirtualProtect(site, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, n);
    return 1;
}

/* RF4S.exe's own bytes at rva, from the file (the in-memory section table maps rva to file offset).
 * A range holding a relocated address differs from memory (ASLR) and is then refused by the caller:
 * none of the apworld's sites has one (RF4S.exe .reloc checked 2026-10-22). */
static int env_pristine(void *ctx, uint32_t rva, uint8_t *buf, int n)
{
    IMAGE_NT_HEADERS *nt = nt_headers();
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    int i;
    (void)ctx;
    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        uint32_t va = sec->VirtualAddress, span = max(sec->Misc.VirtualSize, sec->SizeOfRawData);
        if (rva >= va && rva - va + (uint32_t)n <= span) {
            uint32_t off = rva - va, raw = 0;
            HANDLE f;
            LARGE_INTEGER pos;
            DWORD got = 0;
            memset(buf, 0, n);   /* past the raw data: zero-filled */
            if (off < sec->SizeOfRawData) raw = min((uint32_t)n, sec->SizeOfRawData - off);
            if (!raw) return 1;
            f = CreateFileA(s_exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
            if (f == INVALID_HANDLE_VALUE) return 0;
            pos.QuadPart = (LONGLONG)sec->PointerToRawData + off;
            if (!SetFilePointerEx(f, pos, NULL, FILE_BEGIN) || !ReadFile(f, buf, raw, &got, NULL) || got != raw) { CloseHandle(f); return 0; }
            CloseHandle(f);
            return 1;
        }
    }
    return 0;
}

static int env_owned(void *ctx, uint32_t rva, int n) { (void)ctx; return mp_code_owned(rva, n); }

/* caves: from the mod's thunk pool, reused once their site is restored */
#define CAVE_MAX 64
static struct { uint8_t *p; int cap, used; } s_caves[CAVE_MAX];
static int s_caveN, s_caveBytes;
static uint8_t *env_cave_get(void *ctx, int size)
{
    int i, cap = (size + 15) & ~15;
    (void)ctx;
    for (i = 0; i < s_caveN; i++) if (!s_caves[i].used && s_caves[i].cap >= size) { s_caves[i].used = 1; return s_caves[i].p; }
    if (s_caveN >= CAVE_MAX || s_caveBytes + cap > AP_CAVE_BUDGET) return NULL;
    if (!(s_caves[s_caveN].p = exec_alloc(cap))) return NULL;
    s_caves[s_caveN].cap = cap;
    s_caves[s_caveN].used = 1;
    s_caveBytes += cap;
    return s_caves[s_caveN++].p;
}
static void env_cave_put(void *ctx, uint8_t *cave)
{
    int i;
    (void)ctx;
    for (i = 0; i < s_caveN; i++) if (s_caves[i].p == cave) s_caves[i].used = 0;
}
static void env_flush(void *ctx, const void *p, int n) { (void)ctx; FlushInstructionCache(GetCurrentProcess(), p, n); }
static void env_log(void *ctx, const char *line) { (void)ctx; mp_log("%s", line); }

static void make_env(ApEnv *e)
{
    memset(e, 0, sizeof *e);
    e->base = (uint64_t)(uintptr_t)g_base;
    e->image_size = nt_headers()->OptionalHeader.SizeOfImage;
    {   /* the code section: patches there are checked for the host's absolute addresses (ap_abs_unmarked) */
        IMAGE_NT_HEADERS *nt = nt_headers();
        IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
        int i;
        for (i = 0; i < nt->FileHeader.NumberOfSections; i++)
            if (sec[i].Characteristics & IMAGE_SCN_CNT_CODE) {
                e->code_lo = sec[i].VirtualAddress;
                e->code_hi = sec[i].VirtualAddress + sec[i].Misc.VirtualSize;
                break;
            }
    }
    e->read = env_read; e->write = env_write; e->pristine = env_pristine; e->owned = env_owned;
    e->cave_get = env_cave_get; e->cave_put = env_cave_put; e->flush = env_flush; e->log = env_log;
}

/* ------------------------------------------------------------------ guest */

void apsession_guest_msg(const uint8_t *msg, int len)
{
    const MsgApSession *m = (const MsgApSession *)msg;
    uint8_t *raw = NULL;
    const uint8_t *p;
    ApSession *s;
    char why[160];
    if (!s_guest || len < (int)sizeof *m) return;
    if (!m->size) {   /* the host's session ended */
        free(s_pending); s_pending = NULL;
        s_pendingNone = 1;
        mp_log("Archipelago: the host has no session (any more)");
        return;
    }
    if (m->size > AP_MAX_FILE || m->packed > (uint32_t)len - sizeof *m || (m->comp != 1 && m->packed != m->size)) {
        mp_log("Archipelago: the host's session arrived malformed; not used");
        snprintf(s_guestWhy, sizeof s_guestWhy, "arrived malformed");
        return;
    }
    p = m->comp ? (raw = xpress_unpack((const uint8_t *)(m + 1), m->packed, m->size)) : (const uint8_t *)(m + 1);
    if (!p || fnv64(p, m->size) != m->hash) {
        mp_log("Archipelago: the host's session arrived damaged; not used");
        snprintf(s_guestWhy, sizeof s_guestWhy, "arrived damaged");
        free(raw);
        return;
    }
    if (!(s = (ApSession *)malloc(sizeof *s))) { free(raw); return; }
    if (!ap_parse((const char *)p, m->size, s, why, sizeof why)) {
        mp_log("Archipelago: the host's session file is not readable here (%s); not used", why);
        snprintf(s_guestWhy, sizeof s_guestWhy, "%s", why);
        free(s); free(raw);
        return;
    }
    free(raw);
    s_guestWhy[0] = 0;
    free(s_pending);
    s_pending = s;
    s_pendingNone = 0;
    s_bp1Moved = s->bp1_moved;   /* inside the boot join: before the patch bundles are mounted */
    mp_log("Archipelago: the host's session %s revision %u arrived (%d patches, %d caves%s)", s->seed, s->revision,
           s->npatch, s->ninject, s->bp1_moved ? ", bundlePatch1 moved" : "");
}

/* ------------------------------------------------------------------ guest: the AP item patches (apaudit 2026-10-23)
 *
 * The AP client (rune4 game_patches.py item_patches) switches five code patches on when its player has the item,
 * with Patch.apply, which (unlike PatchSet.apply) never writes them into ap_session.json: a guest never got them.
 * Which items the world has is synced already: the client records them in GameFlags +0x254 bits 0..2 (King's Order,
 * Iris's Song, Pia's Secret Spring; region game_flags) and +0xE9AC3F bit 0 (Pandora's Mandate; region ap_item_bits).
 * So while the guest plays a host's session, it applies the same bytes itself for the items its synced copy of
 * those bits has, as the client does on the host (client_methods.py on_save_load / process_items), and takes a patch
 * out again when its bit clears. They go through ap_sync like the file's entries (checked against RF4S.exe's own
 * bytes, never over a site the mod patched; a file entry at the same site wins: ap_add_patch). The sites (IDB):
 *   King's Order   +0x21CE92 Script_VMOp_QueryAndCacheNpcAdmireResponse: jz +0x21CF53 (0F 84 BB 00 00 00) -> jmp:
 *                  a villager joins the party whatever its friendship (the asking player's own scene)
 *   Iris's Song    +0xED0A3 Effect_ApplyByKindAndSpawn: mov esi, [r14+0x88] (the spell's RP cost) -> mov esi, 1
 *   Pia's Spring   +0xAEB1A MonsterFarm_DecrementHpForSlot: mov [rbx], r8d (44 89 03) -> nop: no HP loss from work
 *                  (only MonsterFarm_DailyTick calls it, which a guest skips; kept for an identical game)
 *   Pandora FP     +0x1E4118 MonsterFarm_HandlePetInteractionAndRollStatBump: movzx eax, word [rdi+0x18] -> mov ax, 0x100
 *   Pandora tame   +0x971EF MonsterTame_RollAttemptWithItem: and ecx, 0x7F (imm 7F) -> 0x1F (the authority's roll)
 * Not taken: +0x158960 (SaveMenu_BuildSlotRow, the client's menu_slot_row_patches: which save-header text a slot
 * row shows), cosmetic and only in the save menu, which a guest in the host's world does not save from. */
#define RVA_g_gameFlagsBuffer   0xE9E4B0   /* -> {u32, u32, u8 *bits}; bits = block + 16 (region game_flags) */
#define RVA_ApItemBits          0xE9AC3C   /* region ap_item_bits: +3 bit 0 = Pandora's Mandate */
enum { APB_FLAGS, APB_ITEMBITS };
typedef struct { const char *name; uint32_t rva; uint8_t len, bytes[7], src; uint16_t off; uint8_t bit; } ApBuiltin;
static const ApBuiltin k_apBuiltins[] = {
    { "King's Order (synced item)",        0x21CE92, 6, { 0xE9, 0xBC, 0x00, 0x00, 0x00, 0x90 },       APB_FLAGS,    0x254, 0 },
    { "Iris's Song (synced item)",         0xED0A3,  7, { 0xBE, 0x01, 0x00, 0x00, 0x00, 0x90, 0x90 }, APB_FLAGS,    0x254, 1 },
    { "Pia's Secret Spring (synced item)", 0xAEB1A,  3, { 0x90, 0x90, 0x90 },                         APB_FLAGS,    0x254, 2 },
    { "Pandora's Mandate FP (synced item)", 0x1E4118, 4, { 0x66, 0xB8, 0x00, 0x01 },                  APB_ITEMBITS, 3,     0 },
    { "Pandora's Mandate tame (synced item)", 0x971EF, 1, { 0x1F },                                   APB_ITEMBITS, 3,     0 },
};
#define AP_BUILTINS ((int)(sizeof k_apBuiltins / sizeof k_apBuiltins[0]))
static ApSession *s_merged;               /* s_cur plus the item patches wanted now */
static unsigned   s_bMask;                /* the item patches in s_merged (bit per k_apBuiltins row) */
static int        s_bPoll, s_bAdded;

/* the wanted item patches from this game's synced bits; 0 = not readable now (no world: keep the last) */
static int builtin_mask(unsigned *mask)
{
    int i, ok = 1;
    *mask = 0;
    __try {
        const uint8_t *block = *(const uint8_t **)(g_base + RVA_g_gameFlagsBuffer);
        if (!block) return 0;
        for (i = 0; i < AP_BUILTINS; i++) {
            const ApBuiltin *b = &k_apBuiltins[i];
            uint8_t v = b->src == APB_FLAGS ? block[16 + b->off] : g_base[RVA_ApItemBits + b->off];
            if (v >> b->bit & 1) *mask |= 1u << i;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    return ok;
}

/* Consent (security, 2026-10-23): what the allowlist does not know (ap_filter) is applied only after the
 * player answers Allow in the prompt; no answer within AP_ASK_MS, or Deny, keeps it out for this session. */
#define AP_ASK_MS 60000
static int        s_consent;              /* 0 not answered, 1 Allow (this session), -1 Deny */
static int        s_unknown;              /* entries of the host's session the allowlist does not know */
static char       s_unknownWhat[96];      /* the first of them, for the prompt and the log */
static ULONGLONG  s_askSince;             /* the prompt is up since (0 = not asking) */
static int        s_reapply;              /* the answer came: apply again on the game thread */
static int        s_trustAll;             /* [mp] ap_trust_host / RF4MP_AP_TRUST (launcher, Advanced): no allowlist, no prompt */

/* the session to apply: the host's file plus the item patches of s_bMask, filtered by the allowlist
 * (NULL when out of memory: nothing is applied, never the unfiltered file) */
static const ApSession *with_builtins(const ApSession *s)
{
    int i;
    s_bAdded = 0;
    if (!s) return s;
    if (!s_merged && !(s_merged = (ApSession *)malloc(sizeof *s_merged))) return NULL;
    memcpy(s_merged, s, sizeof *s_merged);
    for (i = 0; i < AP_BUILTINS; i++)
        if (s_bMask & (1u << i))
            s_bAdded += ap_add_patch(s_merged, k_apBuiltins[i].name, k_apBuiltins[i].rva, k_apBuiltins[i].bytes, k_apBuiltins[i].len);
    s_unknown = ap_filter(s_merged, s_consent > 0 || s_trustAll, s_unknownWhat, sizeof s_unknownWhat);
    if (s_unknown && s_trustAll) {
        static int told;
        if (!told++) mp_log("Archipelago: %d entr%s this mod does not know applied without asking (ap_trust_host is on)", s_unknown, s_unknown == 1 ? "y" : "ies");
    } else if (s_unknown && !s_consent && !s_askSince) {
        s_askSince = GetTickCount64();
        mp_log("Archipelago: the host's session has %d entr%s this mod does not know (first: %s); not applied unless the player allows it",
               s_unknown, s_unknown == 1 ? "y" : "ies", s_unknownWhat);
    }
    return s_merged;
}

int apsession_prompt(int *count, char *what, int n, int *secsLeft)
{
    ULONGLONG now = GetTickCount64();
    if (!s_askSince || s_consent) return 0;
    if (count) *count = s_unknown;
    if (what && n > 0) snprintf(what, n, "%s", s_unknownWhat);
    if (secsLeft) *secsLeft = now - s_askSince >= AP_ASK_MS ? 0 : (int)((AP_ASK_MS - (now - s_askSince) + 999) / 1000);
    return 1;
}

void apsession_prompt_answer(int allow)
{
    if (!s_askSince || s_consent) return;
    s_consent = allow ? 1 : -1;
    s_askSince = 0;
    s_reapply = 1;
    mp_log("Archipelago: the player %s the host's %d unknown entr%s for this session", allow ? "ALLOWED" : "denied",
           s_unknown, s_unknown == 1 ? "y" : "ies");
}

static void guest_status(void)
{
    int np = 0, nc = 0;
    ap_counts(&s_state, &np, &nc);
    if (!s_cur) { set_status(s_guestWhy[0] ? "Archipelago: the host's session was not used (%s)" : NULL, s_guestWhy); return; }
    if (s_unknown && s_consent <= 0)
        set_status("Archipelago: %d patches, %d caves from the host (revision %u); %d unknown entr%s %s", np, nc, s_cur->revision,
                   s_unknown, s_unknown == 1 ? "y" : "ies", s_consent < 0 ? "denied" : "waiting for your answer");
    else if (s_last.skipped) set_status("Archipelago: %d patches, %d caves from the host (revision %u, %d by synced items); %d skipped (see the log)", np, nc, s_cur->revision, s_bAdded, s_last.skipped);
    else set_status("Archipelago: %d patches, %d caves from the host (revision %u, %d by synced items)", np, nc, s_cur->revision, s_bAdded);
}

/* the synced item bits changed: apply / take out the item patches (every AP_POLL_FRAMES while a session is applied) */
static void builtin_poll(void)
{
    ApEnv env;
    unsigned m;
    int np, nc;
    if (!builtin_mask(&m) || m == s_bMask) return;
    s_bMask = m;
    make_env(&env);
    ap_sync(&s_state, with_builtins(s_cur), &env, &s_last);
    ap_counts(&s_state, &np, &nc);
    mp_log("Archipelago: the synced item bits are now 0x%X: %d new, %d restored, %d skipped; now %d patches and %d caves",
           m, s_last.applied, s_last.restored, s_last.skipped, np, nc);
    guest_status();
}

static void guest_restore_all(const char *why)
{
    ApEnv env;
    ApResult res;
    if (!s_state.n && !s_cur && !s_pending && !s_pendingNone && !s_guestWhy[0]) return;
    make_env(&env);
    ap_sync(&s_state, NULL, &env, &res);
    if (s_cur || res.restored) mp_log("Archipelago: %s: %d entr%s restored", why, res.restored, res.restored == 1 ? "y" : "ies");
    free(s_cur); s_cur = NULL;
    free(s_pending); s_pending = NULL;
    s_pendingNone = 0;
    s_guestWhy[0] = 0;
    s_bMask = 0; s_bAdded = 0;
    s_consent = 0; s_unknown = 0; s_askSince = 0; s_reapply = 0; s_unknownWhat[0] = 0;   /* the next session asks again */
    guest_status();
}

static void guest_apply(void)
{
    ApEnv env;
    int np, nc;
    make_env(&env);
    { unsigned m; if (builtin_mask(&m)) s_bMask = m; }   /* the item patches its synced bits want now (apaudit) */
    ap_sync(&s_state, with_builtins(s_pending), &env, &s_last);
    free(s_cur);
    s_cur = s_pending;
    s_pending = NULL;
    ap_counts(&s_state, &np, &nc);
    mp_log("Archipelago: revision %u applied: %d new, %d kept, %d already there, %d restored, %d skipped, %d host only; now %d patches and %d caves (cave memory %d of %d bytes)",
           s_cur->revision, s_last.applied, s_last.kept, s_last.already, s_last.restored, s_last.skipped, s_last.host_only,
           np, nc, s_caveBytes, AP_CAVE_BUDGET);
    if (s_cur->bp1_moved && !s_bp1Skipped && !s_bp1Told) {
        s_bp1Told = 1;
        mp_log("Archipelago: the host plays without bundlePatch1.mbundle, but this game mounted it at its start (it joined later); "
               "it holds only rf3.mc, which the host's scripts replace anyway (scriptsync.c). Restarting joins without it.");
    }
    guest_status();
}

/* The two regions only an Archipelago game uses (state_regions.h: ap_item_bits, clock_rate) are synced only
 * while there is an AP session: the host has an ap_session.json, a guest got the host's session. Without one
 * they stay off, so a normal multiplayer game syncs exactly what it did before the AP fixes (user 2026-10-23:
 * "they should not interfere with the normal multiplayer"). Re-applied whenever the sync context is new. */
static void ap_regions(int want)
{
    static const char *const names[] = { "ap_item_bits", "clock_rate" };
    static void *ctx;
    static int on = -1;
    void *c = ss_context();
    int i;
    if (!c) { ctx = NULL; on = -1; return; }
    if (c == ctx && on == want) return;
    for (i = 0; i < 2; i++) ss_set_region_enabled(ss_region_index(names[i]), want);
    if (on != want) mp_log("Archipelago: the AP-only regions (item bits, clock rate) are %s", want ? "synced" : "off");
    ctx = c;
    on = want;
}

void apsession_tick(int host, int link, int ready)
{
    ap_regions(host ? (s_host && s_have) : (s_guest && link && (s_cur || s_pending)));
    if (host && s_host) {
        if (s_polls-- <= 0) { s_polls = AP_POLL_FRAMES; host_poll(); }
        return;
    }
    if (!s_guest) return;
    if (!link) { guest_restore_all("the session ended"); return; }
    if (!ready) return;
    if (s_pendingNone) { s_pendingNone = 0; guest_restore_all("the host's session ended"); return; }
    if (s_askSince && !s_consent && GetTickCount64() - s_askSince >= AP_ASK_MS) apsession_prompt_answer(0);   /* no answer: Deny */
    if (s_pending) guest_apply();
    else if (s_reapply && s_cur) {   /* the player answered the prompt: apply with that answer */
        ApEnv env;
        int np, nc;
        s_reapply = 0;
        make_env(&env);
        ap_sync(&s_state, with_builtins(s_cur), &env, &s_last);
        ap_counts(&s_state, &np, &nc);
        mp_log("Archipelago: after the answer: %d new, %d restored, %d skipped; now %d patches and %d caves",
               s_last.applied, s_last.restored, s_last.skipped, np, nc);
        guest_status();
    }
    else if (s_cur && s_bPoll-- <= 0) { s_bPoll = AP_POLL_FRAMES; builtin_poll(); }
}

void apsession_shutdown(void)
{
    if (s_guest && s_state.n) guest_restore_all("the game is closing");
}

int apsession_status(char *buf, int n)
{
    LONG k = s_statusAt;
    if (k < 0 || k > 1) return 0;
    snprintf(buf, n, "%s", s_status[k]);
    return 1;
}

/* ------------------------------------------------------------------ bundlePatch1 */

static void *__fastcall bundle_open_hook(void *path, char create, int mode, void *toc)
{
    if (s_bp1Moved && !mp_is_host()) {
        const char *p = NULL;
        size_t l;
        __try { p = ((StrCStrFn)RF4(RVA_MFString_c_str_ap))(path); } __except (EXCEPTION_EXECUTE_HANDLER) { p = NULL; }
        if (p && (l = strlen(p)) >= 20 && !_stricmp(p + l - 20, "bundlePatch1.mbundle")) {
            s_bp1Skipped = 1;
            mp_log("Archipelago: the host plays without bundlePatch1.mbundle; this game leaves %s out too", p);
            return NULL;
        }
    }
    return ((BundleOpenFn)RF4(RVA_MFBundle_Open))(path, create, mode, toc);
}

void apsession_init(const char *gameDir, int host, int guest)
{
    s_host = host; s_guest = guest;
    snprintf(s_path, sizeof s_path, "%s%s", gameDir, AP_PATH_TAIL);
    if (guest) {   /* the launcher's "Trust the host's Archipelago patches": an empty variable counts as unset (as mp.c cfg_str) */
        char ini[MAX_PATH], v[8];
        DWORD n = GetEnvironmentVariableA("RF4MP_AP_TRUST", v, sizeof v);
        snprintf(ini, sizeof ini, "%s\\rf4mp.ini", gameDir);
        s_trustAll = n > 0 && n < sizeof v ? atoi(v) != 0 : GetPrivateProfileIntA("mp", "ap_trust_host", 0, ini) != 0;
        if (s_trustAll) mp_log("Archipelago: ap_trust_host is on: the host's patches are applied without the allowlist");
    }
    GetModuleFileNameA(NULL, s_exe, sizeof s_exe);
    if (guest) {
        int ok = hook_call(SITE_BundlePatchOpen_Ctor, RVA_MFBundle_Open, (void *)bundle_open_hook);
        ok += hook_call(SITE_BundlePatchOpen_Reload, RVA_MFBundle_Open, (void *)bundle_open_hook);
        if (ok != 2) mp_log("Archipelago: patch-bundle hooks %d/2; a guest of a host without bundlePatch1 keeps its own", ok);
    }
}
