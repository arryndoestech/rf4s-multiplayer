# HUD: name tags, player list, toasts (hud.cpp)

Status 2026-10-20:
- Written and integrated (mp.c `hud_frame`, M_NAME / M_VITALS).
- First in-game debug run (`mode=local`) showed x mirrored. That is fixed (see "The GPU path, and the
  x mirror") and compiles clean.
- **Not yet re-tested.** About 14 logical px of y is still unexplained (`feet_offset=`).

## What it draws

All drawing goes to ImGui's **background draw list** from `overlay.cpp`'s `SDL_GL_SwapWindow` hook.
There are no ImGui windows, so the HUD never takes input. When the F9 panel is closed, the hook only
starts an ImGui frame if `hud_wants_frame()` returns 1. That check is a handful of memory reads: is
there a toast, a known player, and the field visible? If not, the hook just calls the original.

- **Name tags** (option `show_names`, "Show names above the other players", on by default; they also
  need `show_players`). Each other player's name is drawn above its puppet in that player's colour,
  with a small HP bar under it once vitals have arrived.
- **Player list** (option `show_player_list`, "Show player list", on by default). It sits top-left
  under the HP panel, at logical (6, 62) on the 240-high game image (`hud_list_x` / `hud_list_y` move
  it). Each row shows a coloured dot, the name, and where that player is: "here", the map name,
  "elsewhere" if map names are off, "at the title", or "..." when no vitals arrived for 5 s. Below
  each row are an HP bar and an RP bar.
- **Toasts.** `hud_toast("...")` / `hud_toastf(fmt, ...)` show one line for 4 s (fading over the
  last 0.6 s), centred near the top of the game image, at most 4 at once. Toasts show in every game
  state, including menus and the title. Call them on the game thread; a critical section keeps them
  safe from other threads anyway. `events.c` already declares `hud_toast` and falls back to the
  game's instant message when nothing defines it. hud.cpp defines it (`extern "C"`), so it takes over.
- **Hidden** (tags and list, not toasts) while any of these hold:
  - `g_globalGameStateFlags & 0x401000`: no world;
  - `GSF_FADE`, `GSF_ARRIVING`, or `GSF_FIELD_MENU` (0x800) is set;
  - `g_currentScene != NULL`;
  - `g_currentMapTask` or `g_currentCameraSettings` is NULL;
  - this PC's player has `ActorInner +0x758 & 0x40108` (menu, talk, event input lock).
- **Debug** (`hud_debug=1` in `[mp]`, or env `RF4MP_HUD_DEBUG=1`):
  - a magenta rectangle shows the assumed game image;
  - a red cross marks your own player's projected feet;
  - a yellow circle marks the tag anchor above your head;
  - a green plus marks the centre of the assumed game image;
  - every 5 s the log gets the actor position, node position, window position, rectangle, aspect, and
    the view and projection matrices.

## World -> screen (the projection), with evidence

**Camera.** `g_currentCameraSettings` (+0xE6E8E8) is the top-screen `GfxCTR` look-at camera.
`sub_4CD910` (+0x1AD910) builds its matrices every frame from
`Renderer_BeginFrameSetupDualScreenDrawLists` (+0x246140):

- **cam +752: view.** 12 floats, read as 4 rows of 3 (x axis, y axis, z axis, translation):
  `v = p.x*V[0..2] + p.y*V[3..5] + p.z*V[6..8] + V[9..11]`.
- **cam +800: inverse view.**
- **cam +848: projection.** 16 floats, row-vector convention:
  `clip_j = v.x*P[j] + v.y*P[4+j] + v.z*P[8+j] + P[12+j]`.

The layout is taken from the game's own use, not guessed. The debug readout at **+0x8BB20** (the
"Player Y/Z/D" DebugText line) projects the player's model node translation (`model +80..+88`)
through exactly these two matrices:
- view: it uses +752/+764/+776/+788 for x, +756/+768/+780/+792 for y, and +760/+772/+784/+796 for z;
- projection: it uses P[2], P[6], P[10], P[14] for clip z and P[3], P[7], P[11], P[15] for clip w,
  then computes `z/w*0.5+0.5`.

hud.cpp does the same and also computes clip x (P[0], P[4], P[8], P[12]) and clip y
(P[1], P[5], P[9], P[13]).

