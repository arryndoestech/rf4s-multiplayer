/* portrait_core.h: the pure rules of the costume portrait and of the main character's gender (charmodel.c;
 * tested by tests/portrait_test.c).
 *
 * Story-mode dialogue portraits are two sprites EmotePortrait_ComposeContent (RF4S.exe+0x1D9D50) picks from
 * the row table at +0x4DA980 (30 rows of 6 u16: body file, then the face set of each portrait state
 * 0 base / 1 SP1 / 2 swimsuit / 3 room / 4 wedding; row = speaker slot + 1, the player is row 0 (Lest) or
 * 1 (Frey)). A face id N is the N-th file of the set. The player's portrait (slot 0) becomes the slot of the
 * costume's character; its face id is mapped through the base mood of the player's face (pc_map_face). */
#pragma once
#include <stdint.h>
#include <wchar.h>

#define PC_ROWS        30       /* rows of the table at +0x4DA980 */
#define PC_MAX_FACES   200      /* longest face set (Arthur: 126) with margin */

/* The speaker slot whose portrait art belongs to rf3NpcParam char `id` (0 = none). Slots 1..21 are the
 * villagers with their own char id; past 23 Script_VMOp_SetSpeaker (+0x207F70) shows slot 24 with the
 * name of char 309 (Pico), 26 with 239 (Ethelberd), 27 with 24 (Barrett), 28 with 25 (Raven). Left out:
 * 22/23 (Son/Daughter: the row follows the save's child), 25 (Soldier: no art, verified in game). */
static __inline int pc_slot_of_char(int id)
{
    if (id >= 1 && id <= 21) return id;
    switch (id) {
    case 309: return 24;
    case 239: return 26;
    case 24:  return 27;
    case 25:  return 28;
    }
    return 0;
}

static __inline int pc_char_of_slot(int slot)
{
    if (slot >= 1 && slot <= 21) return slot;
    switch (slot) {
    case 24: return 309;
    case 26: return 239;
    case 27: return 24;
    case 28: return 25;
    }
    return 0;
}

/* HUD face icon (rom:/faceIcon/face_*.bntx file) Player_TransformToCharacterById (+0x165EB0) gives char
 * `id`; 0 = the Lest/Frey icon (4032/4033) */
static __inline int pc_hud_icon(int id)
{
    if (id >= 1 && id <= 23) return 4003 + id;   /* face_NPC01.. */
    if (id == 24) return 4028;                   /* face_NPC60 (Barrett) */
    if (id == 25) return 4029;                   /* face_NPC61 (Raven) */
    if (id == 309) return 4027;                  /* face_NPC24_PICO */
    return 0;
}

/* minimap icon (face_s_*) of char `id`, as MiniMap_BuildInitialIcons (+0x139160) picks the villagers'
 * (and face_s_NPC24_PICO for Pico); 0 = the Lest/Frey icon (4062/4063) */
static __inline int pc_map_icon(int id)
{
    if (id >= 1 && id <= 21) return 4033 + id;   /* face_s_NPC01.. */
    switch (id) {
    case 22:  return 4060;
    case 23:  return 4061;
    case 24:  return 4056;
    case 25:  return 4057;
    case 309: return 4055;
    }
    return 0;
}

/* The six moods every face set starts with: 0 normal, 1 angry, 2 sad, 3 smile, 4 surprised, 5 shy (the face
 * files 000..005 of every character are NORMAL, ANGER, CRY, SMILE, SURPRISE, SHY). The player's further
 * faces (ids 6..79) have no shared meaning, so each is given the base mood it looks closest to: nearest
 * of the six by pixels of the eyes and mouth (rom:/face/00_PLAYER_M_face_*, _W_face_*, shipped textures),
 * then checked by eye and corrected (open-mouth laughs -> smile, gasps -> surprised). Row 0 Lest, row 1 Frey. */
#define PC_PLAYER_FACES 80
static const uint8_t pc_player_mood[2][PC_PLAYER_FACES] = {
    { 0,1,2,3,4,5,2,4,4,3, 3,3,3,0,0,2,1,4,3,4, 2,3,0,5,0,5,0,0,2,2, 0,4,0,2,5,0,2,3,3,3,
      3,3,3,3,3,3,3,4,2,4, 3,4,4,1,3,3,2,2,3,3, 3,3,5,0,0,4,2,3,3,3, 3,0,0,3,3,0,2,2,4,4 },
    { 0,1,2,3,4,5,0,1,0,3, 3,3,0,3,0,0,5,4,3,0, 0,5,0,5,0,4,0,0,4,4, 0,0,0,0,5,4,4,3,3,3,
      3,4,3,3,3,3,4,3,4,4, 3,4,1,1,3,3,3,3,3,3, 3,3,5,5,5,5,5,3,3,3, 3,3,3,3,3,4,5,5,4,4 },
};

/* The player's face id `f` (row 0 Lest / 1 Frey) -> the costume character's face id: its face with the same
 * base mood; the normal face when out of range or when the character's set is shorter (nTgFaces). */
static __inline int pc_map_face(int f, int row, int nTgFaces)
{
    int g;
    if (f < 0 || f >= PC_PLAYER_FACES || row < 0 || row > 1 || nTgFaces <= 0) return 0;
    g = pc_player_mood[row][f];
    return g < nTgFaces ? g : 0;
}

