# Coverage audit (2026-11-04)

What the game's files can ask of the renderer and animation system, against what OpenRasa (84b3075) and RasaEdit (0.4.4,
5420702) do. Four parts, each with full tables:

- [effects.md](effects.md) - every effect (shader) file, the technique the game picks per situation, per-effect status.
- [animation.md](animation.md) - every .anm track type, material track parameter, model / animation pairing.
- [fx.md](fx.md) - every special-FX package event and field, every particle operator and generator.
- [lights-sky-materials.md](lights-sky-materials.md) - every light property and modifier, sky property, material parameter.

Counts come from the Dev game copy's shipped files. Status words: VERIFIED (checked against the game or a trace), IMPLEMENTED-UNVERIFIED,
PARTIAL, MISSING, N/A. Rankings are by how visible the gap is in game (a judgement, UNVERIFIED).

## Combined gap list (both projects unless marked)

Scope (user, 2026-11-04): RasaEdit is a frozen-world preview - it needs an accurate picture of the world, not play-time behaviour
(effect sounds, attacks / reloads, player-hit screen filters, one-shots on active objects). Those rows are out of its scope.

Still open (2026-11-04): nothing from the audit list. The four part files carry the same status tags.

| # | Gap | Size | Part |
|---|-----|------|------|
| 1 | DONE (script bodies: OpenRasa 96e06e9, RasaEdit 0.4.5 comma split; models with several values: RasaEdit 0.4.12 / OpenRasa, merged with per-track loops - equal-priority bones take the first, not the blend): `anim` values of the form `name.anm,markers` are ignored (the engine splits at the first comma, SceneBody::PlayEmbeddedAnimations 0x00816860); every `anim` key of every property group plays, not only the last | 405 models (396 Logos stones), 8 multi-anim models | animation |
| 2 | DONE (RasaEdit 0.4.6, OpenRasa 576633d): TRLava has no shader and no material tracks (forward only, Water phase, two-sided, no shadow technique) | 93 pieces, 57 models | effects, animation, materials |
| 3 | DONE (RasaEdit 0.4.7: sun halo, emissive detail / decal; 0.4.21: every other layer piece with its forward technique - the Sky phase is a legacy subphase holding the whole layer body (SkyLayer -> GraphicsUtil::SetPhase(body, "Sky", true)): the fog ring and the mothership hull drawn): sun on Foreas / Arieki skies, 7 skies' fog ring | effects, sky |
| 4 | DONE (RasaEdit 0.4.21, OpenRasa: PalMaterialNoMap / TRMaterialNoMapStatic / PalToolMaterialNoMap from their shaders; effects read from their .fxc technique tables): PalMaterialNoMap draws white (albedo is MatDiffuse x 0.5, no shadow technique) | 75 pieces, 50 models (weapons) | effects, materials |
| 5 | DONE (OpenRasa 9cf15b0; trformats parses all 246): CAM! camera shake from packages not played (OpenRasa); event not parsed | 246 events | fx |
| 6 | DONE in OpenRasa (9d7db79; RasaEdit has no attack animations to drive them): ACTR tracers on bodies not drawn (only projectile-package ones in OpenRasa; none in RasaEdit) | 150 events | fx |
| 7 | DONE (RasaEdit 0.4.8, OpenRasa d968372 - confirmed: fade mode 4; also their colour pass has no cut-out at all, 0.4.9): DetGloss pair's forward technique reads vertex.a x MatDiffuse.a, contradicting CLAUDE.md "reads no MatDiffuse": they may fade rather than pop - RECHECK | 1,240 pieces | effects |
| 8 | DONE (RasaEdit 0.4.10, OpenRasa 6577125: through the fading-forward material path with the per-effect forward alpha; skinned only for the gloss-env effect; translucent Pal* pieces on the Pal forward path; DetMapDecMap's forward emissive is applied before the lighting - small, UNVERIFIED): Translucent / Additive-phase forward pieces lose env reflection (TRDiffGlossMapEnvMapVertColor), decal (TRDiffMapDetMapDecMapVertColor), Pal maps; one alpha formula for every effect | ~160 pieces | effects, materials |
| 9 | DONE (0.4.8 / d968372: shadow passes cut at 0.8 on diffuse alpha for alpha-tested pieces and TRHair, 0.25 for wave): TRHair casts solid shadows (shadow pass cuts on diffuse alpha) | 161 pieces | effects |
| 10 | DONE (OpenRasa b6b06e2): Projectile animation packages make only their tracers (lights, particles, timers dropped) (OpenRasa) | 28 PFXA, 42 SLIT | fx |
| 11 | DONE (OpenRasa 2e52329: static bodies with script packages / animations drawn as script bodies): OpenRasa: map usables' state animations / packages (setMapUsableStates never called) - from code reading, UNVERIFIED | 178 Rasa.NET map usables | animation |
| 12 | DONE (0.4.13: the loop phase when there is one, hung on the event's connection point; one-shot removal not modelled): RasaEdit: accessory animations use only the intro phase; state accessories drawn at the object origin | 94 loop events, 454 on cp 28 | animation, fx |
| 13 | DONE (OpenRasa 8ac1eba HUEB, 0716f55 SCRF; trformats parses both): OPAC is a no-op in retail (deprecated, only logs); HUEB re-hues the swap sets of non-flesh / hair pieces until the package stops; SCRF = a PostEffect screen filter (Normal / GreyScale / White / Red x multiply / add / detail overlay) for the player when hit (flashbang whiteout, stun greyscale) - its frame-copy alpha and sampler states UNVERIFIED: SCRF screen effect, OPAC, HUEB events not parsed | 4 / 9 / 2 events | fx |
| 14 | DONE (0.4.8 / d968372): TRDiffMapGlowMapHueVertColor specular power is clamp(MatSpecular.x, 0, 255) / 255, code uses saturate | 757 pieces | effects |
| 15 | DONE (0.4.8 / d968372): Login / character-select backgrounds' UV tracks (TRDiffMapVertColorNoFog unknown to trDescription) | front end | animation |
| 16 | DONE (traced 2026-11-04, no code change): every shadow view (sun, spot / plane / cube) is a gfxView in eShadowMap mode whose display list drops pieces of phases with PhasePriorityKey >= 1.75 (gfxDisplayList::AddPieceInstance; InitializeShadowView sets the cutoff, retail FUN_00806300 the same 1.75): Opaque 1.0, Terrain 0.95, Flora 1.5 cast; Water 1.95, TerrainFading 1.995, Translucent 2.0, Emissive 2.015, Additive 2.02, Particle 2.1, Refraction 3.0 do not - so billboards (Additive phase), translucent and distance / AOPC-fading pieces cast nothing, as both editors already draw them; plus no shadow technique = no shadow (47ba0c5 / f48a598) | - | effects |
| 17 | DONE (0.4.9 / a528fb1: Position + WorldOrientation x Offset, traced): Map-light `Offset` ignored for lights.xml lights | 71 lights | lights |
| 18 | DONE (0.4.14 / OpenRasa: additive / aniso clamp per texture slot; 0.4.26 / OpenRasa c512000: the 2 TREmissive sun mattes and the water modifier): Sampler address modes (clamp) never read | ~25 pieces | materials |
| 19 | DONE (0.4.9: thresholds per deferred shader - DetMapDecMap 0.9, DetGloss none; MatDiffuse.a is 1 on every alpha-tested piece; 0.4.11 / OpenRasa: TRDiffMapVertColor cuts on texture x vertex alpha): Alpha cut-out tests texture alpha only (game: x vertex alpha x MatDiffuse.a) | - | materials |
| 20 | DONE (0.4.8): PalDiffMap's default phase (Particle, additive) not taken when the piece sets none | 1 model | effects |
| 21 | DONE (forward MatEmissive: RasaEdit 0.4.10; idle / state material tracks per pick and NPC weapon idles: 0.4.20): RasaEdit: forward MatEmissive (OpenRasa bb497a0); state / idle material tracks follow the first pick only; creature weapon idles | - | effects, animation |
| 22 | TRACED (2026-11-04, 0.4.15): dead in both builds - ShadowBiasPercent (no light class has the property; SetValue finds none), g_ShadowVertDisplacement (no effect declares it), AdjustAnim / AdjustAnimByRot (SkyLayer m_bManualAnimation / m_bManualByRot written, never read), lens flares (LightData Flare -> SkyLight m_bLensFlare, never read; no flare effect). Applied: RenderMode = TRasa::Light::RenderMode (0 Legacy / forward only, 1 Deferred, 2 All, 3 None) for placed and SLIT lights, SLIT ShadowQuality. Left: Priority orders only the forward light triage (TRasa::LightTriage: per forward body up to 2 lights a type, point lights 0 - 2 by relevance, priority descending then distance) - not reproduced | - | lights, sky, fx |
| 23 | DONE (RasaEdit 0.4.16 - 0.4.19, OpenRasa: multiply-blend particles, projectile velocity override, TRCylBillboard, AOPC on targets / accessories, ACCY v7 bodyScale / v8 minRelevance; billboard UV tracks traced as no-ops - the billboard vertex shaders copy UV0): Small: TRCylBillboard, billboard UV tracks, one multiply-blend particle group, AOPC on targets / accessories, ACCY v7 / v8 fields, projectile velocity override | all |

Also found: copies of a model animate in phase (the game probably starts each body's animation at its load - UNVERIFIED); 7 misaligned
"\0KEL" bone tracks are skipped; MRPH tracks drive nothing (no .geo has morph targets); `particles.h` still calls RND generators "not
decompiled" though CLAUDE.md records them traced.