**The GPU path, and the x mirror** (fixed 2026-10-20 after the first in-game debug run, which showed
x mirrored around the image centre):
- `Render_GatherViewProjMatricesToUniforms` (+0x1BA1C0) fills the 160-byte "View" uniform block
  from the same camera: `projMtx` row j = (P[j], P[4+j], P[8+j], P[12+j]), `cameraMtx` row j =
  (V[j], V[3+j], V[6+j], V[9+j]). It is called by `sub_4D91D0` from the top-screen render pass
  (+0x2462E0), where `g_sceneViewManager` = the pass state, whose camera is
  `g_currentCameraSettings`.
- The model shaders (`Bundle\bundleMuteki\mtk_body_v.glsl`, `mtk_item_v.glsl`, ...) compute
  `pos_v = cameraMtx . (p,1)` and `clip = projMtx . pos_v`, which is the same convention as above.
  They then apply `Rf4PolygonOffsetSetPosZ` (`rf4lib.glsl.inc`):
  `_pos = vec4(-_pos.x, _pos.y, <depth>, _pos.w)`. **The PC shaders negate clip x.**
- They do this because the camera basis is mirrored. `LookAtTargetViewUpdater` (+0x1ADC60) builds
  `x = z × up`, not `up × z`, so the logged V = diag(-1, -1, -1), t = (0, 0, -1500) has x pointing to
  world -X.
- So `ndc.x = -clip.x / clip.w` and `ndc.y = clip.y / clip.w`. hud.cpp's `project()` now negates x.

**Still open: about 14 logical px of y.** In "Your Room" the red cross sat about 100 window px
(≈ 14.5 logical px, ≈ 15 render units) above the visible feet. The camera cannot produce that:
- P[8] / P[9] are zeroed by the frustum builder, so there is no lens shift;
- V is axis-aligned, with the eye straight over node y = 0 (the logged node y was 0.00), so a node
  at y = 0 projects onto the image's vertical centre.

That leaves two explanations:
- (a) the model's visible feet sit below its node origin;
- (b) the game image is not vertically centred in the window the way the fit assumes.

To tell them apart, the debug overlay now draws a green plus at the assumed image centre, and the
log gets the camera state, the map-scroll tile, the actor tile/depth and the node rotation/scale.
`feet_offset=` (render units, + is down, default 0) shifts the projected feet point and therefore
the tags.

**Projection type.** `GfxCTR_CreateLookAtCamera` (+0x2465E0) creates a
`GfxCTR::FrustumProjectionUpdater` with these values:

| Parameter | Value |
|---|---|
| near | 1.0 |
| far | 320000 |
| frustum height at the near plane | 0.12 |
| aspect | 1.6667 (5:3) |
| up vector (view updater) | (0, -1, 0) |

Its builder (+0x1AE170) writes:
- `P[0] = 2n/w`
- `P[5] = 2n/h`
- `P[10] = -1/(f-n)`
- `P[11] = -1`
- `P[14] = -n/(f-n)`

So `w_clip = -v.z`, there is no 90-degree 3DS rotation (P[1] = P[4] = 0), and NDC +y is the top of
the screen. The creation defaults give 400 x 240 at distance 2000. At runtime the logged P was
7.5 / 12.5, i.e. 400 x 240 at distance 1500, which matches the logged eye distance of 1500.

**Which point to project.** The actor's scene node translation: node = `actor +0x18` (the same object
as `actor +0x20`, the model, for players; `Player_CreatePlayerActorTask` stores one pointer into
both), translation at node +80. `Actor_SyncSceneNodeTransformAndAnim` (+0xA0F60) writes it every
tick, and for puppets puppet.c calls the same function:
- `x = (actor x + ((tile_x - map work[11]) << 12)) / 4096`
- `y = (actor y + height_off_z + ((tile_y - map work[12]) << 12)) / 4096`
- `z = (pos_z + 307200) / 4096`

**Units.** Render units equal actor Q12 / 4096, minus the map-origin tile. Height (`+0x50`, negative
is up) is folded into y, so **up on screen is -y**. Damage numbers use the same space: their sprite
position is `(x >> 12) - work[11], (y >> 12) - work[12] - rise` (+0xC5B20).

The tag anchor is `node.y - tag_height * node.scale.y`. `tag_height` defaults to 42 render units and
can be set in the ini. **The 42 is an estimate**: the model height is not read from the model.

