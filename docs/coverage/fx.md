# Special-FX coverage: packages (.pkg) and particle systems (.pfx)

Audit of 2026-11-04. Code: OpenRasa `84b3075`, RasaEdit `5420702` (both use the same `external/trformats`, byte-identical
`particles.h`; `ParticleSim.cpp` / `Beams.cpp` are the same code in both). Data: `E:\Games\Tabula Rasa 1.16.5.0 - Dev`
(`data\specialfx.glm` 2,637 packages, `data\particles.glm` 2,097 systems).

Sources of the counts: `viewport_test` `RASA_PKGSCAN=1` and `RASA_PFXSCAN=all`, plus two read-only survey scripts written for this
audit (`fxsurvey.py`, `fxsurvey2.py` in the session scratchpad: they read the .glm directories, walk the SFXP event chunks and byte-scan
the .pfx files for validated chunk headers - tag, size, version, reserved 0). The byte scan can over-count a few rare old versions; the
SLIT / PROJ field reads consumed every event exactly.

Status keys: **VERIFIED** (CLAUDE.md records a check against the game, a trace or a game clip), **IMPL-UNVERIFIED** (implemented from
the decompile, not compared with the game), **PARTIAL**, **MISSING**, **N/A** (no shipped use, or not meaningful for that program).
RasaEdit only plays use-state packages of map usables / server objects / Kraftwerks and the Assets preview: those packages have no
target list, so target-driven events (BEAM, PFXT, PROJ, PFX/PFXP/PFXS on targets) are N/A there by the engine's own rule.

## Ranked gap list (most visible in game first)

Status updated 2026-11-04 after the fixes. RasaEdit is a frozen-world preview (user, 2026-11-04): play-time effects (sounds, attacks, player-hit filters) are out of its scope.

Ranking is a judgement of visibility (UNVERIFIED as a ranking): how often the event fires in normal play and how much of the screen it
changes.