/* the file name part of a "rom:/face/NN_NAME_face_000_NORMAL.bntx" path */
static __inline const wchar_t *pc_file_name(const wchar_t *p)
{
    const wchar_t *s = p ? wcsrchr(p, L'/') : NULL;
    return s ? s + 1 : (p ? p : L"");
}

/* same character and same kind: both names start with the same "NN_NAME" + `tag` ("_face_" / "_body_") */
static __inline int pc_same_stem(const wchar_t *a, const wchar_t *b, const wchar_t *tag)
{
    const wchar_t *na = pc_file_name(a), *nb = pc_file_name(b), *t = wcsstr(na, tag);
    size_t n;
    if (!t || !wcsstr(nb, tag)) return 0;
    n = (size_t)(t - na) + wcslen(tag);
    return n > wcslen(tag) && !wcsncmp(na, nb, n);
}

/* the character has a body for portrait state `st` (2 swimsuit, 3 room, 4 wedding): file body0 + st is one of
 * its bodies and named for that outfit ("02_CLORICA_body_02_swim"; Ventuswill's body 2 is "_SP2", Bado has
 * one body and the next file is a face) */
static __inline int pc_body_ok(const wchar_t *body0, const wchar_t *bodyN, int st)
{
    static const wchar_t *const word[5] = { L"", L"", L"_swim", L"_room", L"_wedding" };
    const wchar_t *n = pc_file_name(bodyN), *dot;
    size_t k, w;
    if (st < 2 || st > 4 || !pc_same_stem(body0, bodyN, L"_body_")) return 0;
    dot = wcsrchr(n, L'.');
    k = dot ? (size_t)(dot - n) : wcslen(n);
    w = wcslen(word[st]);
    return k > w && !_wcsnicmp(n + k - w, word[st], w);
}

/* Faces in the set starting at file `base`: up to the next file the row table names (another set, an SP
 * face, the next character's body), and only while the names stay this character's faces. */
static __inline int pc_face_count(uint16_t base, const uint16_t *rows, const wchar_t *(*path)(uint32_t))
{
    uint32_t end = base + PC_MAX_FACES, i;
    int k;
    if (!base) return 0;
    for (k = 0; k < PC_ROWS * 6; k++)
        if (rows[k] > base && rows[k] < end) end = rows[k];
    for (i = base; i < end; i++)
        if (!pc_same_stem(path(base), path(i), L"_face_")) break;
    return (int)(i - base);
}

/* ---------------------------------------------------------------- the main character (Lest / Frey)
 * Lest and Frey are one player actor: control flag +0x238 bit 0x8000000 set = Lest
 * (Player_SetCharacterVariantLestOrFrey +0x166060: model 1217 NPC_PLAYER_00 / 1233 NPC_PLAYER_01, clip set
 * 14497 / 14255, scale 4096 / 3904). The same bodies are rf3NpcParam chars 310 / 311, which the costume list
 * offers (charmodel.c). Worn as a costume they show that character's own icons: the HUD face (face_PC00 4032 /
 * face_PC01 4033: the transform's default, and the status window's 0FC1h - 1 / + 0) and the minimap's
 * (4062 / 4063); the dialogue portrait follows by itself (EmotePortrait_ResolveSpriteRow +0x1D9E70 picks
 * row 0 / 1 by the player's model 1217 / 1233). 0 = not a main character's body. */
#define PC_MODEL_LEST  1217
#define PC_MODEL_FREY  1233
static __inline int pc_mc_hud_icon(int model) { return model == PC_MODEL_LEST ? 4032 : model == PC_MODEL_FREY ? 4033 : 0; }
static __inline int pc_mc_map_icon(int model) { return model == PC_MODEL_LEST ? 4062 : model == PC_MODEL_FREY ? 4063 : 0; }
static __inline int pc_mc_scale(int model)    { return model == PC_MODEL_FREY ? 3904 : 4096; }   /* char 311's own is 3686 */

/* rf4mp.ini [mp] gender: "lest" 0, "frey" 1 (any case, surrounding blanks ignored), anything else -1 = none */
static __inline int pc_gender_parse(const char *s)
{
    static const char *const names[2] = { "lest", "frey" };
    int g, k;
    if (!s) return -1;
    while (*s == ' ' || *s == '\t') s++;
    for (g = 0; g < 2; g++) {
        for (k = 0; names[g][k]; k++)
            if ((s[k] | 0x20) != names[g][k]) break;
        if (!names[g][k]) {
            const char *t = s + k;
            while (*t == ' ' || *t == '\t' || *t == '\r' || *t == '\n') t++;
            if (!*t) return g;
        }
    }
    return -1;
}

/* The gender (0 Lest, 1 Frey) this PC's player gets when its character is put in place (mp.c apply_self) or
 * changed in the panel: in the host's world a guest plays its own choice (pref 0 / 1); else its record's
 * (the payload's is_frey; -1 = a new character, which has none); else the player as the world loaded it
 * (cur). Outside the host's world (the host, solo, a guest playing its own save) the choice never applies,
 * so a save's own player keeps its gender. */
static __inline int pc_gender_target(int pref, int guestWorld, int record, int cur)
{
    if (guestWorld && (pref == 0 || pref == 1)) return pref;
    if (record == 0 || record == 1) return record;
    return cur;
}