**NDC -> window.** In the single-screen layout `Application_RenderScene` (+0x3E9BD0) gives
`mainScreen` the whole window. hud.cpp fits a rectangle of the frustum's aspect (`P[5]/P[0]`, which
is 5:3 unless the game changes it) into the client area, centred, so a 16:9 window gets side bars.
`hud_fit=stretch` uses the whole client area instead. **This fit is the one unverified step**: how
the 400x240 image is placed in the window was not traced end to end. The debug overlay exists to
check it.

`hud_draw` runs inside the swap hook, after the frame rendered. At that point the node translations
(post-tick) and the matrices (draw-list setup) are the ones this frame was drawn with.

## Player names

**Live buffer.** `g_playerNameBuffer` (+0xE94E60) is 19 bytes, UTF-8, NUL-terminated.
`Save_GetPlayerNameOrDefault` (+0x89A30) returns it, and fills in "Lest" / "Frey" (or the kana
defaults in CJK locales) when it is empty.

Readers (all 14 callers checked):
- `Text_PostProcessControlCodes`, the `＠ヒーロー＠` / `＠キャラ0＠` tokens: dialogue substitution;
- `Dialogue_LoadAndShowText`, `Npc_GetDisplayName`, `Calendar_RefreshDayDisplay`;
- script op 631 `RollSeededHashByMode16`, mode 0: a byte-sum hash of the name;
- `Save_UserSlot_Init`: writes the name into the slot metadata row on save;
- `rf3BackupLoadDataApply`: restores the buffer **from** the metadata row on every slot load;
- new-game paths: `TitleCharSelect_Tick`, `Game_BeginNewGame`,
  `Script_VMOp_SetPlayerCharacterLestOrFrey`.

`g_sys_spousePlayerNames` (+0xE72330) is read only by `TitleCharSelect_Tick`.

**Metadata.** `g_saveSlotMetadata` +0xE70990: 164-byte rows, `player_name` at row +0x14, `char[19]`.

**Swapping the name on the guest is safe.**
- No state-sync region covers +0xE94E60. The nearest are `inventory_flags` +0xE94F76 and
  `daily_seed` +0xE94F98.
- The sidecar does not carry the name.
- The only write-back is the guest's own save into its replica copy of the host's folder.

Two side effects:
- Op 631 mode 0 gives a different roll on the guest's PC (a name-keyed choice in the guest's own
  dialogue);
- the replica metadata row shows the guest's name after the guest saves.

`hud_apply_local_name()` puts only printable ASCII into the game buffer: it drops `@` (the ASCII
form of the text escape), `%` and `\`, and keeps at most 18 bytes. The game font is not known to
cover anything else. The HUD and the network keep the full UTF-8 name. `hud_tick` re-applies it
whenever the buffer differs, because a slot load restores the host's name.

**Where each PC's own name comes from:**
- **Guest:** `[mp] name=` in rf4mp.ini, read as UTF-16 so non-ASCII survives. Env `RF4MP_NAME`
  overrides it. The default is the Windows user name (`%USERNAME%`).
- **Host and local:** the live buffer (its own save). Before a world is loaded, the configured name.

## Map names

Each name is loaded through the game's own call, as the minimap does
(`Minimap_BuildLocationNameLabel` +0x138DB0): `Text_LoadStringFromArchive(&buf, 15185, room + 1)`
(+0x232290), copied, then `Memory_Free(0, buf.ptr)` (+0x1B1410, a deferred free that drains at the
end of the render frame).

Limits on when it runs:
- in `hud_tick` only;
- in the field only;
- at most one lookup per tick;
- each room id once, cached for the session.

Both functions' first 12 bytes are checked first, and a fault turns map names off. Then the list
shows "here" / "elsewhere".

Clean-up: text from a fullwidth `＠` token onward is cut, and an empty name or one starting with `_`
(the minimap hides those) falls back to "map N". `room` is `g_currentRoomId`, the base room id
(+0x9EC578), the same index the minimap's table uses.

## Vitals

`hud_capture_vitals` reads `g_playerActor[0]->stats` (actor +0x130):

| Field | Offset | Note |
|---|---|---|
| HP | +0 | |
| RP | +4 | Q12, so `>> 12` |
| HP max | +8 | |
| RP max | +12 | plain units: `Script_VMOp_RestorePlayerRPFull` heals `4096 * stats->rp_max` |

It also records `g_currentRoomId` and in-field.

## Messages to add to proto.h (bump PROTO to 7)

Type numbers already taken: 1..10 (proto.h), 16..19 (locks.h), 20..22 (events.h).

```c
enum { /* ..., M_PVP_RESULT, */ M_NAME = 11, M_VITALS = 12 };