| # | Gap | Program | Shipped uses | Notes |
|---|---|---|---|---|
| 1 | DONE (OpenRasa 9cf15b0; RasaEdit N/A: editor camera). `CAM!` camera shake from packages not played | OpenRasa | 246 events in 199 packages (explosions, foundry / tank / drill destruction, ability resolves); 98 on Start, 24 on marker 14 (projectile arrival) | Event not parsed (18-byte payload, layout NOT traced). `UserController.ShakeCamera` exists (Player.cpp:1021) but nothing in the package path calls it. |
| 2 | DONE (OpenRasa 9d7db79; RasaEdit: attack / weapon trails are play-time, out of scope). `ACTR` tracers on bodies not drawn | OpenRasa (RasaEdit too) | 174 events in 108 packages; only 24 sit in projectile animation / loop packages | OpenRasa draws tracers only for projectiles' animation packages (SceneView.cpp:8029, 8408, marker 0, target 0). Weapon swipes, Arieki claws, grenade trails (150 events) are never drawn. |
| 3 | DONE (OpenRasa b6b06e2). Projectile animation / loop packages: only their tracers are made | OpenRasa | those packages hold PFXA 28, SLIT 42, TIME 16, SND 2 (besides ACTR 82); 42 PROJ name an animation package, 45 a loop package | The glow lights and particle trails that ride on projectiles are missing (SceneView.cpp:7976 "animation / loop-animation / arrival packages are not made" - only tracers are taken). |
| 4 | DONE (OpenRasa 0716f55; parsed in trformats; RasaEdit N/A: a player-hit screen effect). `SCRF` screen effect not parsed | both | 4 events: flashbang delay, stun game effect, magnesium flash, lightbender quills | Full-screen effect on the local player; payload 214 / 286 bytes, NOT decoded. Class name not traced (SfxManager factory list names the tag only). |
| 5 | N/A (traced: OPAC is a no-op in retail - deprecated, only logs). `OPAC` opacity event not parsed | both | 9 events (v2) in teleport_lightbridge_pre / _arrival / _departure, teleport_advlauncher_pre, creature_birth_dropship, thrax_transport(_out) | Distinct from AOPC (SfxOpacityEvent vs SfxAnimateOpacityEvent). 18-byte payload NOT decoded. Lightbridge teleports and transports pop instead of fading (UNVERIFIED that they fade). |
| 6 | DONE (RasaEdit 0.4.18, OpenRasa f029220). `AOPC` on accessories / other targets / nested packages dropped | both | 253 events; v3 byte (+ 0x10) = 11 in 57 events (HPS_Right_Hand: fade the held weapon), 62 / 66 once each; target 1 in 5 | `addPackageEffects` keeps only `target == 0` on the body itself and ignores the v3 byte (OpenRasa SceneView.cpp:5475, RasaEdit 3481). The + 0x10 byte reads like an accessory selector - UNVERIFIED (particles.h: "NOT traced"). |
| 7 | DONE (OpenRasa bdba809). Projectile velocity override not applied | OpenRasa | every `AttachFXPackageWithVelocity` caller | SceneView.cpp:7975 (UNVERIFIED-marked). Projectile flight time uses the event's velocity only. |
| 8 | DONE (RasaEdit 0.4.15, OpenRasa 436a7f5: ShadowQuality, RenderMode as the engine's enum; ShadowBiasPercent traced dead - no light class has it). SLIT `ShadowQuality` / `ShadowBiasPercent` / `RenderMode` 2 not applied | both | ShadowQuality 1 in 12 events, 2 in 1; bias 0.1 in all 1,112; RenderMode 2 in 3 (1 in 950, absent in 159 pre-v5) | `considerStateLight` (OpenRasa SceneView.cpp:906-958, RasaEdit 796-822) sets kind, curves, globe, CastsShadows, IsStatic false, position, orientation; leaves PlacedLight defaults for the rest (shadowQuality 0 -> 128 maps; renderMode 1). Pre-v5 lights' RenderMode default is the editor's, UNVERIFIED. |
| 9 | DONE (RasaEdit 0.4.19, OpenRasa 2cac679: v7 bodyScale, v8 minRelevance; phase marker sets IMPLEMENTED in OpenRasa). ACCY v7 scale flag, v8 relevance threshold, phase marker sets | both | v7+: 765 events; phaseAsset0-2 (.mkr marker sets) in ~50 | Parsed partly: v7 bool (+ 0x25, per-frame body scale) and v8 f32 (relevance gate) are skipped by the reader; phase assets parsed but unused (0 references in either program). Nested packages hear the OUTER package's markers, not the accessory animation's (UNVERIFIED, CLAUDE.md "Event timing"). |
| 10 | DONE (OpenRasa 8ac1eba; RasaEdit: a combat tint on elite creatures - play-time, out of scope). `HUEB` hue body not parsed | both | 2: vfx_enemy_halo_blue / _red | 18-byte payload NOT decoded. Probably tints the target body (UNVERIFIED). |
| 11 | DONE (RasaEdit 0.4.13: hung on the event's connection point). RasaEdit: accessories drawn at the placement | RasaEdit | 859 ACCY (454 on cp 28, 84 on cp 0) | RasaEdit SceneView.cpp:3508 "drawn at the placement"; no connection point, follow, phases or target mode. The waypoint columns (cp 0) are right; cp 28 / 14 / 38 state accessories sit at the object's origin. |
| 12 | OUT OF SCOPE (RasaEdit is a frozen-world preview; the Assets preview plays sounds). RasaEdit: package sounds not played in the world | RasaEdit | 2,775 SND | Only the Assets preview offers per-sound Play buttons. By design for an editor? (not stated in CLAUDE.md). |
| 13 | DONE - no change needed (checked 2026-11-04). RasaEdit: PFXA / SLIT accessory selector ignored | RasaEdit | PFXA selector != 0 in 157 events (135 = 11, the held weapon); SLIT + 0x14 = 11 in 138 | Of the 273 steady use-state packages RasaEdit plays (viewport_test RASA_STATEPKGSCAN now counts them) only two use a selector: ambient_firingrange_resolve.pkg (particles x2 / lights x2 on 11) and vfx_arieki_lightning_strikes_v01.pkg (particles on 30 / 31). Neither package has an ACCY event and their bodies (ambient figures - usables, no appearance accessories; the Arieki usable) carry no accessory on those connection points, so ComputeGfxBody falls back to the body ("missing hardpoint") - what RasaEdit does. The rest are weapon / ability effects (play-time, out of scope). |
| 14 | DONE (RasaEdit 0.4.16, OpenRasa bdba809). Multiply-blend particle group drawn as alpha blend | both | 1 group: vfx_env_arieki_lava_bubble_v01.pfx "disease smoke" (SrcBlend ZERO, DestBlend SRCCOLOR) | Renderer.cpp particle pipeline choice: type 0 additive, 3 reverse-subtract, else translucent (OpenRasa Renderer.cpp:1423). |
| 15 | DONE (both; no effect in the game). PGRP v8 byte = FogEnabled, PSYS tail = warm-up interval / count | both | PGRP v8 byte = 1 in 1,582 of 4,076 groups; PSYS tail f32 non-zero in 106 files (1.0 x54, 20.0 x44, 0.25 x8) with u32 10 / 18 / 50 | Traced 2026-11-04 (2007 PDB): pfxParticleGroup::Serialize writes GetFogEnabled after BlendOp; SetFogEnabled sets the effect parameter FogIsEnabled, which no shader / expression / pass state of the 25 PalParticleSystem*.fxc reads (sprites always fog in the vertex shader, FOGENABLE 0). The tail is m_warmupInterval / m_warmupCount; pfxParticleSystem::Warmup (count x Update(interval)) has no caller in 2007 and retail's system update has one caller, the per-frame step. Read as `fogEnabled` / `warmupInterval` / `warmupCount`, not applied (as the game). |

Lower: `TCKL` culling-shape tickle (103 events, bounds only, no picture); `APKG` / `TODE` (1 each, arch_hum_gen_obj_highlight.pkg);
`BONE` (1, kael tectonic strike aim); `ApplyAfter`'s second float (14 operators); `HLDC` v1 count reading (1 file); ACBM v3 byte
(+ 0xc, all 131 events, use NOT traced); SND `flag10` / `unknown14` / pair (meaning NOT traced).

## 1. Package events

Counts: events (version breakdown) / packages. All 2,637 packages parse (RASA_PKGSCAN: 0 failed). Tags never shipped: `PFX `,
`MOTB`, `SCRO`, `CAMO`.

| Tag | Class | Versions (count) | Parsed | OpenRasa | RasaEdit |
|---|---|---|---|---|---|
| ACCY | SfxAccessoryEvent | v6 94, v7 17, v8 748 = 859 / 733 pkg | yes, except v7 bool, v8 f32 | **VERIFIED** (waypoint column; flare and smoke grenade user-checked 2026-10-31): mesh, 3 phases, follow, cp, target mode, accessory selector, nested package (`addPackageEffects` :5579, mounts :7677). Gaps #9. | **PARTIAL**: mesh + phase-0/loop animation at the placement, nested package (SceneView.cpp:3509). Waypoint column VERIFIED in game. |
| PFXA | SfxParticleAttachEvent | v1 3,501, v2 82 = 3,583 / 1,784 | yes (hue flag: 0 in all 82 v2) | **VERIFIED** (control-point emblem rotation, firing-range muzzle flashes on Windup markers): targets 0-3, accessory selector, hue tint (`hueTint` :5374, none shipped). | **PARTIAL**: target 0 only, no accessory selector; markers from the object's animation VERIFIED (firing range). |
| SLIT | SfxLightEvent | v1 10, v2 11, v3 51, v4 87, v5 953 = 1,112 / 791 | yes, all consumed | **IMPL-UNVERIFIED** (curves, spot / point, globe, CastsShadows, IsStatic false, duration, target / selector); gap #8 | **VERIFIED** for the Kraftwerks station light (2026-10-21); same rules, target 0 only, no selector. Gap #8. |
| ACBM | SfxAccessoryBeamEvent | v5 131 / 41 | yes; + 0xc byte unknown | **IMPL-UNVERIFIED** (shared Beams.cpp; persistent target-0 beams on owner 0, script packages all) | **VERIFIED** in game (Kraftwerks lightning, clip 2026-10-21); shapes random (UNVERIFIED noise tables). |
| BEAM | SfxBeamEvent | v4 9, v5 4, v6 3, v7 246 = 262 / 166 | yes | **IMPL-UNVERIFIED** (chain, accessory, hits / misses; OPENRASA_PKGTEST) | N/A (no targets) |
| SND  | SfxAudioEvent | v5 6, v6 48, v7 497, v8 90, v9 243, v10 77, v11 366, v12 1,448 = 2,775 / 1,951 | yes; flag10 / unknown14 / pair not understood | **IMPL-UNVERIFIED** (audio set, cp + selector, offset, playerOnly, relevance -> "Music" only, fadeOnStop / fadeMs; `updatePackageSounds` :8649). Checked by logs, not by ear. v5 (no audio set) skipped as the trigger does. | **MISSING** in the world; Assets preview Play buttons only. |
| AOPC | SfxAnimateOpacityEvent | v1 12, v2 3, v3 238 = 253 / 243 | yes | **IMPL-UNVERIFIED** (targets, accessory selector: #6 done) | **IMPL-UNVERIFIED** (#6 done) |
| OPAC | SfxOpacityEvent | v2 9 / 7 | no | N/A (a no-op in retail, #5) | N/A |
| TRN2 | SfxTransporter2VFXEvent | v1 172 / 149 | yes; blend mode not traced | **IMPL-UNVERIFIED** (on the body; cp-0 / accessory overlays; not on nested accessories) | **IMPL-UNVERIFIED** (RASA_PKGON renders) |
| TRNS | SfxTransporterVFXEvent | v2 1, v4 145 / 141 | yes (v1 none shipped) | **IMPL-UNVERIFIED** | **IMPL-UNVERIFIED** |
| TIME | SfxTimerEvent | v1 183 / 173 | yes | **IMPL-UNVERIFIED** | **IMPL-UNVERIFIED** (miasma preview in ui_smoke_test) |
| STOP | SfxStopEvent | v1 18 / 18 | yes | **IMPL-UNVERIFIED** | **IMPL-UNVERIFIED** |
| ACTR | SfxAccessoryTracerEvent | v2 174 / 108 | yes (value28 = trail ms) | **IMPL-UNVERIFIED** (#2 done) | N/A (play-time) |
| PFXT | SfxParticleTowardsEvent | v1 198, v2 1 / 143 | yes (hue: 0 in the one v2) | **IMPL-UNVERIFIED** (script packages, modes 0-3, relevance gate) | N/A (no targets; RasaEdit dropped its old mode-0 drawing) |
| PFX  | SfxParticleEvent | 0 shipped | yes | IMPL-UNVERIFIED (orientations 0/1/2) | N/A |
| PFXP | SfxParticlePositionEvent | v1 2 / 1 (explosion_rockfall) | yes | **IMPL-UNVERIFIED** | **MISSING** (not collected) |
| PFXS | SfxParticleSurfaceEvent | v1 11 / 11 (death splats, amoeboid trail) | yes | **IMPL-UNVERIFIED** (checked in OpenRasa with a test attach) | **MISSING** |
| PROJ | SfxProjectileEvent | v8 4, v9 169 = 173 / 156; location 0 in all; particle 103; gravity != 0 76; zombie > 0 120; arrival 1 | yes, all consumed | **PARTIAL**: mesh, particle, both animations with 0.25 s blends, gravity, zombie, tracers, arrival package; gaps #3, #7 | N/A |
| CAM! | SfxCameraShakeEvent | v1 246 / 199 | yes | **IMPL-UNVERIFIED** (#1 done) | N/A (editor camera) |
| TCKL | SfxCullingShapeTickleEvent | v2 47, v3 56 = 103 | no | MISSING (no visible effect expected) | N/A |
| SCRF | (screen effect, class NOT traced) | v1 4 | yes | **IMPL-UNVERIFIED** (#4 done; frame-copy alpha / samplers UNVERIFIED) | N/A |
| HUEB | SfxHueBodyEvent | v1 2 | yes | **IMPL-UNVERIFIED** (#10 done) | N/A (play-time) |
| BONE | SfxBoneTrackerEvent | v5 1 | no | MISSING | N/A |
| APKG | SfxAttachPackageEvent | v1 1 | no | MISSING | MISSING |
| TODE | SfxTimeOfDayEvent | v1 1 | no | MISSING | MISSING |
| MOTB | SfxMotionBlurEvent | 0 shipped | no | N/A (body.MotionBlur Python call implemented, OpenRasa 84f8098) | N/A |
| PFX , SCRO, CAMO | - | 0 shipped | - | N/A | N/A |

Markers: every event's first byte. Start (0) is fired by AttachFXPackage; TIME fires Timer markers; STOP fires 24; animation markers
(.mkr) of the body are fired into its packages (OpenRasa a064a03; RasaEdit for map usables and ambient figures - VERIFIED for the
firing range's Windup markers). The packages' nested-marker rule is UNVERIFIED (gap #9).

### Per-field notes (what is read and used)

- **ACCY**: marker, mesh, animation (phase 0), cp (+ 0x1c), target (+ 0xc), loop / end animations, follow (+ 0x24), package, accessory
  selector (+ 0x20) - all used by OpenRasa. Unused: phaseAsset0-2 (+ 0x34 / 0x4c / 0x64, .mkr sets), v7 bool (+ 0x25), v8 f32
  (relevance gate). Connection points: cp 28 x454, 14 x93, 0 / 38 x84 each.
- **PFXA**: marker, file, target (0 x3,017, 1 x286, 2 x273, 3 x7), cp, accessory selector (0 x3,426, 11 x135, others 1-9 each), hue
  (never set). OpenRasa uses all; RasaEdit target 0 and the cp only.
- **SLIT**: see section 3.
- **ACBM**: all fields read; + 0xc byte unread. Branching / tiling / subdivisions as Beams.h.
- **BEAM**: all read; chain (v7) used; random miss scatter used.
- **SND**: audioSet, target, cp, selector, offset, playerOnly, fadeOnStop, fadeMs used (OpenRasa); `files` (v < 12 own sounds - the
  trigger ignores them), `flag10`, `unknown14`, `pair0/1` read and unused (meanings NOT traced).
- **AOPC**: marker, target, loop, keys, duration used; v3 byte (+ 0x10) unread.
- **TRN2 / TRNS**: all layers, curves, connection point used; TRN2 blend mode (+ 0x18) not traced.
- **TIME**: all used. **STOP**: marker used.
- **ACTR**: asset, target, duration, value28 (trail length), cps used in the projectile path only.
- **PFXT / PFX / PFXP / PFXS**: all fields used in OpenRasa (incl. hue - none shipped, PFXT relevance gate with the endless flag).
- **PROJ**: all fields used except the package velocity override; animation / loop packages contribute tracers only.

## 2. Particle systems

All 2,097 files parse to the last byte (CLAUDE.md, RASA_PFXSCAN). Counts below are chunks (tag, version) and files containing them.

### Operators

| Tag | Kind | Count (files) | Status (both: shared ParticleSim) |
|---|---|---|---|
| COMP | Composite | 4,933 (2,097) | IMPL; VERIFIED indirectly (control-point flag) |
| SEQ  | Sequence | 4,317 (1,824) | VERIFIED (emblem's 5-turn segment timing matched a game clip, 2026-10-18) |
| EMIT | Emit (v4) | 5,370 (2,097) | VERIFIED (flag column / emblem rates) |
| PEMT | EmitFromParticle | 175 (152); 173 in a later group, 1 first | VERIFIED (firebug trails vs session images 406-409) |
| MOVE | Move | 4,881 (2,096) | VERIFIED indirectly |
| DRAG | Drag | 1,412 (850) | IMPL-UNVERIFIED |
| ACCL | Accelerate | 1,786 (1,065) | IMPL-UNVERIFIED |
| ACCS | AccelerateSpin | 8 (8) | IMPL (traced FUN_00971640) |
| GRAV | Gravity | 404 (157) | IMPL-UNVERIFIED |
| VORT | Vortex (positions, per call, not x dt) | 57 (49) | IMPL; leaves checked in a clip, swirl speed not measurable - per-call rate UNVERIFIED |
| TCOL | TargetColour | 441 (302) | IMPL-UNVERIFIED |
| TALP | TargetAlpha | 54 (48) | IMPL-UNVERIFIED |
| KCLR | KeyColour | 632 (434) | IMPL-UNVERIFIED |
| SETC / SETG / SETP / SETR / SETS / SETV / SEST / SESP | Set* | 3,238 / 485 / 3 / 2 / 379 / 49 / 653 / 11 | IMPL-UNVERIFIED |
| ALTV | AlignToVelocity | 237 (207) | IMPL-UNVERIFIED |
| APAF | ApplyAfter | 14 (14) | PARTIAL: second float unknown |
| TOUT | TerminateOutside | 13 (3) | IMPL (domain layouts traced 2026-10-20) |
| BONC | Bounce | 33 (31) | IMPL (Particle System API form) - UNVERIFIED in game |
| DUMM | Dummy | 3,282 (1,183) | N/A (no-op) |

Domains: BOXS 3, HALF 42, SPHE 1 - parsed with the 2026-10-20 corrections.

### Generators

| Tag | Count (files) | Status |
|---|---|---|
| CONF / CONP / CONC | 32,750 / 4,456 / 5,740 | IMPL |
| UNIF | 20,886 (1,969) | IMPL |
| UUNI | 8,111 (1,878) | IMPL |
| GAUS | 84 (69) | IMPL (Box-Muller, FUN_007882a0) |
| SINE | 490 (199) | IMPL |
| SEQF / SEQP / SEQC | 1,705 / 151 / 115 | IMPL |
| RNDF / RNDP / RNDC | 185 / 8 / 101 | IMPL (FUN_009d1460; particles.h comment still says "not decompiled" - stale) |
| HLDF / HLDP / HLDC | 375 / 4 / 42 | IMPL; HLDC v1 (1 file) reading UNVERIFIED |
| LBDF / LBDP | 214 / 6 | IMPL |
| ADDF / ADDP / ADDC | 30 / 10 / 1 | IMPL |
| KEYF / KEYP / KEYC | 2,732 / 63 / 3,276 | IMPL |
| SPEP | 3,992 (1,491) | IMPL |
| BOXP | 2,536 (1,143) | IMPL |
| CYLP | 45 (31) | IMPL |
| RNGP / RNGC | 102 / 19 | IMPL |
| PTCL | 36 (20) | IMPL |
| GEOG | 20 (11) | IMPL (stored POSITION of a random vertex of a random piece; wormhole sparks checked in renders) |

### Groups and systems

| Property | Shipped | Status |
|---|---|---|
| Primitive | sprite 3,867, aligned 261, oriented 660, point / line 0 | sprite / aligned / oriented IMPL (vertex fills FUN_0066de20 / e030 / e2c0); point / line N/A |
| Reference frame | object 2,255, world 889, hybrid 1,644 | IMPL (PEMT cross-frame rule traced) |
| Billboard | X 266, Y 506, Z 300, camera 3,716 | IMPL; emblem (Z) VERIFIED |
| Blend (Src, Dest, Op) | (5,2,1) additive 3,412; (5,6,1) alpha 1,122; (5,2,3) reverse-subtract 253; (1,4,1) multiply 1 | additive / alpha / reverse-subtract IMPL; multiply drawn as alpha - gap #14 |
| Sorted (PGRS) | 147 groups: order 0 92, order 1 55 | IMPL |
| ZBias | 2,009 groups non-zero (1-25) | IMPL (sort key FUN_0066f650; which depth the engine uses NOT traced) |
| Group Enabled byte | stored 0 in 2,544 groups | IMPL as start state (reset sets it) |
| PGRP v8 flag byte (FogEnabled) | 1 in 1,582 groups | read; no effect in the game (gap #15) |
| PGRP versions | v4 36, v7 676, v8 4,076 | all read |
| PSYS versions | v1 2, v2 18, v4 2,077 | all read |
| PSYS tail f32 / u32 | non-zero f32 in 106 (1.0 x54, 20.0 x44, 0.25 x8); u32 10 x107, 18 x8, 50 x2 | read; warm-up never run by the game (gap #15) |
| Particle duration / deletion | 1,005 endless, 1,092 finite | IMPL (FUN_00583f50 / operator durations) |
| Stepping (frozen when off screen, 1/30 s on screen, 5 s off, budgets 100 / 50, relevance > 4) | - | OpenRasa IMPL (traced 2026-10-26/27); RasaEdit: distance 200 m + its own clock for state systems |
| Warm-up | engine has none; systems advance during loading in 5 s steps | OpenRasa IMPL (`noteFrameNotDrawn`); RasaEdit 3 s warm-up for start events (editor stand-in) |
| Hue colour multiplier (group + 0x1a0) | no shipped event sets it | OpenRasa IMPL (`setTint`, OPENRASA_FORCEHUE); RasaEdit MISSING (N/A in practice) |
| Map .map particle attaches | 27, all string id 0 -> skipped by the client | N/A (both follow the client) |

## 3. Light properties set by SLIT

| Property | Shipped values | OpenRasa | RasaEdit |
|---|---|---|---|
| Spot / point (`LISP` / `LIPT`) | spot 851, point 251, (v1) 10 | used | used |
| Colour r g b (curves 0-2) | animated in 62 / 79 / 56 | used | used |
| Colour a (curve 3) | never animated | not used (no alpha in PlacedLight) - N/A | N/A |
| Range (curve 4; < 0.06 = off) | animated 280 | used | used |
| FalloffPercent (5) | animated 16 | used | used |
| Intensity (6) | animated 778 | used | used |
| PenumbraAngle / ConeAngle (7, 8) | animated 89 / 8 | used | used |
| Curve loop | 144 - 469 per curve | used (`sfxCurveValue`) | used |
| durationMs | 0 in 414, timed 698 | used (per firing) | used |
| Priority | 1.0 in all | not used - N/A (constant) | N/A |
| CastsShadows | 16 | used (placed-light shadow selection) | used |
| ShadowQuality | 0 x1,099, 1 x12, 2 x1 | **IMPL-UNVERIFIED** (#8 done) | **IMPL-UNVERIFIED** |
| ShadowBiasPercent | 0.1 in all | N/A (traced dead: no light class has the property) | N/A |
| Position / Offset | Position always 0; Offset non-zero in 667 | used (cp frame x (Position + Offset)) - UNVERIFIED rule | used |
| GlobeMapFile | 22 (6 files: globemap_human_hovertank_v01 x8, waypoint x6, 5gratelight x3, crystal x2, eloh room spot x2, blue pinhole x1) | used (cube or 2D cookie) | used |
| Rotation (degrees, YPR) | non-zero in 768 | used, under the whole contact-point frame | used |
| RenderMode | 1 x950, 2 x3, absent (v < 5) x159 | **IMPL-UNVERIFIED** (#8 done) | **IMPL-UNVERIFIED** |
| IsStatic | forced false by the trigger | used | used |
| target (+ 0xc) | 0 x964, 1 x110, 2 x38 | used (script packages) | target 0 only |
| accessory selector (+ 0x14) | 0 x971, 11 x138, 28 x3 | used | body only - the same result for every package RasaEdit plays (#13) |
| contact point (+ 0x10) | 28 x597, 0 x174, 29 x53, 38 x49, 14 x44, ... | used | used |

## Method notes

- `RASA_PKGSCAN=1` printed the per-tag counts and markers (tags are written byte-reversed in its output: `MBCA` = ACBM, `YCCA` = ACCY,
  `CPOA` = AOPC, `CAPO` = OPAC, `FRCS` = SCRF, `LKCT` = TCKL, ...).
- Code was read, not changed. Line numbers refer to the commits above.
