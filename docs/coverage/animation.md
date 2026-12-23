# Animation coverage: OpenRasa and RasaEdit

Audit of 2026-11-04. Game data: `E:\Games\Tabula Rasa 1.16.5.0 - Dev` (read only). Code: OpenRasa `84b3075`, RasaEdit
`5420702` (0.4.4). Survey scripts (not in the repository): session scratchpad `survey.py` (parses every .anm and .geo in the
archives), `pairs.py` (pairs models with the animations the game gives them), `pkg_accessories.txt` / `pkg_projectiles.txt`
(viewport_test `RASA_PKGSCAN=accessories|projectiles`).

RasaEdit is a frozen-world preview (user, 2026-11-04): play-time behaviour (sounds, attacks, one-shots on active objects) is
out of its scope. Status updated 2026-11-04 after the fixes; the per-row evidence below is from the audit.

Status words: **VERIFIED** (checked against the game or a game frame), **IMPLEMENTED-UNVERIFIED** (code follows the traced rule,
not compared with the game), **PARTIAL**, **MISSING**, **N/A** (not that program's job). Anything marked UNVERIFIED is a
hypothesis.

## Ranked gaps (most visible in game first)

| # | Gap | OpenRasa | RasaEdit | Evidence |
|---|---|---|---|---|
| 1 | DONE (OpenRasa 96e06e9, RasaEdit 0.4.5). **`anim` property in the comma form `"x.anm,y.mkr"` / `"x.anm,"` is ignored.** 411 property values on 405 models; 396 of them are the Logos stones (`arch_eloh_logos_*_v01.geo`, `arch_eloh_logos.anm,`): their "eloh energy glow" UV scroll (TexCoordTransform0-2, 3 s) and the bob of `Bone 01` / `Bone 02` / `logos energy` never play. Also prop_bane_camera_v01, prop_bane_spot_light_v01, both extraction chairs, Arieki lava / tar bubbles, arch_bane_weapon_dump_v01, arch_eloh_projector, arch_eloh_reliquary_escape_pod_v01, arch_eloh_logos_pcgamer_v01, npc_eloh_hologram_v01 (its logos bones). | MISSING | MISSING | VERIFIED in the exe: TRasa::SceneBody::PlayEmbeddedAnimations (retail 0x00816860) splits each value at the first `,` (animation, marker asset). Both projects' `objectAnimationFor` keep a value only when `assets_.exists(value)` (OpenRasa src/scene/SceneView.cpp:8829, RasaEdit src/SceneView.cpp:5637) |
| 2 | DONE (RasaEdit 0.4.6, OpenRasa 576633d). **TRLava material tracks are not applied.** 57 model / animation pairs (lava lakes 32 / 64 / 128 m, lava rivers, drop-offs, falls, Staal detention lava walls, arch_bane_exterior_foundry_v02, terra_arieki_gen_lava_straight_v01): 92 pieces with TexCoordTransform0-3 tracks - the lava does not flow. | MISSING | MISSING | `trDescription` (RasaEdit src/SceneView.cpp:258, OpenRasa :345) does not know trlava, so `trMaterial.active` stays false and `materialAnimated` is never set (RasaEdit :2253, OpenRasa :3139). TRLava's shader is not decoded (which transform feeds which map: UNVERIFIED) |
| 3 | DONE (OpenRasa 2e52329). **Script-played animations on STATIC map bodies are not drawn (OpenRasa).** Map usables are static bodies (gamemap.py SetStaticMode(True) around entity creation); usable.py `PlayAnimation` -> objectanimationmgr -> `body.PlayAnimation` on them. OpenRasa stores the layer (engine/EntityBody.cpp `playAnimation`) but only non-static bodies reach the scene (`entityBodiesInScene`, EntityBody.cpp:2915); static bodies go to `setStaticEntity` with transform / hue / particles only (engine/World.cpp `applyStaticBody`). `setMapUsableStates` exists but is never called. Affects every map usable with a state animation (596 usable-state pairs; e.g. the Bane articulated drill, consoles, dissection tables, conveyors). | MISSING (code path; not checked in a run) | IMPLEMENTED-UNVERIFIED via Rasa.NET's MapUsables table (`makePlacement`, :5130-5150); drill VERIFIED visually earlier | |
| 4 | DONE for RasaEdit's frozen view (0.4.13: the loop phase on the event's connection point; one-shot intro / end phases are play-time). **ACCY animation phases (RasaEdit).** Of 859 ACCY events: 540 intro only, 216 intro + loop, 94 loop only, 5 all three, 1 intro + end, 3 none. RasaEdit passes only the intro (`a.animation`) to `objectModelFor`; with no intro it falls back to the MESH's own `anim` property, which differs from the loop animation in 93 of the 94 loop-only events - control-point VFX (`arch_eloh_controlpoint_*_vfx_v01.geo`), Bane dropship bay, Eloh comms tower: static instead of animated; the 70 intro != loop events loop their intro. | IMPLEMENTED-UNVERIFIED (`addPackageEffects`, :5580-5587 accessoryPhases) | PARTIAL (`addPackageEffects`, :3510) | phases traced 2026-10-31 (CLAUDE.md "ACCY products' life cycle") |
| 5 | DONE. Traced: SceneBody::PlayEmbeddedAnimations BlendAnimationIn(anim, 0, 1.0, 0, loop) into the same AnimationBlender as script / state PlayAnimation, so they meet in its per-bone priority blend. OpenRasa does exactly that (embedded animations = the oldest layers of blendLayers); RasaEdit 0.4.24 merges them into a map usable's state model (shipped: only the fire pits' coals differ). **Embedded animations are not combined with script / state animations.** The game runs PlayEmbeddedAnimations for every SceneBody when its gfx body is set (SceneBody::SetGraphicsBody, retail 0x00816440 - VERIFIED call site) and scripts' PlayAnimation blends on top by track priority. OpenRasa script bodies use `modelFor(mesh, "%" + first script animation)` or the bare mesh (setScriptBodies, :9162-9170): a dynamic body's own `anim` property never plays. RasaEdit replaces the model with `"%" + first state pick` for map usables (:5144), ambient figures / teleporters / Kraftwerks (`setServerContent`, :6131), dropping the embedded animation. | MISSING | PARTIAL | Which dynamic classes have both: not counted (UNVERIFIED impact) |
| 6 | DONE (RasaEdit 0.4.12, OpenRasa c283f58). **Several `anim` properties on one model: only the last plays.** GetEmbeddedAnimations (retail 0x007ffb00) collects EVERY "anim" key (_stricmp) of every property group and each is BlendAnimationIn'd (weight 1, looping). 8 models have 2 distinct animations: sky_light_rays (clouds + light rays), sky_foreas/arieki_default_stars, sky_arieki_torden_mires_bane_mothership_v01 (mothership + dropships), terra_foreas_elohvale_waterfall_canyon (cliff emitter + waterfall), arch_eloh_corridor_room_messenger_machine_v01 (+ messmachine_floor), arch_brann_junkyard_entrance (+ terra_foreas_cavern_instance), arch_eloh_logos_pcgamer_v01. | MISSING | MISSING | both `objectAnimationFor` keep one value |
| 7 | DONE (RasaEdit 0.4.20). **State / idle sequences apply the FIRST pick's material tracks, on the global clock (RasaEdit).** The model is loaded as `"%" + picks.front()` (loadModel binds `uvTrack*` from that animation only) and `animatedUvTransforms` samples it at `fmod(lightTime, duration)`, while the bones follow the current pick. 6 steady-state families have more than one pick with EFCT tracks: prop_hum_hospitalbed_v01 (fast / med / slow monitor), prop_bane_console_monitor_camera_lg_broken (v01-v03), arch_hum_fort_wall_entrance_32m_v01_forcefield (blue / red), prop_brann_table_dissection_atta_v01, ambient_m_standing_tablet_v01, ambient_m_microscope_sitting_v01. | IMPLEMENTED-UNVERIFIED (blendLayers :4381 blends material per layer, case-insensitive) | PARTIAL | |
| 8 | RasaEdit: weapon idles on NPC weapons DONE (0.4.20); the rest (combat, attacks, reloads) is play-time - out of RasaEdit's scope. **Creature / NPC animation in the editor is the non-combat idle only.** No weapon idle (family 155 "Weapon Idle": 43 weapon mesh pairs, 17 with EFCT tracks), no accessory animations (PlayAccessoryAnimation), no gestures, no material tracks on avatar pieces (`"%"` + skeleton-mesh keys never set `model.animation`, loadModel :1660). | IMPLEMENTED-UNVERIFIED (scripts + EntityBody playAccessoryAnimation) | PARTIAL (by design: an editor view; weapon idles on NPC weapons and per-pick material tracks since 0.4.20) | |
| 9 | DONE in OpenRasa (e093a4e: each map entity's embedded animation starts when its model loads - PostLoad -> SetGraphicsBody; script bodies already per body). RasaEdit: out of scope (a frozen-world preview keeps one clock). **All instances of a model animate in phase.** Map objects' animations (bones and UV) run on one clock (`lightTime`) in both programs; the game blends each body's embedded animation in when that body's gfx body is set (streaming), so copies are out of phase. UNVERIFIED: BlendAnimationIn's start time is taken as "now" - not read. Visible on rows of identical signs, obelisks, conveyors, Logos. | MISSING (UNVERIFIED) | MISSING (UNVERIFIED) | |
| 10 | N/A (traced 0.4.23: no vertex or pixel shader of the Pal normal-map effects or TRHair declares TexCoordTransform - only their Overdraw / Complexity debug techniques do - so the ~36 models' Pal UV tracks do nothing in game; PalDiffMap's vsStaticNoLight does read TexCoordTransform0 and its tracks apply). Was: **Pal\* pieces with UV tracks are not animated.** | N/A | N/A | |
| 11 | DONE (RasaEdit 0.4.8, OpenRasa d968372). **TRDiffMapVertColorNoFog UV tracks (front-end backgrounds).** UI_FE_Login_Server_Select(_Wide), UI_FE_Char_Select(_Wide), UI_FE_Char_Create_Wide carry TexCoordTransform tracks on NoFog pieces; `trDescription`'s `is("trdiffmapvertcolor")` needs a '.' after the name, so "trdiffmapvertcolornofog.fx" is unknown -> not animated unless the piece is forward-lit. Visible on OpenRasa's login / character screens. | MISSING (UNVERIFIED: piece phase not checked) | MISSING in the Assets preview (UNVERIFIED) | |
| 12 | N/A (traced 0.4.17: every billboard vertex shader copies UV0, so the tracks do nothing in game either). **TRSphBillboard UV tracks** (vfx_enemy_halo_v01 / v02 via ACCY, 2 pairs) - billboards are expanded on the CPU without TexCoordTransform0. | MISSING | MISSING | |
| 13 | OpenRasa IMPLEMENTED-UNVERIFIED; RasaEdit: one-shots are play-time - out of scope for its frozen view. **One-shot object animations loop.** Map-object / accessory animations are always `fmod`-wrapped (RasaEdit `animatedPieceMatrices` :2725, `animatedUvTransforms` :2735). Embedded animations loop in the game too (VERIFIED, BlendAnimationIn loop 1), but state transitions (usabledata entries with a previous state) and ACCY intros / ends are one-shots. RasaEdit plays only steady states, so the visible case is ACCY intros (gap 4). | IMPLEMENTED-UNVERIFIED (layers' loop flag, ACCY phases, projectiles) | PARTIAL | |
| 14 | **Marker file from the `anim` property's second part.** The game passes the comma's second part as the marker asset (empty for `"x.anm,"`); the editors fire `<anim>.mkr` by name for object animations. Same file in the 9 named cases; for the 396 Logos (`"arch_eloh_logos.anm,"`) the game passes NO marker asset - irrelevant while gap 1 stands (and no arch_eloh_logos.mkr exists: UNVERIFIED). | n/a until 1 | n/a until 1 | |
| 15 | **Malformed "KEL" bone tracks** - 7 tracks in hp_hum_botany_extract_windup.anm and hp_hum_salvage_extract_idle.anm have an extra zero byte before `SKEL` (target reads as `\0KEL`); both projects skip them. What the exe's TRAK reader does with them is NOT traced (probably skipped or misread too). | as stored (skipped) | as stored (skipped) | low |

Fixed recently and checked in code: material tracks match GPCE groups ignoring case (126 case-only EFCT tracks, e.g. "LIGHTS"
vs "lights", "Screen" vs "screen") - OpenRasa 84b3075 (also script layers), RasaEdit 0.4.4; bone tracks fall back to a
case-insensitive match (`tr::findTrack`, external/trformats/trformats.cpp:2170; 295 direct + 952 skeleton-family case-only
tracks).

## 1. Track inventory over all .anm files

6,238 .anm in anim01 / anim02.glm; 2 are 68-byte stubs (creature_bane_lightbender_crouch_v02 / v03), 7 have no tracks.

| TRAK target | Tracks | Files | Key chunk | Handled |
|---|---|---|---|---|
| SKEL (bone) | 279,657 | 5,894 | see below | both (`tr::readAnimation`, skinning, rigid / static pieces, GPU skin) |
| EFCT (material) | 4,718 | 947 | KEUV only (106,229 keys, 32 bytes each) | both, TexCoordTransform0-3 (see 2) |
| MRPH (morph) | 71 | 4 | KEYF (pre-tag), 8-byte (value, time) keys | ignored by both. Files: arch_hum_wormhole_arm (lightning1-5), weapon_stalker_area_lightning (a-e), arch_bane_outpost_teslacoil_resolve (lightning_NOATTACH), creature_treeback_spawn_vfx_v01 (creature_treeback). Every shipped .geo has morph target count 0 (geofile.h survey), so nothing is morphable: moot unless the engine morphs by another route (UNVERIFIED) |
| `\0KEL` (misaligned SKEL) | 7 | 2 | KEYT | skipped (gap 15) |

The pre-tag fourcc before each TRAK equals its key chunk tag on every SKEL / EFCT track (0 mismatches); MRPH tracks are
pre-tagged KEYF, the misaligned ones KEYT.

| Bone key chunk | Tracks | Keys | Components |
|---|---|---|---|
| XKER | 185,768 | 9,750,807 | rotation (int16) |
| XKRT | 59,264 | 3,241,621 | rotation + translation (half) |
| KEYT | 19,711 | 125,810 | translation |
| XSRT | 13,517 | 607,050 | scale + rotation + translation |
| KEYS | 712 | 7,827 | scale |
| XKSR | 292 | 6,474 | scale + rotation |
| KEST | 148 | 4,867 | scale + translation |
| KSRT | 119 | 13,882 | all, float |
| KEYR | 72 | 1,696 | rotation |
| KERT | 31 | 3,700 | rotation + translation |
| KESR | 23 | 774 | scale + rotation |

All eleven are decoded by `tr::readAnimation` (unknown tags throw; none in the data). Missing components keep the bind value
(as the engine's per-kind GetStateAtAnimTime writes only its components - traced, CLAUDE.md).

## 2. EFCT parameters

| Parameter | Tracks | Files | Effects it drives (pieces matched in reachable pairs) |
|---|---|---|---|
| TexCoordTransform0 | 1,817 | 947 | TRAdditiveDiffMapDetMapDecMapVertColor 1,256, TRAdditiveAnisoSpec* 422, TRRefract 353, TRDiffMapDetMapDecMapVertColor 110, TRLava 92, TRWaterReflectRefract 80, TRAdditiveDiffMapVertColor 74, TRDiffMapDetMapVertColor 51, TRDiffMapVertColor 35, Pal\* 44, TRDiffMapVertColorNoFog 15, TRDiffMapDetGlossMapEnvMapDecMapVertColor 8, TRDiffMapDecMapVertColor 7, TRSphBillboard 2, TRDiffGlossMapEnvMapVertColor 2, TREmissive\* 1, TRDiffuseDiffMap 1 |
| TexCoordTransform1 | 1,602 | 892 | same families |
| TexCoordTransform2 | 1,262 | 804 | same families |
| TexCoordTransform3 | 37 | 33 | TRLava 91 pieces, TRWaterReflectRefract 80 pieces (the volume map) |

No other parameter name occurs: no colour, alpha, MatDiffuse or emissive tracks exist in the shipped data. Tracks naming a
transform the piece's effect does not declare (e.g. TexCoordTransform1 / 2 on Pal\*NormalGlossEnvGlowHue,
TRAdditiveDiffMapVertColor, TRAdditiveAnisoSpecMapDiffMapVertColor) have no target in the game either (the bind looks the
parameter up by name; UNVERIFIED that a missing parameter is silently skipped).

Handling: both bind tracks per piece by group (case-insensitive) into `uvTrack0..3` and apply them through
`animatedUvTransforms` (RasaEdit :2735, OpenRasa :3851) for aniso, refraction, TR deferred (known effects only), water
(TexCoordTransform3 only in water.hlsl) and forward-lit (Additive / Translucent phase) pieces; key -> matrix by
`tr::materialKeyTransform` (translation first, VERIFIED 2026-10-31 in tabula_rasa.9.trace). Not applied: TRLava, TRDiffMapVertColorNoFog,
TRDiffuseDiffMap (unless forward), TRSphBillboard, Pal\*, TREmissive sky pieces (the sky path uses only alpha / colour keys).

## 3. How animations reach models, and name matching

Pairs (model, animation) found: 3,116. Sources (a pair can have several):

| Source | Pairs | Notes |
|---|---|---|
| `anim` property (GBOD property groups, any id) | 1,515 | 1,613 values on 1,498 models: 1,110 plain and existing, 411 comma form with an existing first part (405 models), 92 plain naming a missing file (71 models, 46 names: e.g. the typo `arch_hum_fort_garage_v01anm`, `testdam03.anm` x10, `arch_hum_obj_sign_holo_mobile_v01.anm` x20). Group ids: 0 (760) or others (853; on npc_eloh_hologram_v01 the ids 63 / 64 equal the 'logos energy' bones' indices) |
| `anim` in piece USDA | 1,401 | copies of the GBOD value; the game reads the body's property groups (GetEmbeddedAnimations), USDA copies not needed |
| X.anm next to X.geo | 453 | 265 models have X.anm but no `anim` property: the game does NOT play these by name (only PlayEmbeddedAnimations / scripts; VERIFIED call path); both projects agree |
| usabledata.animation -> objectAnimationSpecification -> animationFamilyObject | 756 (596 checked) | 39 steady families have more than one pick, 6 with EFCT tracks (gap 7) |
| animationFamilyObject (all families) | 1,112 | busiest families: 277 Use Object - Inactive (165), 456 State 1 (122), 455 State 0 (104), 159, 165 Weapon Swing (50), 160, 617, 262, 155 Weapon Idle (43) |
| animationFamilyData (skeleton families) | 5,873 animation x skeleton | 5,819 checked against the union of each skeleton's meshes |
| ACCY (special-FX accessory) | 907 | intro / loop / end animations; 1 missing animation (flora_mycon_light_scrote_on_idle.anm), 1 missing mesh |
| PROJ (projectile) | 157 | animation + loop animation |

Name matching (tracks of reachable pairs):

| | Exact | Case-only | No target |
|---|---|---|---|
| SKEL, direct pairs | 20,945 | 295 | 3,011 |
| EFCT, direct pairs | 6,401 | 126 | 1,353 |
| SKEL, skeleton families | 294,132 | 952 | 12,080 |
| EFCT, skeleton families | 163 | 0 | 66 |

- Case-only: handled by both (bones: `findTrack` fallback; groups: lower-case compare). Examples: EFCT "LIGHTS" vs 'lights'
  (arch_hum_fort_garage_v01, hp_thrax_pistol_laser_projectile, prop_hum_wormhole_v02_on), "LASERS" vs 'lasers' (Bane enslaver
  cell / Brann cage doors), "Screen" vs 'screen' (item_keypass_bane_gen), "Glass" (prop_bane_plans); SKEL "bone 02" vs
  'Bone 02' (Logos), CTRL_world vs CTRL_World (hologram).
- No target: authored leftovers, undriven in the game as well (the engine binds by group id / bone name only). 9 EFCT tracks
  name a piece NAME not a group ('sign' on prop_hum_sign_holo_pvp_choose) - also undriven in the game. Skeleton-family EFCT
  "no target" tracks are on prop / weapon groups ('Screen Map', 'fx', 'Glow') played on the body - they would drive held props
  in the game only if the engine binds a body animation's EFCT tracks to accessory pieces (UNVERIFIED; effUVAnimTarget binding
  scope not traced).

## 4. Track flags (priority)

- SKEL flags seen: 0 (35,566), 35 (55,012), 80 (20,610), 90 (20,421), 50 (18,555), 95 (17,189), 65 (14,598), 85 (10,206), 20,
  27, 25, 7, 9, 5, 26, 86, 55, 49, 89, 10, 100, 30, 44, 38, 19, 17, 40, 99, 42, 52, 60, 91, 93, 15, 45, 36, 88, 97, 53, 94, 70,
  2, 3, 75, 83, 84, 32, 29, 39, 22, 92, 1, 64, 82 (55 distinct values, 0..100).
- EFCT flags: 0 on all 4,718 tracks.
- Meaning VERIFIED (CLAUDE.md "Animation (.anm)", 2026-10-25): the per-bone blend priority of anmPriorityBlendController.
  OpenRasa blends script layers by it (`poseScriptLayers` / `blendLayers` :4381; material tracks as one group, UNVERIFIED);
  RasaEdit plays one animation per body, so priorities never meet (relevant once gaps 5 / 6 are fixed).

## 5. Feature matrix

| Feature | OpenRasa | RasaEdit | Code |
|---|---|---|---|
| Bone tracks, all 11 key kinds, bind for missing components | VERIFIED (hologram / figures vs traces) | VERIFIED | trformats `readAnimation`, `skinMatrices` |
| Bone names ignoring case | IMPLEMENTED-UNVERIFIED | IMPLEMENTED-UNVERIFIED | `tr::findTrack`; OpenRasa `blendLayers` trackFor (:4413) |
| GPU skinning of blended pieces, rigid / static pieces on bones | VERIFIED | VERIFIED | `setPieceSkin`, `animatedPieceMatrices` |
| Contact-point lights / sockets following bones | IMPLEMENTED-UNVERIFIED | IMPLEMENTED-UNVERIFIED | `Model::lightBones`, `contactFrame` |
| EFCT TexCoordTransform0-2 on aniso / additive / refract / TR / forward pieces | VERIFIED (waypoint column, holo sign, hologram) | VERIFIED | `animatedUvTransforms` |
| EFCT TexCoordTransform3 (water volume map) | IMPLEMENTED-UNVERIFIED | IMPLEMENTED-UNVERIFIED | `m.transform[6..7]` (RasaEdit :4011, OpenRasa :6055) |
| EFCT on TRLava / NoFog / billboards / Pal | TRLava, NoFog DONE; billboards and Pal normal-map / TRHair N/A (no-op in game, gap 10); PalDiffMap applied | the same | |
| EFCT groups ignoring case | IMPLEMENTED-UNVERIFIED (84b3075) | IMPLEMENTED-UNVERIFIED (0.4.4) | RasaEdit :2246, OpenRasa :3132 |
| MRPH morph tracks | ignored (moot: no morph targets) | ignored (moot) | |
| Model `anim` property, plain value | VERIFIED (holo signs, obelisks) | VERIFIED | `objectAnimationFor` |
| `anim` comma form / several values | IMPLEMENTED-UNVERIFIED (gaps 1, 6 done) | IMPLEMENTED-UNVERIFIED | |
| Embedded animation + script / state animation together | MISSING (gap 5) | PARTIAL | |
| Map usables' state animations (static bodies) | IMPLEMENTED-UNVERIFIED (gap 3 done) | IMPLEMENTED (Rasa.NET table; drill observed in game) | RasaEdit `makePlacement` |
| Server objects' state animations (ambient figures, teleporters, Kraftwerks) | via scripts on dynamic bodies, IMPLEMENTED-UNVERIFIED | IMPLEMENTED-UNVERIFIED (0.4.4) | RasaEdit `setServerContent` :6131 |
| Weighted pick sequences (types 1-5, delays) | via objectanimationmgr.py (the client's own) | IMPLEMENTED-UNVERIFIED, own random stream | RasaEdit `sequenceStep` :3327 |
| Material tracks of every pick | IMPLEMENTED-UNVERIFIED | IMPLEMENTED-UNVERIFIED (gap 7 done, 0.4.20) | |
| Skeleton families (creatures / players) | via characteranimationmgr.py, priority blend | family 1 idle + weapon idle (0.4.20); the rest play-time, out of scope (gap 8) | |
| Accessory animations (PlayAccessoryAnimation: weapon idle / reload / resolve) | IMPLEMENTED (checked by log) | weapon idle only (0.4.20); others play-time, out of scope | OpenRasa engine/EntityBody.cpp `playAccessoryAnimation` |
| ACCY intro / loop / end phases, follow flag | IMPLEMENTED-UNVERIFIED | loop phase on the connection point (gap 4, 0.4.13) | OpenRasa :5585, RasaEdit :3510 |
| ACCY / animation markers (.mkr) into packages | IMPLEMENTED-UNVERIFIED | IMPLEMENTED for object animations (firing range VERIFIED in game) | |
| Projectile animation + loop, 0.25 s blends | IMPLEMENTED-UNVERIFIED (e515f4d) | N/A | OpenRasa :8006 |
| Track priority blending (flags) | IMPLEMENTED (trace-derived) | N/A (one animation per body) | |
| Per-body animation start time | MISSING (UNVERIFIED, gap 9) | MISSING (UNVERIFIED) | |
| ScaleAnimation / SkipAnimationTo / Pause | IMPLEMENTED-UNVERIFIED | N/A | OpenRasa EntityBody.cpp |
| Avatar parts posed on the base skeleton | VERIFIED | VERIFIED | |
| Sky layer models' animations | IMPLEMENTED (dropships checked against trace) | IMPLEMENTED | `queueSky` |

## 6. Data quirks seen (no code action)

- 92 `anim` values name files that do not exist (the game gets nothing either).
- 484 pairs overall name a missing animation (mostly the above), 8 a missing mesh (`_test1.geo`, prop_wardenbot_keycard_scanner_v02,
  flora_mycon_light_scrote, hp_hum_staff_epic_v01, hp_mutalis_staff_projectile_v01, prop_destroyable_floor_tile_destroyed).
- Missing family animations: hp_hum_salvage_extract_reload, hp_hum_rocketlauncher_physical_medium_draw / stow_v01,
  f_ambient_lying_injured_bed_uncovered_v01, ambient_forean_f_sick_lying_back_v01.