#pragma pack(push, 1)
/* reliable: on join, on change, and every ~5 s. A guest sends to the host; the host relays with
 * from = sender. name is UTF-8, NUL-terminated (HUD_NAME_BYTES). */
typedef struct { uint8_t type, from; char name[24]; } MsgName;                     /* 26 B */
/* unreliable, every 30 frames, also at the title (room 0xFFFF). Same routing as MsgPlayer. */
typedef struct { uint8_t type, from; uint16_t room; int32_t hp, hp_max, rp, rp_max;
                 uint8_t in_field, reserved[3]; } MsgVitals;                         /* 24 B */
#pragma pack(pop)
```

## Edits for mp.c (not made; mp.c is yours)

```c
#include "hud.h"

/* mp_init, right after options_load(path, ...): */
hud_init(path, cfg.mode == MODE_GUEST);
if (cfg.mode == MODE_GUEST) hud_apply_local_name(hud_local_name());

/* tick_hook, after local_frame()/session_frame() (any mode but off): */
hud_tick();

/* session_frame, after pump_network(): names and vitals */
{
    static uint32_t lastName;
    char nm[HUD_NAME_BYTES];
    int changed = hud_poll_local_name(nm);
    if (s_netUp && (changed || s_tick - lastName >= 300)) {
        MsgName m; memset(&m, 0, sizeof m);
        m.type = M_NAME; m.from = (uint8_t)s_me; memcpy(m.name, nm, sizeof m.name);
        lastName = s_tick;
        if (cfg.mode == MODE_HOST) {
            for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 1, &m, sizeof m);
            /* also the other guests' names, so a late joiner learns everyone */
            for (j = 1; j < MAX_PEERS; j++) if (s_peer[j].connected && hud_player_name(j)[0]) {
                MsgName o; memset(&o, 0, sizeof o); o.type = M_NAME; o.from = (uint8_t)j;
                strncpy(o.name, hud_player_name(j), sizeof o.name - 1);
                for (i = 1; i < MAX_PEERS; i++) if (i != j && s_peer[i].connected) send_to(i, 1, &o, sizeof o);
            }
        } else send_to(0, 1, &m, sizeof m);
    }
    if (s_netUp && s_tick % 30 == 0) {
        HudVitals v; MsgVitals m; memset(&m, 0, sizeof m);
        hud_capture_vitals(&v);
        m.type = M_VITALS; m.from = (uint8_t)s_me; m.room = v.room;
        m.hp = v.hp; m.hp_max = v.hp_max; m.rp = v.rp; m.rp_max = v.rp_max; m.in_field = v.in_field;
        if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 0, &m, sizeof m); }
        else send_to(0, 0, &m, sizeof m);
    }
}

/* handle_msg */
case M_NAME:
    if (len >= (int)sizeof(MsgName)) {
        MsgName *m = (MsgName *)msg;
        int from = cfg.mode == MODE_HOST ? peer : m->from, i;
        if (from < 0 || from >= MAX_PEERS || from == s_me) break;
        m->name[sizeof m->name - 1] = 0;
        if (strcmp(hud_player_name(from), m->name)) hud_toastf("%s is Player %d", m->name, from + 1);
        hud_set_player(from, puppet_slot(from), m->name);
        if (cfg.mode == MODE_HOST) { m->from = (uint8_t)peer; for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].connected) send_to(i, 1, m, len); }
    }
    break;
case M_VITALS:
    if (len >= (int)sizeof(MsgVitals)) {
        MsgVitals *m = (MsgVitals *)msg;
        int from = cfg.mode == MODE_HOST ? peer : m->from, i;
        HudVitals v;
        if (from < 0 || from >= MAX_PEERS || from == s_me) break;
        v.hp = m->hp; v.hp_max = m->hp_max; v.rp = m->rp; v.rp_max = m->rp_max; v.room = m->room; v.in_field = m->in_field;
        hud_set_player(from, puppet_slot(from), NULL);
        hud_set_vitals(from, &v);
        if (cfg.mode == MODE_HOST) { m->from = (uint8_t)peer; for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].connected) send_to(i, 0, m, len); }
    }
    break;

/* pump_network: CONNECT (host)   */ hud_toastf("Player %d joined", i + 1);
/*               DISCONNECT       */ hud_player_left(i); hud_toastf("%s left", ...name or "Player N");
/* guest, host gone (i == 0)      */ for (j = 0; j < MAX_PEERS; j++) hud_player_left(j); hud_toast("The host left - you continue alone");
/* Shift+F10                      */ same as host gone.
```

Toast ideas for the other files:
- locks.c, refusal: `hud_toastf("%s is using this box", hud_player_name(holder))`;
- sleep.c: `hud_toast("Waiting for everyone to go to bed")` once per night when this player lies down
  first;
- events.c: already calls `hud_toast`.

**rf4s.h additions** (hud.cpp keeps local `HUD_` copies until then). Several of these were in rf4s.h
before c6ae305 dropped the lockstep camera block:

```c
#define RVA_g_currentCameraSettings  0xE6E8E8  /* GfxCTR top-screen camera */
#define CAM3D_VIEW_MATS              752       /* view 4x3, then inverse view at +800 */
#define CAM3D_PROJ                   848       /* 4x4 projection */
#define RVA_g_playerNameBuffer       0xE94E60  /* char[19] UTF-8 */
#define RVA_Text_LoadStringFromArchive 0x232290
#define RVA_Memory_Free              0x1B1410
#define INNER_ACTION_FLAGS           0x758     /* & 0x40108: menu / talk / event */
```

build.bat: add `src\hud.cpp` after `src\overlay.cpp` on the second `cl` line.

## Test first: mode=local

`mode=local` echoes your own player as puppet 1, 30 frames late and 32 units to the right.

rf4mp.ini:

```ini
[mp]
mode=local
name=Tester
hud_debug=1
```

Add to mp.c `local_frame`, after `puppet_tick();`:

```c
if (ready && options_get(OPT_SHOW_PLAYERS)) {
    static int named;
    if (!named) { hud_set_player(1, 1, "Echo"); hud_toast("Local test: your echo is Player 2"); named = 1; }
    if (s_tick % 30 == 0) { HudVitals v; hud_capture_vitals(&v); hud_set_vitals(1, &v); }
}
```

Then, in order:

1. **The red cross sits on your own player's feet.** The yellow circle should be just above the
   head. Read the log line `hud debug: ... -> win x y` against a screenshot. If the cross is off:
   - off by a factor that grows with the distance from the centre: the window fit is wrong (try
     `hud_fit=stretch`, then report the window size and the screenshot);
   - mirrored vertically: the NDC y sign;
   - off by a constant: the node is not where the model draws (log the `node` vs `actor` numbers).
2. **"Echo" floats over the echo**, 32 units to your right, with an HP bar. Tune `tag_height=` if it
   sits in the hair or too high.
3. **The player list** shows Echo, "here", and HP/RP bars. Take damage: the echo's bar follows within
   0.5 s.
4. **Hiding.** Open the bag (0x800): tags and list go. Talk to an NPC (input lock): they go. Walk
   through a door (fade): they go and come back. The toast stays on top of everything.
5. **Toggles.** F9: "Show names above the other players" and "Show player list" toggle live. With
   both off and no toast, the swap hook skips ImGui again; check that the frame time is as before.
6. **Map names.** Put `hud_set_vitals` on a fake room in local mode, for example `v.room = 1`. The
   list shows that location's name. The first lookup happens in the field; a "map names off" line in
   the log means the code-byte check failed.
7. **Guest name** (two-PC test only; never on real saves): on the guest, NPC dialogue that uses the
   player name says the guest's `name=`, and the log shows
   `hud: player name buffer "Host" -> "Guest"` after the slot load.

## Not verified / open

- **Window fit.** 5:3, centred, is the assumption. If the game widens its frustum for 16:9, `P[5]/P[0]`
  follows automatically.
- **`tag_height` 42** is an estimate.
- **Fonts.** ImGui uses Segoe UI with the default Latin-1 glyph range, so names in other scripts show
  `?` in the HUD (the game buffer gets the ASCII subset only).
- **Off-screen players.** Puppets far off-screen get no edge arrow; the game culls actors outside
  ±200 x ±120 anyway.
