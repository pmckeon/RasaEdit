# Effect (shader) coverage: the game's effects.glm against OpenRasa and RasaEdit

Audit of 2026-11-04. Read-only: no source was changed. Data: `E:\Games\Tabula Rasa 1.16.5.0 - Dev\data\effects.glm` (566 files: 521 `.fxc`,
42 `.shc` shader pools, 3 `.dds`; 161 effect names, most in variants `SP_1`, `SP_2`, `SP_2a`, `SP_2b`, `SP_3`) and every `.geo` in the shipped
archives (7,238 models, 18,748 pieces; `Molder_Anchor.geo` and `vfx_sunbeam01.geo` do not parse, as known). Code: OpenRasa `84b3075`
(`src/scene/SceneView.cpp`, `src/scene/Renderer.cpp`, scene shaders from RasaEdit's `shaders/`), RasaEdit `5420702`.

Status words: **VERIFIED** (CLAUDE.md records a check against a trace or an in-game frame), **IMPLEMENTED-UNVERIFIED**, **PARTIAL** (what is
missing is said), **MISSING**, **N/A** (no shipped piece reaches that technique). Everything marked UNVERIFIED in this file is a reading of
the effect files or the code, not a check against the game.

Assumptions (UNVERIFIED, state them when reusing this):
- The game loads the `SP_3` variant when one exists, else `SP_2b` (Shader Model 3 card). The traced draws (water `sp_3`, the hologram tube's
  SM3 pair) fit this; the variant choice itself is not traced. The technique lists of `SP_2`..`SP_3` were the same for the effects compared.
- Technique choice per slot = CLAUDE.md "Technique choice - traced 2026-10-20": per (RenderMode, TransformMode, TechniqueMode), highest
  ComplexityFactor first, the GroupID rule applied. Slots used here: deferred = RM 5, forward = RM 0, sun / placed-light shadow = RM 1,
  TM 0 static (GPCE), TM 1 skinned (GSKN). TechniqueMode is 0 unless an effect is chosen by mode (water / lava / refraction / terrain).
- A piece without a `Phase` parameter takes the effect's default Phase (the parameter's value in the `.fxc`). Defaults that are not Opaque:
  TRAdditive* Additive, TRSphBillboard / TRCylBillboard Translucent, TREmissive* Emissive, TRDiffMapVertColorWave Flora, TRLava /
  TRWaterReflectRefract Water, TRRefract Refraction, PalDiffMap Particle. Phase effects (PhaseX.fxc, priority = draw order): Opaque 1.0,
  Sky 1.99, TerrainFading 1.995, Translucent 2.0 (SRCALPHA / INVSRCALPHA, no z write), Emissive 2.015 (SRCALPHA / INVSRCALPHA, **z write
  on**), Additive 2.02 (SRCALPHA / ONE), Highlight 2.05, Particle 2.1 (SRCALPHA / ONE, alpha test > 1/255). Flora / Water / Refraction
  have no Phase*.fx file.

Tools (scratchpad `cov\tools`, re-runnable): `glm.py` (archive reader), `fxall.py` (every fx_2_0 file to JSON: parameters with defaults,
techniques with annotations, passes with states and shader names incl. array-index inputs), `geoscan.py` (every piece: effect, GPCE/GSKN,
parameters, LOD, swap id), `agg.py` (counts), `techsum.py` / `chosen.py` (the technique per slot), `dis.py <file> <shader param> [elem]`
(D3DDisassemble of a shader array element; shared shaders live in the `.shc` pools, e.g. `TRDiff_NorHeight_Gloss_Env_ParallaxSP_3.shc`,
`PalDiffGlossMapEnvMapSP_2b.shc`, `PalDiffMapSP_2b.shc`), `appendix.py` (the tables at the end). Inline pass shaders: `fx\fxannot2.py`
writes `res_<tech>_<pass>_<state>_*.bin`.

## Ranked gap list (most pieces x most visible first)

1. DONE (RasaEdit 0.4.6, OpenRasa 576633d). **TRLava has no shader of its own - 93 pieces / 57 models** (Arieki lava rivers `terra_arieki_lava_river_*`, Brann detention lava
   walls, cavern lava rooms). The game has no deferred technique for it: Water phase, forward only, CULLMODE NONE, fog on.
   Technique mode 0 `LavaTecDefaultTechnique` (CF 79): `vsBasicStaticTexVertColorNoLight` + `PS_LavaCompiled[2]` = rgb lerp(diffuse,
   decal, decal.a x vertex colour.r), alpha 1, **unlit**, no blend. Mode 2 `LavaTec`: lerp(diffuse, emissive map, vertex alpha) + 2 x
   (3D volume map - 0.5), decal lerp, alpha = volume.a x LavaAlphaMap(scene-depth thickness / ClampDepth), blended - which mode the
   Water phase picks for lava is UNVERIFIED (for water: refraction on -> mode 0). OpenRasa / RasaEdit draw lava as an ordinary lit,
   deferred, opaque piece that casts sun shadows (TRLava has no RM 1 technique, so it casts none in game). `part.lavaForward` is dead code:
   it is set inside `if (trDesc.known)` and `trDescription` does not know TRLava. (at the audit: MISSING).
2. DONE (RasaEdit 0.4.8, OpenRasa d968372: fade mode 4 - the CLAUDE.md reading was wrong). **TRDiffMapDetGlossMap(Env/Dec)MapVertColor do not fade - 1,240 pieces** (1,125 + 115; the second-largest TR family). Their preferred
   static forward technique (`DiffMapDetGlossMapEnvMapDecMapVertColor0` / `TRDiffMapDetGlossMapDecMapEnvMapVertColor`, CF 30, inline
   832-byte ps_2_x) DOES read MatDiffuse: alpha = vertex.a x MatDiffuse.a (`mul r0.w, v0.w, c0.w`, c0 = MatDiffuse; checked in SP_2, 2a, 2b
   and 3); rgb = lerp(lerp(diffuse + detail - 0.5, envCube(t1), detail.a x MatSpecular.z), decal, decal.a) x vertex colour x 2 + t6.
   CLAUDE.md says this technique "reads no MatDiffuse", so both projects give them fadeAlphaMode 0 and they pop at the culling distance
   instead of fading. **Contradicts CLAUDE.md - recheck before changing** (the earlier survey may have read the CF-10 `Fallback`).
3. DONE (RasaEdit 0.4.10, OpenRasa 6577125). **TRDiffGlossMapEnvMapVertColor forward pieces lack the environment reflection - 92 pieces** (Translucent 71, Additive 21: office
   windows `arch_hum_corr_room_office_*`, reward space-helmet visors, Bane lab-tower canisters, armour counters). Game forward PS
   `psGlossEnvVertexLitMatAlpha` (pool `PalDiffGlossMapEnvMapSP_2b.shc`): rgb = lerp(diffuse, envCube(t1), diffuse.a x MatSpecular.z) x lit
   vertex colour x 2 + t6 (vertex-shader specular / emissive), alpha = vertex.a x MatDiffuse.a. OpenRasa's forward path
   (`drawTranslucent` / `drawAdditive` with `forwardLit`) draws texture (+ detail) x light only. (at the audit: PARTIAL).
4. **PalMaterialNoMap draws white - 75 pieces / 49 models**, many on held weapons (`hp_hum_shotgun_*`, `hp_hum_machinegun_*`,
   `hp_hum_polaritygun_*`, `hp_hum_propellant_gun_*`, `flaregun_flare`) and on terrain props (`terra_foreas_val_cliffwall*`, river dams,
   Forean village pillars). Game deferred `psMaterialNoMapDeferred` with `vsVertColorDeferred`: albedo = oD0 = **MatDiffuse x 0.5**
   (gModulateScale; the shipped values are saturated debug-like colours: cyan 0.35 0.78 0.88, magenta 0.88 0.35 0.78, ...), no texture,
   no specular; no RM 1 technique, so these pieces cast no sun shadow. OpenRasa: `pal` is false ("palmaterialnomap" does not start with
   "paldiff"), no texture, vertex colour forced white -> a white lit piece that casts shadows. Whether these pieces are visible in game
   (they may be hidden helpers) is UNVERIFIED - check one weapon in game before fixing. DONE (RasaEdit 0.4.21 / OpenRasa 9b2da0b, with
   TRMaterialNoMapStatic and PalToolMaterialNoMap's Ghost / Solid passes; IMPLEMENTED-UNVERIFIED in game).
5. **Sky models: three effects are skipped** (`SceneView::queueSky` draws only TREmissive* and aniso / plain TRAdditive* pieces):
   `TRSkyAdditiveDiffMapVertColor` (the sun glow / halo: `sky_foreas_default_sun_halo.geo`, `sky_arieki_default_sun_glow.geo`; additive,
   `PSAdditiveMatDiffuseCompiled`), `sky_concordia_fog_ring.geo` (TRDiffMapVertColor, Translucent), the Torden Mires Bane mothership's
   PalDiffNormalGlossEnvGlowHue piece. And the 9 `TREmissiveDiffMapDetMapDecMapVertColor` sky mattes (moons, sun / Erdas mattes, NYC
   skyline buildings) get only the diffuse map: their `psPixelShader` is lerp(diffuse + detail - 0.5, decal, decal.a) x vertex colour x
   MatDiffuse x 2 + MatEmissive. DONE (0.4.7 halo and mattes; 0.4.21 every other layer piece with its forward technique - SkyLayer puts
   the whole layer body in the Sky phase, a legacy forward subphase; IMPLEMENTED-UNVERIFIED in game).
6. DONE (RasaEdit 0.4.8, OpenRasa d968372: shadow cut on diffuse alpha at 0.8). **TRHair casts solid sun / placed-light shadows - 161 pieces (every haired NPC / player)**. The game's shadow technique uses
   `psShadowArrayDiffNorHeight[1]`: texkill on the DIFFUSE alpha (not the normal-map alpha the colour pass cuts on). OpenRasa's
   shadow pass alpha-tests only `item.alphaTest`, which TRHair pieces never set (`hairCutout` is colour-pass only), so the hair cards cast
   whole quads. (at the audit: PARTIAL) (UNVERIFIED how visible).
7. DONE (RasaEdit 0.4.8, OpenRasa d968372). **TRDiffMapGlowMapHueVertColor specular power - 757 pieces (738 are LOD > 0 / swap 99: the avatars' distant-LOD bodies)**. Its
   deferred PS `ps2xDeferred[0]` takes spec power from a preshader: clamp(MatSpecular.x, 0, 255) / 255 (no x 255 in its vertex shader,
   unlike the per-vertex TR effects), intensity MatSpecular.y. Shipped MatSpecular: 0 0 0 (596), 0.9 0.9 0.9 (115), 0.0078 (14). OpenRasa
   uses saturate(MatSpecular.x) = 0.9 -> a tight highlight where the game has power 0.0035 (exponent ~8: a broad sheen of intensity 0.9).
   (at the audit: PARTIAL) - UNVERIFIED in game; only visible on distant avatars.
8. DONE (RasaEdit 0.4.10, OpenRasa 6577125: the Pal forward path). **Pal pieces in the Translucent / Additive phase use the old "x 1, no maps" forward path - 16 pieces** (wardenbot patches / pylons /
   ore machine, `vfx_extraction_chair_blood_v01`, a fithik piece). The game draws them with the full Pal forward technique
   (`ps2x_BaseHemiDir*` + `ps2x_PointLights*` pass), which OpenRasa already has for the fade band (`setNextFading(6)`) but does not use
   here (`palDeferred` is false for translucent / additive pieces). (at the audit: PARTIAL).
9. DONE (RasaEdit 0.4.10, OpenRasa 6577125). **TRDiffMapDetMapDecMapVertColor forward pieces lack the decal - 35 static pieces** (Additive 23, Translucent 12). Game static forward
   `PerVertex` (`vsStatic3TexHemiDirPntArray` + `psPixelShader`) lerps the decal; OpenRasa's forward path has diffuse + detail only.
   (Its 8 skinned pieces use the `Fallback` technique, `psDiffDetailVertBasic2`, which has no decal - right by accident.) (at the audit: PARTIAL).
10. DONE (RasaEdit 47ba0c5 / OpenRasa f48a598; from the .fxc technique tables since 0.4.21 / 9b2da0b). The other direction is traced: shadow views drop phases with PhasePriorityKey >= 1.75, so billboards, translucent and fading pieces cast nothing, as both draw them. **Effects without an RM 1 technique still cast sun shadows in OpenRasa**: every lit opaque draw goes into the sun map
    (`Renderer::recordShadows` takes `draws_`). No RM 1 technique: TRLava (93), PalMaterialNoMap (75), TRDiffMapVertColorNoFog (46,
    front-end only), TRDiffuseDiffMap (2), and the skinned pieces of TRDiffMapDetMapDecMapVertColor (2 opaque), TRDiffMapGlowMapVertColor
    (1). The other direction is open: TRSphBillboard / TRCylBillboard HAVE shadow techniques (`SphBillboard_Shadow`), and Translucent-phase
    TR pieces have RM 1 techniques too, but OpenRasa never draws billboards or translucent pieces into the sun map. Whether the game's sun
    pass takes Additive / Translucent-phase pieces at all is NOT traced. (at the audit: PARTIAL).
11. DONE (RasaEdit 0.4.8, OpenRasa d968372; the default phase from the .fxc since 0.4.21). **PalDiffMap (`prop_hum_seismicdevice_v02`, 1 piece) drawn opaque**: its effect's default phase is Particle (additive, alpha test
    > 1/255, CULLMODE NONE); OpenRasa reads the phase only from the piece's own parameters, so it goes down the opaque deferred path. Its
    one technique `tec0`: `vsStaticNoLight` + an inline unlit PS. (at the audit: PARTIAL).
12. DONE (RasaEdit 0.4.17, OpenRasa 38cd8b0). **TRCylBillboard missing - 2 pieces** (`arch_eloh_logos_pcgamer_v01`, Additive). OpenRasa skips every effect named "...billboard"
    except TRSphBillboard. Technique `CylBill` (`vsCylBillboardDirHemiPnt` + `psBillboardDefault`) - a cylindrical (upright) billboard.
    (at the audit: MISSING).
13. DONE (RasaEdit 0.4.10, OpenRasa 6577125: the per-effect forward alpha on the phase-translucent path too). **Forward TR alpha details**: OpenRasa's translucent path alpha is texture.a x vertex.a x MatDiffuse.a for every effect; the game's
    differs per effect (TRDiffMapVertColor `psNormal`: 2 x diffuse.a x vertex.a x MatDiffuse.a - 13 forward pieces; TRDiffMapDecMapVertColor
    / DetMapDecMap: diffuse.a x MatDiffuse.a without vertex alpha; TRDiffMapGlowMapVertColor 6 translucent pieces: plus the glow map). The
    fade band already distinguishes these (fadeAlphaMode 2-5); the phase-translucent path does not. (at the audit: PARTIAL).
14. DONE / N/A (checked 2026-11-04). TRPostFX_ScreenFilter DONE in OpenRasa (SCRF, 0716f55). `TRHighlight` (+ `PhaseHighlight`),
    `TRTargeting` (`VisBoundingShape`), `TRChromaKey`, `PalUIWater*` and `TRPlanarShadow` are DEAD in retail: their names occur only as
    files in effects.glm - not in tabula_rasa.exe (retail 1.16.5 or the 2007 PDB build; the exe's effect names are literal "<name>.fx"
    strings, none of these), not in any other archive (models, packages, particles), game.zip / trpython.zip or the UI export; no phase
    named "Highlight" is registered (the exe's only "Highlight" string is EditBox::Load's Highlight part, 0x00c10bc0). The ground-target
    decal uses ui_ground_targeting_object.geo's own pieces, the mouse-over target highlight is the UI's. Nothing to implement.
15. DONE in OpenRasa, N/A for RasaEdit (a debug path). **TRTerrainClient's `Terrain_Deferred_NormalGlowSpec` (TechniqueMode 1)**: traced
    2026-11-04 - TerrainVisualizerClient::Submit (0x0072a7b0) sets TechniqueMode 1 only on a deferred view (render mode 5) with render
    settings bit 16 set, which only `/dl_hqt` toggles (quality level 6); otherwise Terrain_Deferred. psTerrainDeferredHigh per layer (mask
    m): albedo rgb x m + glow.r, spec power = normal map alpha, glow.gb, spec intensity = extra map alpha, normal = the vertex shader's
    basis x (normal.xzy x 2 - 1), all x m, killed below 0.01, ONE / ONE; layers without maps use normal_standin_terrain.dds /
    default_black.dds (FUN_007423f0). Shared terrain.hlsl (`mode.x`); OpenRasa binds the per-layer arrays when bit 16 and deferred.
    Only 3 shipped layers carry real normal maps (Manhattan BaneFlesh x 2, Death Burrow Path-Stonefloor). NOT compared with a game frame.

RasaEdit-only differences (it shares the classification code with OpenRasa, so items 1-13 apply to both): RasaEdit is forward-only (no
G-buffer: `Renderer.cpp` has no G-buffer path; the shared `psGBuffer` / `deferred.hlsl` are OpenRasa's), forward-phase TR pieces get no
MatEmissive (OpenRasa's `forwardEmissive`, bb497a0; 48 of 224 shipped forward pieces set one), no `AdjustEmissive` / motion-blur
ghosts, no water-reflection extra.

## How each situation is handled (OpenRasa)

| Situation (game) | Game technique slot | OpenRasa path | Status |
|---|---|---|---|
| Opaque Pal* piece | RM 5 `PerPixelDeferred` / `PerPixelHWSkinDeferred` (`ps2x_BaseDeferred*`, `ps2x_DeferredDec*`) | `palDeferred`: albedo 2 x (diffuse + (Hue - 0.5) diffuse.a) x vertex colour, env cube, normal / gloss maps, glow, Pal decal | VERIFIED (albedo vs /dl_showdiffuse at McAllister; normals / spec views 2026-10-19; decal UNVERIFIED) |
| Opaque TR piece of a known effect | RM 5, one technique per effect | `trDescription` + `TrMaterial` (slots, env modes, bits) | VERIFIED for detail / decal / modifier / TRHair / env lerp shapes (Caves of Donn, bridge corridor, subway); spec power UNVERIFIED |
| Opaque piece of an effect `trDescription` does not know | RM 5 of that effect | plain textured x (vertex colour x 2 if "VertColor") | see the per-effect table (TRLava, PalMaterialNoMap, TRDiffMapVertColorNoFog, TRDiffuseDiffMap) |
| Additive TRAdditiveAnisoSpec* | RM 0 only (`AnisoPS` / `PS2x_AnisoDetDec`), SRCALPHA / ONE, no z write | `drawAnisoAdditive` | VERIFIED (hologram traces) |
| Additive plain TRAdditive* | RM 0 only (`PSAdditiveCompiled`, `PSAdditiveDetDet[Hue]Compiled`) | `AnisoMaterial::plain` | VERIFIED (glowstick in the fountain trace) |
| Opaque-effect piece with Phase Additive / Translucent | RM 0 forward technique of the effect, phase blend | `forwardLit` -> `drawAdditive` / `drawTranslucent`: diffuse + detail, forward hemi + combined dir light, + MatEmissive (static) | VERIFIED for TRDiffMapDetMapVertColor (waterfalls / wakes); others IMPLEMENTED-UNVERIFIED (items 3, 8, 9, 13 done) |
| Body in the distance fade band | RM 0 forward of the effect, SRCALPHA / INVSRCALPHA, MatDiffuse.a = fade | `drawFadingForward` (fadeAlphaMode 1-5), `setNextFading(6)` for Pal / TRHair | VERIFIED for TRDiffMapDiffMap* (fountain trace); others IMPLEMENTED-UNVERIFIED (DetGloss pair: item 2 done) |
| Skinned piece in a forward phase | RM 0 TM 1 (often a CF-10 `Fallback`) | the static forward path; MatEmissive dropped for skinned (correct for TRDiffMapDetMapVertColor's Fallback) | PARTIAL - other effects' skinned forward techniques not compared (see the appendix: most TM-1 forward techniques reuse the static PS) |
| Sun / placed-light shadow | RM 1 (`psShadowArray[AlphaTestEnable]`, `psShadowArrayDiffNorHeight`, `psShadowVCW[1]`, `psBillboardShadow`) | every lit opaque draw, alpha test on `alphaTest` pieces, sway applied | IMPLEMENTED-UNVERIFIED (items 6, 10 done) |
| Water | Water phase, TechniqueMode by the refraction setting | `water.hlsl` (refract / fallback / OpenRasa's optional reflection) | VERIFIED (Bootcamp basin, Alia Das pond) |
| Refraction shells | RM 0 `Refract` / `RefractSkinned` (CF 75) | `refract.hlsl` | VERIFIED (hologram tube) |
| Billboard sprites | RM 0 `TRSphBillboard_Default` | `queueBillboards` -> particle batch | VERIFIED (Caves of Donn logos); the 45 Opaque-phase pieces are Molder tool models only (N/A) |
| Sky layers | Sky phase; TREmissive* RM 0 (no deferred technique), additive ones RM 0 | `queueSky` | VERIFIED for the dome / clouds / stars (Alia Das sky trace); other layer pieces with their RM 0 technique (item 5, IMPLEMENTED-UNVERIFIED) |
| Terrain | `TRTerrainClient` `Terrain_Deferred` (+ `_NormalGlowSpec` mode 1), `Terrain_ShadowMap` | `terrain.hlsl` | VERIFIED (layer blending, holes); NormalGlowSpec (debug, `/dl_hqt`) in OpenRasa (item 15) |
| Transporter overlays | `TRTransporter` / `TRTransporter2` | `transporter.hlsl` | IMPLEMENTED-UNVERIFIED (TRNS not compared with a game frame) |
| Beams / tracers | `TRBeam`, `TRSurfaceTrace` | Beams (particle batch), tracer strips | TRBeam VERIFIED (Kraftwerks lightning); tracers IMPLEMENTED-UNVERIFIED (blend) |
| Particles | `PalParticleSystem` (sprite), `...Aligned`, `...Oriented`; `...Point` / `...Line` | ParticleSim | sprite / aligned / oriented VERIFIED in parts; point / line N/A (0 shipped groups) |
| Fake shadows | `TRFuzzyBlobShadow` / TRSurfaceTrace | OpenRasa `queueBlobShadows` | IMPLEMENTED-UNVERIFIED (RasaEdit: none) |
| Light passes, composite, AA, debug views | `TRHemiLight`, `TRDirLight`, `TRPointLight`, `TRSpotLight`, `TRPlaneLight`, `TRHDRComposite`, `TRAntiAlias`, `PalUIDeferred` | `deferred.hlsl` / `lighting.hlsli`, AntiAliasPass | VERIFIED (light-buffer comparisons, shadow traces) |
| UI | `PalUIDefault`, `PalUIColoredRect`, `PalUIMultiTex[Add]`, `TRUIAdditiveAlpha`, `TRUIBackgroundMask`, `TRUIRadarMask` | UiCanvas | VERIFIED (fountain trace UI draws) |

## Per-effect coverage (every effect a shipped piece uses)

Counts: pieces (static / skinned); phases as set on the pieces ("default" = the effect's). "Deferred", "Forward", "Shadow" = the game's
chosen technique for that slot and OpenRasa's state. Full technique / pass / state data per effect is in the appendix.

| Effect | Pieces (st / sk) | Phases | Deferred (RM 5) | Forward (RM 0) | Shadow (RM 1) | OpenRasa |
|---|---|---|---|---|---|---|
| PalDiffNormalGlossEnvGlowHue | 2,019 (537 / 1,482) | default 2,019 | `ps2x_BaseDeferredNoParallaxHue[1]` | `ps2x_BaseHemiDirNoParallaxHue[1]` + point pass | `psShadowArrayDiffNorHeight[AT]` | deferred VERIFIED; fade (mode 6) IMPLEMENTED-UNVERIFIED; the forward point-light pass in the fade: UNVERIFIED |
| PalDiff_NorHeight_Gloss_Env_Parallax | 1,870 (1,726 / 144) | default | `ps2x_BaseDeferredNoParallax[0]` (no parallax - checked: no height sample) | `ps2x_BaseHemiDirNoParallax[0]` | DiffNorHeight | as above |
| PalDiffNormalGlossEnvDecHue | 1,701 (1,308 / 393) | default; 1 skinned Additive | `ps2x_DeferredDecNoParallaxHue[0]` | `ps2x_BaseHemiDirDecNoParallaxHue[0]` | DiffNorHeight | deferred VERIFIED (decal UNVERIFIED); the Additive piece: item 8 done |
| TRAdditiveDiffMapDetMapDecMapVertColor | 1,149 (873 / 276) | default Additive; 2 Translucent, 1 Opaque | none | `PSAdditiveDetDetCompiled` (skinned pass FOGENABLE 0) | none | VERIFIED (plain additive). Skinned passes set FOGENABLE 0 where the static one leaves fog to the device - whether skinned additive pieces are unfogged in game: UNVERIFIED |
| TRDiffMapDetGlossMapEnvMapDecMapVertColor | 1,125 (1,057 / 68) | default | inline 936 B (env by detail.a x MatSpecular.z, before decal) | inline 832 B, alpha v0.a x MatDiffuse.a | `psShadowArray[AT]` | deferred VERIFIED (lerp shapes); fade IMPLEMENTED-UNVERIFIED (item 2 done) |
| TRDiffMapVertColor | 1,117 (922 / 195) | default; Additive 6, Translucent 7 | `psDiffMapVertColorArry[AT]` | `PerVertex` `psNormal[AT]` (2 x diffuse.a x v0.a x MatDiffuse.a) | `psShadowArray[AT]` | deferred VERIFIED-ish (cut-out 0.45); forward IMPLEMENTED-UNVERIFIED (item 13 done) |
| PalDiff_NorHeight_Gloss_Env_Dec_Parallax | 1,025 (935 / 90) | default; 1 Translucent | `ps2x_DeferredDec` | `ps2x_BaseHemiDirDec` | DiffNorHeight | deferred VERIFIED; the Translucent piece: item 8 done |
| TRAdditiveAnisoSpecMapDiffMapVertColor | 844 (765 / 79) | default Additive; Translucent 6 | none | `AnisoPS` (static CF 10, skinned CF 30) | none | VERIFIED |
| TRSphBillboard | 844 (844 / 0) | Additive 799, Opaque 45 | `psBillboardDeferred` | `psBillboardDefault` | `psBillboardShadow` | VERIFIED (forward); the 45 Opaque pieces are Molder tool models (N/A); casts no sun shadow - right: the Additive phase is above the shadow views' 1.75 cutoff (item 10) |
| TRDiffMapDiffMapDecMapVertColor | 839 (828 / 11) | default | `psDiffDiffVertDeferredArray[2]` | `psDiffDiffVertArray[1]` (CF 15) | `psShadowArray[AT]` | VERIFIED (deferred and fade band) |
| TRAdditiveAnisoSpecMapDiffMapDetMapDecMapVertColor | 784 (620 / 164) | default Additive | none | `PS2x_AnisoDetDec` | none | VERIFIED (hologram) |
| TRDiffMapGlowMapHueVertColor | 757 (1 / 756; 738 LOD > 0) | default | `ps2xDeferred[0]` (hue, glow map on UV 0, spec power MatSpecular.x / 255) | `ps2xNormal` per pixel | DiffNorHeight | IMPLEMENTED-UNVERIFIED (item 7 done) |
| PalDiffNormalGlossEnvVertColor | 715 (672 / 43) | default | `ps2x_BaseDeferredNoParallax[0]` | `ps2x_BaseHemiDirNoParallax[0]` | DiffNorHeight | as Pal |
| TRDiffMapDiffMapDetMapVertColor | 594 (591 / 3) | default | `psDiffDiffVertDeferredArray[0]` | `psDiffDiffVertArray[0]` | `psShadowArray[AT]` | VERIFIED (fountain trace rocks) |
| TRDiffMapDecMapVertColor | 576 (554 / 22) | default; 1 Translucent | `psPixelShaderDeferred[AT]` | `PerVertex` `psPixelShader` | `PerVertexShadowMap` (CF 60) | VERIFIED (decals); fade mode 3 IMPLEMENTED-UNVERIFIED |
| TRDiffMapDetMapDecMapVertColor | 400 (392 / 8) | default 359; Additive 29, Translucent 12 | static only: `psPixelShaderDeferred[AT]`; **no skinned deferred / shadow technique** | static `psPixelShader`; skinned `Fallback` `psDiffDetailVertBasic2` | static only | deferred VERIFIED; forward IMPLEMENTED-UNVERIFIED (item 9 done); the 2 opaque skinned pieces: which technique the game uses with no RM 5 / TM 1 technique is NOT traced |
| TRDiffMapVertColorWave | 313 (313 / 0) | default Flora | `psWaveDeferred[1]` (CF 50) | `psWaveLegacy[1]` (CF 70), alpha test 64 | `psShadowVCW[1]` | VERIFIED (sway in game) |
| TRRefract | 309 (185 / 124) | default Refraction | none | `Refract` / `RefractSkinned` (CF 75); `Fallback` TechniqueMode 2 | none | VERIFIED |
| TRAdditiveDiffMapVertColor | 294 (244 / 50) | default Additive | none | `PSAdditiveCompiled` | none | VERIFIED |
| TRDiffGlossMapEnvMapVertColor | 253 (227 / 26) | default 161; Translucent 71, Additive 21 | `psGlossEnvVertexLitMatAlphaDeferred` | `psGlossEnvVertexLitMatAlpha` | `psShadowArray[AT]` | deferred IMPLEMENTED (envMode 3); forward IMPLEMENTED-UNVERIFIED (item 3 done) |
| PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax | 176 (159 / 17) | default 163; Translucent 13 | `ps2x_DeferredDecAlphaTest` | `ps2x_BaseHemiDirDecAlphaTest` | DiffNorHeight[1] (always cut) | deferred VERIFIED (cut 0.5); Translucent: item 8 done |
| TRDiffMapGlowMapVertColor | 175 (174 / 1) | default; Translucent 6 | static `ps2xDeferred[AT]` (glow + t4, spec power clamp(t5.x) / 255); no skinned | static `ps2xNormal[AT]`; skinned Fallback | static only | IMPLEMENTED (glow, UV set by GlowTexCoord); Translucent: item 13 done |
| TRHair | 161 (0 / 161) | default | `ps2x_BaseDeferredAlphaTestNoParallaxHue[0]` (cut on normal.a) | same family (forward) | DiffNorHeight[1] (cut on diffuse.a) | deferred VERIFIED; shadow IMPLEMENTED-UNVERIFIED (item 6 done); fade UNVERIFIED |
| TRDiffMapDetMapVertColor | 120 (113 / 7) | default 68; Translucent 37, Additive 15 | static `psPixelShaderDeferred[AT]`; no skinned | static `psPixelShader`; skinned `Fallback` | static only | VERIFIED (deferred and forward phases) |
| TRDiffMapDetGlossMapDecMapEnvMapVertColor | 115 (104 / 11) | default | inline 936 B (env after decal) | inline 832 B, alpha v0.a x MatDiffuse.a | `psShadowArray[AT]` | deferred VERIFIED; fade IMPLEMENTED-UNVERIFIED (item 2 done) |
| TRLava | 93 (93 / 0) | default Water | none | `LavaTecDefaultTechnique` / `LavaTec` (mode 2) | none | IMPLEMENTED-UNVERIFIED (item 1 done: LavaTec) |
| TRWaterReflectRefract | 80 (80 / 0) | default Water | none | `WaterRefract` (mode 0), `WaterReflectRefract` (1, never chosen - see CLAUDE.md), `WaterFallback` (2) | none | VERIFIED |
| PalMaterialNoMap | 75 (75 / 0) | default | `psMaterialNoMapDeferred` (albedo MatDiffuse x 0.5) | `psMaterialNoMapDefault` + point pass | **none** | IMPLEMENTED-UNVERIFIED (item 4) |
| TREmissiveDiffMapVertColor | 60 (59 / 1) - all sky models | default Emissive | **none** | `psNormal` (unlit) | `psShadowArray[AT]` | VERIFIED as sky layers (TREmissive dome / clouds) |
| PalDiffAlphaNormalGlossEnvGlowHue | 49 (36 / 13) | default | `ps2x_BaseDeferredAlphaTestNoParallaxHue[3]` | `ps2x_BaseHemiDirAlphaTestNoParallaxHue[3]` | DiffNorHeight[1] | VERIFIED (memory-tree cut-outs) |
| TRDiffMapVertColorNoFog | 46 (46 / 0) - front-end scenes only | default | `psDiffMapVertColor[AT]` | `psDiffMapVertColor[AT]`, FOGENABLE 0 | **none** | IMPLEMENTED-UNVERIFIED (front-end forward scene, VERIFIED layout); no shadow (item 10 done) |
| PalDiff_NorHeight_Gloss_Env_Glow_Parallax | 24 (14 / 10) | default | `ps2x_BaseDeferredNoParallax[1]` | `ps2x_BaseHemiDirNoParallax[1]` | DiffNorHeight | as Pal |
| PalDiffAlpha_NorHeight_Gloss_Env_Glow_Parallax | 14 (4 / 10) | default 13; Translucent 1 | `ps2x_BaseDeferredAlphaTestNoParallax[1]` | `..._AlphaTestNoParallax[1]` | DiffNorHeight[1] | as Pal; Translucent: item 8 done |
| PalDiffAlphaNormalGlossEnvDecHue | 14 (13 / 1) | default | `ps2x_DeferredDecAlphaTestHue[1]` | `ps2x_BaseHemiDirDecAlphaTestHue[1]` | DiffNorHeight[1] | as Pal |
| TREmissiveDiffMapDetMapDecMapVertColor | 9 (9 / 0) - sky mattes | default Emissive | none | `psPixelShader` (detail, decal, MatDiffuse, MatEmissive) | static only | IMPLEMENTED-UNVERIFIED (item 5) |
| TRCylBillboard | 2 (2 / 0) | Additive | `psBillboardDeferred` | `CylBill` `psBillboardDefault` | `psBillboardShadow` | IMPLEMENTED-UNVERIFIED (item 12 done) |
| TRDiffuseDiffMap | 2 (2 / 0) - `flora_foreas_gen_plant06_v02`, `ui_ground_targeting_object` | default 1; Additive 1 | `psDeferred[AT]` | `psNormal[AT]` (unlit VS `vsStaticNoLight`) | none | IMPLEMENTED-UNVERIFIED (plain textured; its PS not disassembled); the ground-target decal is not drawn by OpenRasa (CLAUDE.md) |
| TRSkyAdditiveDiffMapVertColor | 2 (2 / 0) - sun glow / halo | default Additive | none | `PSAdditiveMatDiffuseCompiled` | none | IMPLEMENTED-UNVERIFIED (item 5 done) |
| TRAdditiveDiffMapDetMapDecMapVertColorHue | 1 | default Additive | none | `PSAdditiveDetDetHueCompiled` | none | IMPLEMENTED (hue on plain additive) |
| PalDiffMap | 1 (`prop_hum_seismicdevice_v02`) | default Particle | none (`tec0`, no annotations) | inline unlit PS, two-sided | none | IMPLEMENTED-UNVERIFIED (item 11 done) |
| PalDiffMapVertColor | 1 (`prop_brann_trubine_01_v03`) | - | **no such effect file in effects.glm** | - | - | N/A (what the engine does with a missing effect is NOT traced) |

## Effects no shipped model piece uses

Engine / pass effects (handled as noted in the situation table): TRHemiLight, TRDirLight, TRPointLight, TRSpotLight, TRPlaneLight,
TRHDRComposite, TRAntiAlias, PalUIDeferred, TRTerrainClient, TRWaterReflectClip, TRBeam, TRSurfaceTrace, TRTransporter, TRTransporter2,
TRFuzzyBlobShadow, PalParticleSystem*, Sky, Phase*, PalGlobalEffect, the UI effects. Never loaded by retail (item 14): TRHighlight,
PhaseHighlight, TRTargeting, TRChromaKey, PalUIWater*, TRPlanarShadow; TROcclusionQuery (no SDL GPU equivalent needed). Tool / debug only (N/A): TRMolder*, TRWalkAble, TRNoWalk,
TRTerrainHighlight[WS], TRToolLine, ToolLight, PalTool*, PalVisible*, PalViewBackground, PalUIDebug, PalUIMipMapLegend, TRTerrain (the
tools' terrain). Model effects with no shipped piece (N/A): TREloh, TRDiffMapNormalMapGlossMapX2DecalMapVertColor, TRDiffMapNoLight,
PalDiffAlphaNormalGlossDecHue, PalDefaultTexturedEffect, TRMaterialNoMapStatic. RenderMode 4 techniques (`_WaterPenetrate*`, e.g. in
PalMaterialNoMap) - what pass uses RenderMode 4 is NOT traced.

Full list of non-model effect files and their techniques:

| Effect | File read | Techniques (debug RM 2 / 3 left out) |
|---|---|---|
| PalDefaultTexturedEffect | `PalDefaultTexturedEffectSP_2b.fxc` | DefaultTexturedEffect [RM 0 TM 0 TQ None] |
| PalDiffAlphaNormalGlossDecHue | `PalDiffAlphaNormalGlossDecHueSP_3.fxc` | PalDiffAlphaNormalGlossDecHue [RM 0 TM 0 TQ None], PalDiffAlphaNormalGlossDecHue [RM 0 TM 1 TQ None], PalDiffAlphaNormalGlossDecHue [RM 0 TM 0 TQ None], PalDiffAlphaNormalGlossDecHue [RM 5 TM 0 TQ None], PalDiffAlphaNormalGlossDecHue [RM 1 TM 0 TQ None], PalDiffAlphaNormalGlossDecHue [RM 0 TM 1 TQ None], PalDiffAlphaNormalGlossDecHue [RM 5 TM 1 TQ None], PalDiffAlphaNormalGlossDecHue [RM 1 TM 1 TQ None] |
| PalDiffGlossMapEnvMap | `PalDiffGlossMapEnvMapSP_2b.shc` | T0 |
| PalDiffMapMorphIndexed | `PalDiffMapMorphIndexedSP_2b.shc` | T0 |
| PalDiffMapMorphNonIndexed | `PalDiffMapMorphNonIndexedSP_2b.shc` | T0 |
| PalDiffMapSkin | `PalDiffMapSkinSP_2b.shc` | T0 |
| PalGlobalEffect | `PalGlobalEffectSP_2b.fxc` | GlobalEffect |
| PalParticleSystem | `PalParticleSystemSP_3.fxc` | tec0 [RM 0 TM 0 TQ None] |
| PalParticleSystemAligned | `PalParticleSystemAlignedSP_3.fxc` | tec0 [RM 0 TM 0 TQ None] |
| PalParticleSystemLine | `PalParticleSystemLineSP_3.fxc` | ParticleEffectLine |
| PalParticleSystemOriented | `PalParticleSystemOrientedSP_3.fxc` | tec0 [RM 0 TM 0 TQ None] |
| PalParticleSystemPoint | `PalParticleSystemPointSP_3.fxc` | ParticleEffectPoint |
| PalToolMaterialNoMap | `PalToolMaterialNoMapSP_2b.fxc` | _WaterPenetrate_NoMap [RM 4 TM 0 TQ None], _WaterPenetrate_HWSkinNoMap [RM 4 TM 1 TQ None], _WaterPenetrate_HWMorphNoMap [RM 4 TM 2 TQ None], _WaterPenetrate_HWMorphNoMapNonIndexed [RM 4 TM 3 TQ None], ToolMaterialNoMap [RM 0 TM 0 TQ None] |
| PalToolMaterialOutline | `PalToolMaterialOutlineSP_2b.fxc` | Outline_Static [RM 0 TM 0 TQ None], Outline_HWSkin [RM 0 TM 1 TQ None], Outline_HWMorphIndexed [RM 0 TM 2 TQ None], HWMorphDiffMap_PerVertexNonIndexed [RM 0 TM 3 TQ None] |
| PalUIColoredRect | `PalUIColoredRectSP_2b.fxc` | UIDefaultColoredRect |
| PalUIDebug | `PalUIDebugSP_2b.fxc` | Debug |
| PalUIDefault | `PalUIDefaultSP_2b.fxc` | UIDefault |
| PalUIDeferred | `PalUIDeferredSP_3.fxc` | UIDeferred |
| PalUIMipMapLegend | `PalUIMipMapLegendSP_2b.fxc` | UIMipMapLegend |
| PalUIMultiTex | `PalUIMultiTexSP_2b.fxc` | UIMultiTex |
| PalUIMultiTexAdd | `PalUIMultiTexAddSP_2b.fxc` | UIMultiTex |
| PalUIWaterBuildNormals | `PalUIWaterBuildNormalsSP_2b.fxc` | WaterBuildNormals |
| PalUIWaterStencilToColor | `PalUIWaterStencilToColorSP_2b.fxc` | UIWaterStencilToColor |
| PalUIWaterWavePropagate | `PalUIWaterWavePropagateSP_2b.fxc` | WaterWavePropagate |
| PalViewBackground | `PalViewBackgroundSP_2b.fxc` | ViewBackground |
| PalVisibleBoundingShape | `PalVisibleBoundingShapeSP_2b.fxc` | VisBoundingShape [RM 0 TM 0 TQ None] |
| PalVisibleNormal | `PalVisibleNormalSP_2b.fxc` | VisibleNormals [RM 0 TM 0 TQ None], HWSkinVisibleNormals [RM 0 TM 1 TQ None] |
| PalVisibleShadowVolume | `PalVisibleShadowVolumeSP_2b.fxc` | VisShadowVolume [RM 0 TM 0 TQ None] |
| PalWaterPenetrate | `PalWaterPenetrateSP_2b.shc` | T0 |
| PhaseAdditive | `PhaseAdditiveSP_2b.fxc` | tec0 |
| PhaseEmissive | `PhaseEmissiveSP_2b.fxc` | OpaquePhase |
| PhaseHighlight | `PhaseHighlightSP_2b.fxc` | HighlightPhase |
| PhaseHUD | `PhaseHUDSP_2b.fxc` | tec0 |
| PhaseOcclusionQuery | `PhaseOcclusionQuerySP_2b.fxc` | tec0 |
| PhaseOpaque | `PhaseOpaqueSP_2b.fxc` | OpaquePhase |
| PhaseParticle | `PhaseParticleSP_2b.fxc` | tec0 |
| PhaseTerrainFading | `PhaseTerrainFadingSP_2b.fxc` | tec0 |
| PhaseTranslucent | `PhaseTranslucentSP_2b.fxc` | TranslucentPhase |
| PhaseTRMolder3DUI | `PhaseTRMolder3DUISP_2b.fxc` | tec0 |
| PhaseUI | `PhaseUISP_2b.fxc` | UIPhase |
| PhaseWalkableSurfaces | `PhaseWalkableSurfacesSP_2b.fxc` | WalkableSurfacesPhase |
| Sky | `SkySP_2b.fxc` | SkyPhaseState |
| ToolLight | `ToolLightSP_2b.fxc` | ToolLight [RM 0 TM 0 TQ None] |
| TRAdditiveDiffMap | `TRAdditiveDiffMapSP_2b.shc` | T0 |
| TRAntiAlias | `TRAntiAliasSP_3.fxc` | tecAA |
| TRBeam | `TRBeamSP_2b.fxc` | tec0 [RM 0 TM 0 TQ None] |
| TRBillboard | `TRBillboardSP_2b.shc` | T0 |
| TRChromaKey | `TRChromaKeySP_2b.fxc` | ChromaKey |
| TRDiff_NorHeight_Gloss_Env_Parallax | `TRDiff_NorHeight_Gloss_Env_ParallaxSP_3.shc` | T0 |
| TRDiffMapNoLight | `TRDiffMapNoLightSP_3.fxc` | tec0 |
| TRDiffMapNormalMapGlossMapX2DecalMapVertColor | `TRDiffMapNormalMapGlossMapX2DecalMapVertColorSP_3.fxc` | TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Static_Normal [RM 0 TM 0 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Static_Deferred [RM 5 TM 0 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Static_Fallback [RM 0 TM 0 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Static_Shadow [RM 1 TM 0 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Skin_Normal [RM 0 TM 1 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Skin_Deferred [RM 5 TM 1 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Skin_Fallback [RM 0 TM 1 TQ None], TRDiffMapNormalMapGlossMapX2DecalMapVertColor_Skin_Shadow [RM 1 TM 1 TQ None] |
| TRDirLight | `TRDirLightSP_3.fxc` | DeferredDirLightWithSpec [RM 5 TM 0 TQ None] |
| TREloh | `TRElohSP_3.fxc` | ElohShader [RM 0 TM 0 TQ None], ElohShaderDeferred [RM 5 TM 0 TQ None], ElohShaderShadow [RM 1 TM 0 TQ None] |
| TRFuzzyBlobShadow | `TRFuzzyBlobShadowSP_3.fxc` | tec0 |
| TRHDRComposite | `TRHDRCompositeSP_2b.fxc` | Default [RM 5 TM 0 TQ None] |
| TRHemiLight | `TRHemiLightSP_2b.fxc` | DefaultHemi [RM 5 TM 0 TQ None] |
| TRHighlight | `TRHighlightSP_2b.fxc` | Highlight [RM 0 TM 0 TQ None], HighlightSkin [RM 0 TM 1 TQ None] |
| TRMaterialNoMapStatic | `TRMaterialNoMapStaticSP_2b.fxc` | MaterialNoMap_PerVertex [RM 0 TM 0 TQ None] |
| TRMolderTerrainBrush | `TRMolderTerrainBrushSP_2b.fxc` | TRMolderTerrainBrush [RM 0 TM 0 TQ None] |
| TRMolderWireframe | `TRMolderWireframeSP_2b.fxc` | tec0 |
| TRMolderWSGo | `TRMolderWSGoSP_2b.fxc` | tec0 |
| TRMolderWSOff | `TRMolderWSOffSP_2b.fxc` | tec0 |
| TRMolderWSSelect | `TRMolderWSSelectSP_2b.fxc` | WalkableSurface |
| TRNoWalk | `TRNoWalkSP_2b.fxc` | tecLegacy [RM 0 TM 0 TQ None], tecDeffered [RM 5 TM 0 TQ None] |
| TROcclusionQuery | `TROcclusionQuerySP_3.fxc` | OcclusionTesting |
| TRPlanarShadow | `TRPlanarShadowSP_2b.fxc` | PlanarShadow [RM 0 TM 0 TQ None], PlanarShadowSkin [RM 0 TM 1 TQ None] |
| TRPlaneLight | `TRPlaneLightSP_3.fxc` | DeferredPlaneLightWithSpec [RM 5 TM 0 TQ None] |
| TRPointLight | `TRPointLightSP_3.fxc` | DeferredWithSpec [RM 5 TM 0 TQ None] |
| TRPostFX_ScreenFilter | `TRPostFX_ScreenFilterSP_2b.fxc` | PostEffect_ScreenFilter, PostEffect_ScreenFilter |
| TRSpotLight | `TRSpotLightSP_3.fxc` | DeferredWithSpec [RM 5 TM 0 TQ None] |
| TRSurfaceTrace | `TRSurfaceTraceSP_3.fxc` | SurfaceTrace |
| TRTargeting | `TRTargetingSP_2b.fxc` | VisBoundingShape [RM 0 TM 0 TQ None] |
| TRTerrain | `TRTerrainSP_3.fxc` | Terrain_WithFading [RM 0 TM 0 TQ 0], Terrain_Normal [RM 0 TM 0 TQ 1], Terrain_Deferred [RM 5 TM 0 TQ 1] |
| TRTerrainClient | `TRTerrainClientSP_3.fxc` | Terrain_Normal [RM 0 TM 0 TQ None], Terrain_Deferred [RM 5 TM 0 TQ 0], Terrain_Deferred_NormalGlowSpec [RM 5 TM 0 TQ 1], Terrain_ShadowMap [RM 1 TM 0 TQ None] |
| TRTerrainHighlight | `TRTerrainHighlightSP_2b.fxc` | Highlight |
| TRTerrainHighlightWS | `TRTerrainHighlightWSSP_2b.fxc` | ShowWalkable |
| TRToolLine | `TRToolLineSP_2b.fxc` | ToolLine_Normal [RM 0 TM 0 TQ 0], ToolLine_Normal_SinglePass [RM 0 TM 0 TQ 2], ToolLine_Cull [RM 0 TM 0 TQ 1] |
| TRTransform | `TRTransformSP_3.shc` | T0 |
| TRTransporter | `TRTransporterSP_3.fxc` | PerVertexTransporter [RM 0 TM 0 TQ None], PerVertexTransporter [RM 0 TM 1 TQ None] |
| TRTransporter2 | `TRTransporter2SP_3.fxc` | PerVertexTransporter [RM 0 TM 0 TQ None], PerVertexTransporter [RM 0 TM 1 TQ None] |
| TRUIAdditiveAlpha | `TRUIAdditiveAlphaSP_2b.fxc` | UIDefault |
| TRUIBackgroundMask | `TRUIBackgroundMaskSP_2b.fxc` | UIBackgroundMaskDefault |
| TRUIRadarMask | `TRUIRadarMaskSP_2b.fxc` | UIRadarMaskDefault |
| TRWalkAble | `TRWalkAbleSP_2b.fxc` | tec0 |
| TRWaterReflectClip | `TRWaterReflectClipSP_2b.fxc` | WaterReflectClip [RM 0 TM 0 TQ 0], WaterInitAlpha [RM 0 TM 0 TQ 1] |

## Appendix: the game's technique per slot, every model effect (generated by `cov/tools/appendix.py` in the audit scratchpad)

RM 5 deferred, RM 0 forward, RM 1 shadow; TM 0 static, TM 1 skinned, TM 2 / 3 morphed (no shipped morph pieces); the third number is TechniqueMode. The first technique listed per slot is the game's choice by ComplexityFactor. `[A/B]` after a shader name = an array indexed by an expression of those parameters. States: SRCBLEND / DESTBLEND 2 ONE, 5 SRCALPHA, 6 INVSRCALPHA; CULLMODE 1 NONE, 3 CCW.

### PalDiffNormalGlossEnvGlowHue

File `PalDiffNormalGlossEnvGlowHueSP_3.fxc`; default Phase **Opaque**. Pieces 2019 in 1062 models (static 537: (default) 537; skinned 1482: (default) 1482); AlphaTestEnable true 0; LOD>0 / swap 99: 156. Example: `arch_brann_corridor_room_01_control_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffNormalGlossEnvGlowHue (60.0); also PalDiffNormalGlossEnvGlowHue (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVSNoParallax[0]` / `ps2x_BaseHemiDirNoParallaxHue[1]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVSNoParallax[0]` / `ps2x_PointLightsNoParallaxHue[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PalDiffNormalGlossEnvGlowHue (60.0); also PalDiffNormalGlossEnvGlowHue (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3BonesNoParallax[0]` / `ps2x_BaseHemiDirNoParallaxHue[1]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3BonesNoParallax[0]` / `ps2x_PointLightsNoParallaxHue[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PalDiffNormalGlossEnvGlowHue (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffNormalGlossEnvGlowHue (60.0) | PerPixelDeferred: `vs2x_OffsetVSNoParallax[0]` / `ps2x_BaseDeferredNoParallaxHue[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3BonesNoParallax[0]` / `ps2x_BaseDeferredNoParallaxHue[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiff_NorHeight_Gloss_Env_Parallax

File `PalDiff_NorHeight_Gloss_Env_ParallaxSP_3.fxc`; default Phase **Opaque**. Pieces 1870 in 659 models (static 1726: (default) 1726; skinned 144: (default) 144); AlphaTestEnable true 0; LOD>0 / swap 99: 64. Example: `arch_brann_corridor_coupler_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirNoParallax[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLights[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirNoParallax[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLights[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredNoParallax[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredNoParallax[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiffNormalGlossEnvDecHue

File `PalDiffNormalGlossEnvDecHueSP_3.fxc`; default Phase **Opaque**. Pieces 1701 in 782 models (static 1308: (default) 1308; skinned 393: (default) 392, Additive 1); AlphaTestEnable true 0; LOD>0 / swap 99: 59. Example: `arch_brann_corridor_straight_01_4m_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffNormalGlossEnvDecHue (60.0); also PalDiffNormalGlossEnvDecHue (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVSNoParallax[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecNoParallaxHue[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVSNoParallax[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecNoParallaxHue[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PalDiffNormalGlossEnvDecHue (60.0); also PalDiffNormalGlossEnvDecHue (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecNoParallaxHue[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecNoParallaxHue[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PalDiffNormalGlossEnvDecHue (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffNormalGlossEnvDecHue (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffNormalGlossEnvDecHue (60.0) | PerPixelDeferred: `vs2x_OffsetVSNoParallax[CLIT/DecalTexCoord]` / `ps2x_DeferredDecNoParallaxHue[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffNormalGlossEnvDecHue (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/DecalTexCoord]` / `ps2x_DeferredDecNoParallaxHue[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRAdditiveDiffMapDetMapDecMapVertColor

File `TRAdditiveDiffMapDetMapDecMapVertColorSP_3.fxc`; default Phase **Additive**. Pieces 1149 in 977 models (static 873: (default) 871, Translucent 2; skinned 276: (default) 275, Opaque 1); AlphaTestEnable true 70; LOD>0 / swap 99: 5. Example: `arch_brann_corridor_instance_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | AdditiveDiffMapDetMapDecMapVertColor (30.0) | AdditiveDiffMapDetMapDecMapVertColor0: `vsAdditive_Array[DecalTexCoord/DetailTexCoord]` / `PSAdditiveDetDetCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | AdditiveDiffMapDetMapDecMapVertColorHWSkin (30.0) | AdditiveDiffMapDetMapDecMapVertColorSkin0: `vsAdditive_Skinned_Array[DecalTexCoord/DetailTexCoord]` / `PSAdditiveDetDetCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/2/0` | AdditiveDiffMapDetMapDecMapVertColorHWMorphedIndexed (30.0) | AdditiveDiffMapDetMapDecMapVertColorHWMorphedIndexed0: `vsAdditive_MorphedIndex_Array[DecalTexCoord/DetailTexCoord/gMaxWeightsPerVertex]` / `PSAdditiveDetDetCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### TRDiffMapDetGlossMapEnvMapDecMapVertColor

File `TRDiffMapDetGlossMapEnvMapDecMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 1125 in 758 models (static 1057: (default) 1057; skinned 68: (default) 68); AlphaTestEnable true 31; LOD>0 / swap 99: 19. Example: `arch_brann_corridor_coupler_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | DiffMapDetGlossMapEnvMapDecMapVertColor0 (30.0); also Fallback (10.0) | DiffMapDetGlossMapEnvMapDecMapVertColor0: `vsDiffDetDecEnvHemiDirPntArray[DecalTexCoord/DetailTexCoord/gNumPointLights]` / `(inline 832 bytes)` ZWRITEENABLE=0 |
| forward skinned `0/1/0` | PerVertexHWSkin (30.0); also Fallback (10.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor0: `vsSkinDiffDetDecEnvHemiDirPntArray[DecalTexCoord/DetailTexCoord/gNumPointLights]` / `(inline 832 bytes)` ZWRITEENABLE=0 |
| shadow static `1/0/0` | DiffMapDetGlossMapEnvMapDecMapVertColorShadowGen (30.0) | DiffMapDetGlossMapEnvMapDecMapVertColorShadow: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertexHWSkinShadow (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Shadow0: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | DiffMapDetGlossMapEnvMapDecMapVertColorDeferred0 (30.0) | DiffMapDetGlossMapEnvMapDecMapVertColorDeferred0: `vsDiffDetDecEnvDeferredArray[DecalTexCoord/DetailTexCoord]` / `(inline 936 bytes)` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertexHWSkinDeferred (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Deferred0: `vsSkinDiffDetDecEnvDeferredArray[DecalTexCoord/DetailTexCoord]` / `(inline 936 bytes)` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapVertColor

File `TRDiffMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 1117 in 853 models (static 922: (default) 909, Translucent 7, Additive 6; skinned 195: (default) 195); AlphaTestEnable true 320; LOD>0 / swap 99: 114. Example: `arch_hum_corr_room_column_small_4t.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0) | P0: `vsStaticHemiDirPntArray[CLIT/gNumPointLights]` / `psNormal[AlphaTestEnable/CLIT]` SRCBLEND=5 DESTBLEND=6 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0) | HemiDirectionalLightsInitial: `vsSkinHemiDirPntArray[CLIT/gNumPointLights]` / `psNormal[AlphaTestEnable/CLIT]` SRCBLEND=5 DESTBLEND=6 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PerVertex_Shadow (20.0) | P0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertex_SkinShadow (30.0) | HemiDirectionalLightsInitial: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertex_Deferred (20.0) | P0: `vsStaticDeferredArray[0]` / `psDiffMapVertColorArry[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertex_SkinDeferred (30.0) | HemiDirectionalLightsInitial: `vsSkinDeferredArray[0]` / `psDiffMapVertColorArry[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiff_NorHeight_Gloss_Env_Dec_Parallax

File `PalDiff_NorHeight_Gloss_Env_Dec_ParallaxSP_3.fxc`; default Phase **Opaque**. Pieces 1025 in 470 models (static 935: (default) 934, Translucent 1; skinned 90: (default) 90); AlphaTestEnable true 1; LOD>0 / swap 99: 24. Example: `arch_brann_barracks_01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDec` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_PointLightsDec` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDec` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_PointLightsDec` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelDeferred: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_DeferredDec` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_DeferredDec` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRAdditiveAnisoSpecMapDiffMapVertColor

File `TRAdditiveAnisoSpecMapDiffMapVertColorSP_3.fxc`; default Phase **Additive**. Pieces 844 in 726 models (static 765: (default) 758, Translucent 5, Additive 2; skinned 79: (default) 78, Translucent 1); AlphaTestEnable true 0; LOD>0 / swap 99: 18. Example: `arch_brann_barracks_01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (10.0) | Initial: `(inline 1100 bytes)` / `AnisoPS` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertexHWSkin (30.0) | Initial: `(inline 2908 bytes)` / `AnisoPS` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/2/0` | PerVertexHWMorphedIndexed (20.0) | Initial: `vsAniso_MorphedIndex_Array[CLIT/gMaxWeightsPerVertex]` / `AnisoPS` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### TRSphBillboard

File `TRSphBillboardSP_3.fxc`; default Phase **Translucent**. Pieces 844 in 426 models (static 844: Additive 799, Opaque 45; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `molder_adventure_launcher.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRSphBillboard_Default (30.0) | HemiDirLight: `vsSphBillboardDirHemiPnt[CLIT/gNumPointLights]` / `psBillboardDefault` CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | SphBillboard_Shadow (30.0) | HemiDirLight: `vsSphBillboardDirHemiPnt[3]` / `psBillboardShadow[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | SphBillboard_Deferred (30.0) | HemiDirLight: `vsSphBillboardDirHemiPnt[3]` / `psBillboardDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, forward skinned, shadow skinned.


### TRDiffMapDiffMapDecMapVertColor

File `TRDiffMapDiffMapDecMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 839 in 631 models (static 828: (default) 828; skinned 11: (default) 11); AlphaTestEnable true 0; LOD>0 / swap 99: 7. Example: `flora_arieki_plains_sackplant_01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiffMapDiffMapDecMapVertColor (15.0) | Normal0: `vsStatic3TexHemiDirPntArray[DecalTexCoord/ModifierTexCoord/gNumPointLights]` / `psDiffDiffVertArray[1]` ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiffMapDiffMapDecMapVertColorSkinned (15.0) | Normal0: `vsSkinned3Bones3TexHemiDirPntArray[DecalTexCoord/ModifierTexCoord/gNumPointLights]` / `psDiffDiffVertArray[1]` ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiffMapDiffMapDecMapVertColor_Shadow (15.0) | Shadow0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiffMapDiffMapDecMapVertColor_ShadowSkinned (15.0) | Shadow0: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiffMapDiffMapDecMapVertColor_Deferred (15.0) | Deferred0: `vsStatic3TexDeferredArray[DecalTexCoord/ModifierTexCoord]` / `psDiffDiffVertDeferredArray[2]` FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiffMapDiffMapDecMapVertColor_DeferredSkinned (15.0) | Deferred0: `vsSkinned3Bones3TexDeferredArray[DecalTexCoord/ModifierTexCoord]` / `psDiffDiffVertDeferredArray[2]` FOGENABLE=0 ALPHATESTENABLE=0 |

### TRAdditiveAnisoSpecMapDiffMapDetMapDecMapVertColor

File `TRAdditiveAnisoSpecMapDiffMapDetMapDecMapVertColorSP_3.fxc`; default Phase **Additive**. Pieces 784 in 672 models (static 620: (default) 619, Additive 1; skinned 164: (default) 164); AlphaTestEnable true 5; LOD>0 / swap 99: 10. Example: `arch_brann_outpost_waypoint_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0) | Initial: `vs2x_AnisoDetDec[DecalTexCoord/DetailTexCoord]` / `PS2x_AnisoDetDec` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertexHWSkin (40.0) | Initial: `vs2x_AnisoDetDec_Skinned[DecalTexCoord/DetailTexCoord]` / `PS2x_AnisoDetDec` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/2/0` | PerVertexHWMorphedIndexed (30.0) | Initial: `vsAniso_MorphedIndex_Array[DecalTexCoord/DetailTexCoord/gMaxWeightsPerVertex]` / `PS2x_AnisoDetDec` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### TRDiffMapGlowMapHueVertColor

File `TRDiffMapGlowMapHueVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 757 in 287 models (static 1: (default) 1; skinned 756: (default) 756); AlphaTestEnable true 4; LOD>0 / swap 99: 738. Example: `bane_vehicle_dropship.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiffMapGlowMapHueVertColor (60.0); also FXNAME (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVSNoParallax[CLIT/GlowTexCoord]` / `ps2xNormal` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVSNoParallax[CLIT/GlowTexCoord]` / `ps2xNormal_pt` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiffMapGlowMapHueVertColor (60.0); also FXNAME (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/GlowTexCoord]` / `ps2xNormal` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/GlowTexCoord]` / `ps2xNormal_pt` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiffMapGlowMapHueVertColor (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiffMapGlowMapHueVertColor (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiffMapGlowMapHueVertColor (60.0) | PerPixelDeferred: `vs2x_OffsetVSNoParallax[CLIT/GlowTexCoord]` / `ps2xDeferred[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiffMapGlowMapHueVertColor (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3BonesNoParallax[CLIT/GlowTexCoord]` / `ps2xDeferred[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiffNormalGlossEnvVertColor

File `PalDiffNormalGlossEnvVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 715 in 528 models (static 672: (default) 672; skinned 43: (default) 43); AlphaTestEnable true 0; LOD>0 / swap 99: 24. Example: `arch_brann_junkyard_bridge_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffNormalGlossEnvVertColor (60.0); also PalDiffNormalGlossEnvVertColor (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirNoParallax[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLights[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PalDiffNormalGlossEnvVertColor (60.0); also PalDiffNormalGlossEnvVertColor (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirNoParallax[0]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLights[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PalDiffNormalGlossEnvVertColor (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffNormalGlossEnvVertColor (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffNormalGlossEnvVertColor (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredNoParallax[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffNormalGlossEnvVertColor (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredNoParallax[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapDiffMapDetMapVertColor

File `TRDiffMapDiffMapDetMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 594 in 197 models (static 591: (default) 591; skinned 3: (default) 3); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `flora_arieki_goyter_01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiffMapDiffMapDetMapVertColor (15.0) | TRDiffMapDiffMapDetMapVertColor0: `vsStatic3TexHemiDirPntArray[DetailTexCoord/ModifierTexCoord/gNumPointLights]` / `psDiffDiffVertArray[0]` ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiffMapDiffMapDetMapVertColorSkinned (15.0) | TRDiffMapDiffMapDetMapVertColor0: `vsSkinned3Bones3TexHemiDirPntArray[DetailTexCoord/ModifierTexCoord/gNumPointLights]` / `psDiffDiffVertArray[0]` ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiffMapDiffMapDetMapVertColor_Shadow (15.0) | TRDiffMapDiffMapDetMapVertColor_Shadow0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiffMapDiffMapDetMapVertColor_ShadowSkinned (15.0) | TRDiffMapDiffMapDetMapVertColor_Shadow0: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiffMapDiffMapDetMapVertColor_Deferred (15.0) | TRDiffMapDiffMapDetMapVertColor_Deferred0: `vsStatic3TexDeferredArray[DetailTexCoord/ModifierTexCoord]` / `psDiffDiffVertDeferredArray[0]` FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiffMapDiffMapDetMapVertColor_DeferredSkinned (15.0) | TRDiffMapDiffMapDetMapVertColor_Deferred0: `vsSkinned3Bones3TexDeferredArray[DetailTexCoord/ModifierTexCoord]` / `psDiffDiffVertDeferredArray[0]` FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapDecMapVertColor

File `TRDiffMapDecMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 576 in 382 models (static 554: (default) 553, Translucent 1; skinned 22: (default) 22); AlphaTestEnable true 93; LOD>0 / swap 99: 8. Example: `arch_hum_boxing_fence_enclosure_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0); also Fallback (10.0) | P0: `vsStaticHemiDirPntArray[DecalTexCoord/gNumPointLights]` / `psPixelShader` ALPHATESTENABLE=0 ALPHAREF=127 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0); also Fallback (10.0) | HemiDirectionalLightsInitial: `vsSkinHemiDirPntArray[DecalTexCoord/gNumPointLights]` / `psPixelShader` ALPHATESTENABLE=0 ALPHAREF=127 |
| shadow static `1/0/0` | PerVertexShadowMap (60.0) | ShadowStatic: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertex_ShadowMapDeferred (60.0) | ShadowSkinned: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (30.0) | P0: `vsStaticDeferredArray[CLIT/DecalTexCoord]` / `psPixelShaderDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertex_SkinDeferred (30.0) | Deferred: `vsSkinDeferredArray[CLIT/DecalTexCoord]` / `psPixelShaderDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapDetMapDecMapVertColor

File `TRDiffMapDetMapDecMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 400 in 192 models (static 392: (default) 357, Additive 23, Translucent 12; skinned 8: Additive 6, (default) 2); AlphaTestEnable true 62; LOD>0 / swap 99: 1. Example: `arch_brann_barracks_01_v01_destroyed.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0); also Fallback (10.0) | P0: `vsStatic3TexHemiDirPntArray[DecalTexCoord/DetailTexCoord/gNumPointLights]` / `psPixelShader` ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | Fallback (10.0) | P0: `vsBasicSkin2TexVertColor[DetailTexCoord/gNumPointLights]` / `psDiffDetailVertBasic2` ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PerVertexShadow (30.0) | P0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (30.0) | P0: `vsStatic3TexDeferredArray[DecalTexCoord/DetailTexCoord]` / `psPixelShaderDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, shadow skinned.


### TRDiffMapVertColorWave

File `TRDiffMapVertColorWaveSP_3.fxc`; default Phase **Flora**. Pieces 313 in 273 models (static 313: (default) 313; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 36. Example: `arch_hum_manmade_broken_tile01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (70.0) | Wave: `vsWaveArray[gNumPointLights]` / `psWaveLegacy[1]` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 ZWRITEENABLE=1 ALPHATESTENABLE=1 ALPHAREF=64 |
|  `0/0/1` | PerVertexInstanced (1.0) | WaveInstanced: `vsWaveArrayInstanced[gNumPointLights]` / `psWaveLegacy[1]` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 ZWRITEENABLE=1 ALPHATESTENABLE=1 ALPHAREF=64 |
| shadow static `1/0/0` | PerVertexShadow (60.0) | ShadowStatic: `vsShadowVCW` / `psShadowVCW[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `1/0/1` | PerVertexShadowInstanced (1.0) | ShadowStatic: `vsShadowVCWInstanced` / `psShadowVCW[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (50.0) | Wave: `vsWaveDeferred` / `psWaveDeferred[1]` ALPHABLENDENABLE=0 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `5/0/1` | PerVertexDeferredInstanced (1.0) | WaveInstanced: `vsWaveDeferredInstanced` / `psWaveDeferred[1]` ALPHABLENDENABLE=0 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, forward skinned, shadow skinned.


### TRRefract

File `TRRefractSP_3.fxc`; default Phase **Refraction**. Pieces 309 in 260 models (static 185: (default) 185; skinned 124: (default) 124); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `arch_brann_corridor_room_01_control_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | Refract (75.0) | WaterReflectRefract: `vsTable[CLIT/DeferredMode]` / `psTable[CLIT/DeferredMode]` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 ALPHAREF=0 |
|  `0/0/2` | Fallback (10.0) | P0: `vsBasicStaticTexVertColorNoLight` / `fallbackPixelShader` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 ALPHAREF=0 |
| forward skinned `0/1/0` | RefractSkinned (75.0) | WaterReflectRefract: `vsTableSkinned3Bone[CLIT/DeferredMode]` / `psTable[CLIT/DeferredMode]` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 ALPHAREF=0 |
|  `0/1/2` | Fallback_Skin (10.0) | P0: `vsBasicSkinTexVertColorNoLight` / `fallbackPixelShader` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=0 ALPHATESTENABLE=0 ALPHAREF=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### TRAdditiveDiffMapVertColor

File `TRAdditiveDiffMapVertColorSP_3.fxc`; default Phase **Additive**. Pieces 294 in 277 models (static 244: (default) 244; skinned 50: (default) 50); AlphaTestEnable true 7; LOD>0 / swap 99: 1. Example: `arch_brann_outpost_waypoint_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0) | P0: `vsAdditiveDiff` / `PSAdditiveCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0) | P0: `vsAdditiveDiff_Skinned` / `PSAdditiveCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### TRDiffGlossMapEnvMapVertColor

File `TRDiffGlossMapEnvMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 253 in 221 models (static 227: (default) 152, Translucent 56, Additive 19; skinned 26: Translucent 15, (default) 9, Additive 2); AlphaTestEnable true 0; LOD>0 / swap 99: 2. Example: `arch_brann_corridor_room_01_panopticon_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0); also Fallback (10.0) | LightAndEnv: `vsDiffEnvHemiDirPntArray[TextureTransformFlags0/gNumPointLights]` / `psGlossEnvVertexLitMatAlpha`  |
| forward skinned `0/1/0` | PerVertexHWSkin (30.0); also Fallback (10.0) | LightAndEnv: `vsSkinDiffEnvHemiDirPntArray[TextureTransformFlags0/gNumPointLights]` / `psGlossEnvVertexLitMatAlpha`  |
| shadow static `1/0/0` | PerVertexShadow (30.0) | LightAndEnv: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertexHWSkinShadow (30.0) | LightAndEnv: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (30.0) | LightAndEnv: `vsDiffEnvPntDeferredArray[CLIT/TextureTransformFlags0]` / `psGlossEnvVertexLitMatAlphaDeferred` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertexHWSkinDeferred (30.0) | LightAndEnv: `vsSkinDiffEnvPntDeferredArray[CLIT/TextureTransformFlags0]` / `psGlossEnvVertexLitMatAlphaDeferred` FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax

File `PalDiffAlpha_NorHeight_Gloss_Env_Dec_ParallaxSP_3.fxc`; default Phase **Opaque**. Pieces 176 in 148 models (static 159: (default) 154, Translucent 5; skinned 17: (default) 9, Translucent 8); AlphaTestEnable true 1; LOD>0 / swap 99: 2. Example: `arch_brann_barracks_01_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0); also PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecAlphaTest` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixel_PointLights: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecAlphaTest` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| forward skinned `0/1/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0); also PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecAlphaTest` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecAlphaTest` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| shadow static `1/0/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0) | PerPixelDeferred: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_DeferredDecAlphaTest` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffAlpha_NorHeight_Gloss_Env_Dec_Parallax (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_DeferredDecAlphaTest` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapGlowMapVertColor

File `TRDiffMapGlowMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 175 in 162 models (static 174: (default) 168, Translucent 6; skinned 1: (default) 1); AlphaTestEnable true 7; LOD>0 / swap 99: 6. Example: `arch_hum_fort_fence_holo_post_v02.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (60.0); also Fallback (10.0) | P0_TRDiffMapGlowMapVertColor: `vsStaticHemiDirPntArray[GlowTexCoord/gNumPointLights]` / `ps2xNormal[AlphaTestEnable/CLIT]` ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | Fallback (10.0) | P0: `vsBasicSkin[CLIT/gNumPointLights]` / `psDiffVertBasic` ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PerVertexShadow (20.0) | P0_TRDiffMapGlowMapVertColor: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (60.0) | P0_TRDiffMapGlowMapVertColor: `vsStaticDeferredArray[GlowTexCoord]` / `ps2xDeferred[AlphaTestEnable/CLIT]` FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, shadow skinned.


### TRHair

File `TRHairSP_3.fxc`; default Phase **Opaque**. Pieces 161 in 87 models (static 0: -; skinned 161: (default) 161); AlphaTestEnable true 0; LOD>0 / swap 99: 56. Example: `creature_arieki_brann_f_incurable_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRHair (60.0); also TRHair (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirAlphaTestNoParallaxHue[0]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLightsAlphaTestNoParallaxHue[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| forward skinned `0/1/0` | TRHair (60.0); also TRHair (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirAlphaTestNoParallaxHue[0]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLightsAlphaTestNoParallaxHue[0]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| shadow static `1/0/0` | TRHair (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRHair (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRHair (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredAlphaTestNoParallaxHue[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRHair (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredAlphaTestNoParallaxHue[0]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapDetMapVertColor

File `TRDiffMapDetMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 120 in 111 models (static 113: (default) 68, Translucent 37, Additive 8; skinned 7: Additive 7); AlphaTestEnable true 4; LOD>0 / swap 99: 0. Example: `arch_hum_fort_auction_house_v01_destroyed.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0); also Fallback (10.0) | P0: `vsStaticHemiDirPntArray[DetailTexCoord/gNumPointLights]` / `psPixelShader` ALPHATESTENABLE=0 ALPHAREF=127 |
| forward skinned `0/1/0` | Fallback (10.0) | P0: `vsBasicSkin2TexVertColor[DetailTexCoord/gNumPointLights]` / `psDiffDetailVertBasic2` ALPHATESTENABLE=0 ALPHAREF=127 |
| shadow static `1/0/0` | PerVertexShadow (30.0) | P0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertexDeferred (30.0) | P0: `vsStaticDeferredArray[CLIT/DetailTexCoord]` / `psPixelShaderDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, shadow skinned.


### TRDiffMapDetGlossMapDecMapEnvMapVertColor

File `TRDiffMapDetGlossMapDecMapEnvMapVertColorSP_3.fxc`; default Phase **Opaque**. Pieces 115 in 83 models (static 104: (default) 104; skinned 11: (default) 11); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `arch_hum_runi_hospital_v01_destroyed.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiffMapDetGlossMapDecMapEnvMapVertColor (30.0); also Fallback (10.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor0: `vsDiffDetDecEnvHemiDirPntArray[DecalTexCoord/DetailTexCoord/gNumPointLights]` / `(inline 832 bytes)`  |
| forward skinned `0/1/0` | PerVertexHWSkin (30.0); also Fallback (10.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor0: `vsSkinDiffDetDecEnvHemiDirPntArray[DecalTexCoord/DetailTexCoord/gNumPointLights]` / `(inline 832 bytes)`  |
| shadow static `1/0/0` | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Shadow (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Shadow0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertexHWSkinShadow (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Shadow0: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Deferred (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Deferred0: `vsDiffDetDecEnvDeferredArray[DecalTexCoord/DetailTexCoord]` / `(inline 936 bytes)` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertexHWSkinDeferred (30.0) | TRDiffMapDetGlossMapDecMapEnvMapVertColor_Deferred0: `vsSkinDiffDetDecEnvDeferredArray[DecalTexCoord/DetailTexCoord]` / `(inline 936 bytes)` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRLava

File `TRLavaSP_3.fxc`; default Phase **Water**. Pieces 93 in 57 models (static 93: (default) 93; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `terra_arieki_cavern_rocky_room_lava_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | LavaTecDefaultTechnique (79.0) | LavaPassDefaultTech: `vsBasicStaticTexVertColorNoLight` / `PS_LavaCompiled[2]` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=1 ALPHATESTENABLE=0 |
|  `0/0/2` | LavaTec (79.0); also LavaTecFallback (79.0) | LavaPass: `VS_LavaCompiled[DecalTexCoord/EmissiveTexCoord/VolumeMapTexCoord]` / `PS_LavaCompiled[CLIT/DeferredMode]` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=1 FOGENABLE=1 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, forward skinned, shadow static, shadow skinned.


### TRWaterReflectRefract

File `TRWaterReflectRefractSP_3.fxc`; default Phase **Water**. Pieces 80 in 75 models (static 80: (default) 80; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `item_canister_bane_v02.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | WaterRefract (75.0); also WaterRefract (74.0) | WaterFillAlpha: `(inline 480 bytes)` / `(inline 144 bytes)` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0<br>WaterDiffuse: `VS3WaterShaderArray[NormalMap0TexCoord/NormalMap1TexCoord/VolMapTexCoord]` / `PS3_DiffuseRefractCompiled[CLIT/DeferredMode/gFogEnable]` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/0/1` | WaterReflectRefract (80.0); also WaterReflectRefract (79.0) | WaterFillAlpha: `(inline 480 bytes)` / `(inline 144 bytes)` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0<br>WaterDiffuse: `VS3WaterShaderArray[NormalMap0TexCoord/NormalMap1TexCoord/VolMapTexCoord]` / `PS3_DiffuseRefractReflectCompiled[CLIT/DeferredMode/gFogEnable]` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/0/2` | WaterFallback (50.0); also WaterFallbackNoSPec (10.0) | WaterFallbackPassZero: `VSWaterShaderArray[NormalMap0TexCoord/NormalMap1TexCoord/VolMapTexCoord]` / `PS_DiffuseCompiled[CLIT/DeferredMode]` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=6 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0<br>WaterFallbackSpecular: `VSWaterShaderArray[NormalMap0TexCoord/NormalMap1TexCoord/VolMapTexCoord]` / `(inline 1392 bytes)` ALPHABLENDENABLE=1 SRCBLEND=2 DESTBLEND=2 CULLMODE=1 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, forward skinned, shadow static, shadow skinned.


### PalMaterialNoMap

File `PalMaterialNoMapSP_2b.fxc`; default Phase **Opaque**. Pieces 75 in 49 models (static 75: (default) 75; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `creature_neph_nergal_chair_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | MaterialNoMap_PerVertex_VShader (20.0) | Standard: `vsVertHemiDirPntArrayNoMap[CLIT/gNumPointLights]` / `psMaterialNoMapDefault` <br>PntLightsRepeat: `vsVertPntArrayNoMap[CLIT/gNumPointLights]` / `psMaterialNoMapDefault` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 |
| forward skinned `0/1/0` | HWSkinDiffGlow_PerVertex (35.0) | HemiAndInitialLights: `vsSkinVertHemiDirPntArrayNoMap[CLIT/gNumPointLights]` / `psMaterialNoMapDefault` <br>AdditionalPointLightsRepeat: `vsSkinVertPntArrayNoMap[CLIT/gNumPointLights]` / `psMaterialNoMapDefault` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 |
|  `0/2/0` | MaterialNoMap_PerVertex_Morph (35.0) | HemiAndInitialLights: `vsMorphVertHemiDirPntArrayNoMapIndexed[CLIT/gMaxWeightsPerVertex/gNumPointLights]` / `psMaterialNoMapDefault` <br>AdditionalPointLightsRepeat: `vsMorphVertPntArrayNoMapIndexed[gMaxWeightsPerVertex/gNumPointLights]` / `psMaterialNoMapDefault` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 |
|  `0/3/0` | MaterialNoMap_PerVertex_MorphNonIndexed (35.0) | HemiAndInitialLights: `vsMorphVertHemiDirPntArrayNoMapNonIndexed[CLIT/gMaxWeightsPerVertex/gNumPointLights]` / `psMaterialNoMapDefault` <br>AdditionalPointLightsRepeat: `vsMorphVertPntArrayNoMapNonIndexed[gMaxWeightsPerVertex/gNumPointLights]` / `psMaterialNoMapDefault` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 |
|  `4/0/0` | _WaterPenetrate_NoMap (10.0) | StaticStatePass: `None` / `None` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 ZFUNC=2 FOGENABLE=0 ALPHATESTENABLE=0<br>DrawPenetrationDepthInfo: `VS2x_WaterPenetrateNoMap` / `PS2x_WaterPenetrateNoMap` CULLMODE=3 ZWRITEENABLE=1 ZFUNC=2 STENCILENABLE=0<br>DrawSurfacePenetrationInfo: `VS2x_WaterPenetrateNoMap` / `PS2x_WaterPenetrateNoMap` CULLMODE=1 ZWRITEENABLE=0 ZFUNC=8 STENCILENABLE=1 |
|  `4/1/0` | _WaterPenetrate_HWSkinNoMap (20.0) | StaticStatePass: `None` / `None` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 ZFUNC=2 FOGENABLE=0 ALPHATESTENABLE=0<br>DrawPenetrationDepthInfo: `VS2x_WaterPenetrateNoMap_Skin3Bones` / `PS2x_WaterPenetrateNoMap` CULLMODE=3 ZWRITEENABLE=1 ZFUNC=2 STENCILENABLE=0<br>DrawSurfacePenetrationInfo: `VS2x_WaterPenetrateNoMap_Skin3Bones` / `PS2x_WaterPenetrateNoMap` CULLMODE=1 ZWRITEENABLE=0 ZFUNC=8 STENCILENABLE=1 |
|  `4/2/0` | _WaterPenetrate_HWMorphNoMap (20.0) | StaticStatePass: `None` / `None` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 ZFUNC=2 FOGENABLE=0 ALPHATESTENABLE=0<br>DrawPenetrationDepthInfo: `VS2x_WaterPenetrateNoMap_Morph[CLIT/gMaxWeightsPerVertex]` / `PS2x_WaterPenetrateNoMap` CULLMODE=3 ZWRITEENABLE=1 ZFUNC=2 STENCILENABLE=0<br>DrawSurfacePenetrationInfo: `VS2x_WaterPenetrateNoMap_Morph[CLIT/gMaxWeightsPerVertex]` / `PS2x_WaterPenetrateNoMap` CULLMODE=1 ZWRITEENABLE=0 ZFUNC=8 STENCILENABLE=1 |
|  `4/3/0` | _WaterPenetrate_HWMorphNoMapNonIndexed (20.0) | StaticStatePass: `None` / `None` ALPHABLENDENABLE=0 SRCBLEND=2 DESTBLEND=1 ZFUNC=2 FOGENABLE=0 ALPHATESTENABLE=0<br>DrawPenetrationDepthInfo: `VS2x_WaterPenetrateNoMap_MorphNonIndexed[CLIT/gMaxWeightsPerVertex]` / `PS2x_WaterPenetrateNoMap` CULLMODE=3 ZWRITEENABLE=1 ZFUNC=2 STENCILENABLE=0<br>DrawSurfacePenetrationInfo: `VS2x_WaterPenetrateNoMap_MorphNonIndexed[CLIT/gMaxWeightsPerVertex]` / `PS2x_WaterPenetrateNoMap` CULLMODE=1 ZWRITEENABLE=0 ZFUNC=8 STENCILENABLE=1 |
| deferred static `5/0/0` | MaterialNoMap_PerVertex_VShaderDeferred (20.0) | Standard: `vsVertColorDeferred` / `psMaterialNoMapDeferred` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, shadow static, shadow skinned.


### TREmissiveDiffMapVertColor

File `TREmissiveDiffMapVertColorSP_3.fxc`; default Phase **Emissive**. Pieces 60 in 40 models (static 59: (default) 59; skinned 1: (default) 1); AlphaTestEnable true 3; LOD>0 / swap 99: 0. Example: `arch_hum_dropship_crate_interior.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0); also Fallback (10.0) | P0: `vsStaticNoLightVertColor` / `psNormal` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 ALPHATESTENABLE=0 ALPHAREF=1 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0); also Fallback_Skin (20.0) | P0: `vsSkinNoLightVertColor` / `psNormal` ALPHABLENDENABLE=0 SRCBLEND=5 DESTBLEND=6 ALPHATESTENABLE=0 ALPHAREF=1 |
| shadow static `1/0/0` | PerVertex_Shadow (30.0) | P0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PerVertex_SkinShadow (30.0) | P0: `vsSkinShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned.


### PalDiffAlphaNormalGlossEnvGlowHue

File `PalDiffAlphaNormalGlossEnvGlowHueSP_3.fxc`; default Phase **Opaque**. Pieces 49 in 36 models (static 36: (default) 36; skinned 13: (default) 13); AlphaTestEnable true 0; LOD>0 / swap 99: 3. Example: `arch_wardenbot_corridor_coupler_01_16m_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0); also PalDiffAlphaNormalGlossEnvGlowHue (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirAlphaTestNoParallaxHue[3]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLightsAlphaTestNoParallaxHue[3]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| forward skinned `0/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0); also PalDiffAlphaNormalGlossEnvGlowHue (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirAlphaTestNoParallaxHue[3]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLightsAlphaTestNoParallaxHue[3]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| shadow static `1/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredAlphaTestNoParallaxHue[3]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredAlphaTestNoParallaxHue[3]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TRDiffMapVertColorNoFog

File `TRDiffMapVertColorNoFogSP_3.fxc`; default Phase **Opaque**. Pieces 46 in 6 models (static 46: (default) 46; skinned 0: -); AlphaTestEnable true 40; LOD>0 / swap 99: 0. Example: `ui_fe_char_create.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0); also BelowSpec (20.0) | P0: `vsStaticHemiDirPntArray[gNumPointLights]` / `psDiffMapVertColor[AlphaTestEnable/CLIT]` FOGENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0) | HemiDirectionalLightsInitial: `vsSkinHemiDirPntArray[gNumPointLights]` / `psDiffMapVertColor[AlphaTestEnable/CLIT]` FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PerVertex (20.0) | P0: `vsStaticDeferredArray[gNumPointLights]` / `psDiffMapVertColor[AlphaTestEnable]` FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PerVertex_Skin (30.0) | HemiDirectionalLightsInitial: `vsSkinDeferredArray[gNumPointLights]` / `psDiffMapVertColor[AlphaTestEnable]` FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: shadow static, shadow skinned.


### PalDiff_NorHeight_Gloss_Env_Glow_Parallax

File `PalDiff_NorHeight_Gloss_Env_Glow_ParallaxSP_3.fxc`; default Phase **Opaque**. Pieces 24 in 20 models (static 14: (default) 14; skinned 10: (default) 10); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `creature_bane_linker_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirNoParallax[1]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLights[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirNoParallax[1]` ZWRITEENABLE=0 ALPHATESTENABLE=0<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLights[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredNoParallax[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredNoParallax[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiffAlpha_NorHeight_Gloss_Env_Glow_Parallax

File `PalDiffAlpha_NorHeight_Gloss_Env_Glow_ParallaxSP_3.fxc`; default Phase **Opaque**. Pieces 14 in 8 models (static 4: (default) 3, Translucent 1; skinned 10: (default) 10); AlphaTestEnable true 0; LOD>0 / swap 99: 2. Example: `creature_bane_xanx_holograph_eloh.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[0]` / `ps2x_BaseHemiDirAlphaTestNoParallax[1]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixel_PointLights: `vs2x_OffsetVS[0]` / `ps2x_PointLightsAlphaTest[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| forward skinned `0/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0); also TRDiff_NorHeight_Gloss_Env_Parallax (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseHemiDirAlphaTestNoParallax[1]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_PointLightsAlphaTest[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| shadow static `1/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelDeferred: `vs2x_OffsetVS[0]` / `ps2x_BaseDeferredAlphaTestNoParallax[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | TRDiff_NorHeight_Gloss_Env_Parallax (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[0]` / `ps2x_BaseDeferredAlphaTestNoParallax[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### PalDiffAlphaNormalGlossEnvDecHue

File `PalDiffAlphaNormalGlossEnvDecHueSP_3.fxc`; default Phase **Opaque**. Pieces 14 in 3 models (static 13: (default) 13; skinned 1: (default) 1); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `human_pau_orson_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0); also PalDiffAlphaNormalGlossEnvGlowHue (10.0) | PerPixel_HemiDirectionalInitial: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecAlphaTestHue[1]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixel_PointLights: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecAlphaTestHue[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| forward skinned `0/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0); also PalDiffAlphaNormalGlossEnvGlowHue (10.0) | PerPixelHWSkin_HemiDirectionalInitial: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_BaseHemiDirDecAlphaTestHue[1]` ZWRITEENABLE=0 ALPHATESTENABLE=1<br>PerPixelHWSkin_PointLights: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_PointLightsDecAlphaTestHue[1]` ALPHABLENDENABLE=1 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=1 |
| shadow static `1/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelShadowMap: `vsStaticShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow skinned `1/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinShadowMap: `vsSkinShadowDiffNorHeight` / `psShadowArrayDiffNorHeight[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelDeferred: `vs2x_OffsetVS[CLIT/DecalTexCoord]` / `ps2x_DeferredDecAlphaTestHue[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred skinned `5/1/0` | PalDiffAlphaNormalGlossEnvGlowHue (60.0) | PerPixelHWSkinDeferred: `vs2x_OffsetVS_Skin3Bones[CLIT/DecalTexCoord]` / `ps2x_DeferredDecAlphaTestHue[1]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

### TREmissiveDiffMapDetMapDecMapVertColor

File `TREmissiveDiffMapDetMapDecMapVertColorSP_3.fxc`; default Phase **Emissive**. Pieces 9 in 9 models (static 9: (default) 9; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `sky_arieki_default_erdas_matte.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (30.0); also Fallback (10.0) | P0: `vsStatic3TexVertColor[DecalTexCoord/DetailTexCoord]` / `psPixelShader` ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | Fallback_Skin (20.0) | P0: `vsBasicSkin2TexVertColorNoLight[CLIT/DetailTexCoord]` / `psFallbackShader` ALPHATESTENABLE=0 |
| shadow static `1/0/0` | PerVertex (30.0) | P0: `vsStaticShadow` / `psShadowArray[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow skinned.


### TRCylBillboard

File `TRCylBillboardSP_3.fxc`; default Phase **Translucent**. Pieces 2 in 1 models (static 2: Additive 2; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `arch_eloh_logos_pcgamer_v01.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | CylBill (30.0) | HemiDirLight: `vsCylBillboardDirHemiPnt[CLIT/gNumPointLights]` / `psBillboardDefault` CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |
| shadow static `1/0/0` | CylBillboard_Shadow (30.0) | HemiDirLight: `vsCylBillboardDirHemiPnt[3]` / `psBillboardShadow[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |
| deferred static `5/0/0` | CylBillboard_Deferred (30.0) | HemiDirLight: `vsCylBillboardDirHemiPnt[3]` / `psBillboardDeferred[AlphaTestEnable/CLIT]` CULLMODE=1 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred skinned, forward skinned, shadow skinned.


### TRDiffuseDiffMap

File `TRDiffuseDiffMapSP_3.fxc`; default Phase **Opaque**. Pieces 2 in 2 models (static 2: (default) 1, Additive 1; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `flora_foreas_gen_plant06_v02.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0) | P0: `vsStaticNoLight` / `psNormal[AlphaTestEnable/CLIT]`  |
| forward skinned `0/1/0` | PerVertex_Skin (30.0) | HemiDirectionalLightsInitial: `vsSkinNoLight` / `psNormal[AlphaTestEnable/CLIT]`  |
| deferred static `5/0/0` | PerVertex_Deferred (20.0) | P0: `vsStaticNoLight` / `psDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 |
| deferred skinned `5/1/0` | PerVertex_SkinDeferred (30.0) | HemiDirectionalLightsInitial: `vsSkinNoLight` / `psDeferred[AlphaTestEnable/CLIT]` ALPHABLENDENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: shadow static, shadow skinned.


### TRSkyAdditiveDiffMapVertColor

File `TRSkyAdditiveDiffMapVertColorSP_3.fxc`; default Phase **Additive**. Pieces 2 in 2 models (static 2: (default) 2; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `sky_arieki_default_sun_glow.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | PerVertex (20.0) | P0: `vsAdditiveDiff` / `PSAdditiveMatDiffuseCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | PerVertex_Skin (30.0) | P0: `vsAdditiveDiff_Skinned` / `PSAdditiveMatDiffuseCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.


### PalDiffMap

File `PalDiffMapSP_3.fxc`; default Phase **Particle**. Pieces 1 in 1 models (static 1: (default) 1; skinned 0: -); AlphaTestEnable true 0; LOD>0 / swap 99: 0. Example: `prop_hum_seismicdevice_v02.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
|  `none/none/0` | tec0 (None) | P0: `vsStaticNoLight` / `(inline 208 bytes)` ALPHABLENDENABLE=1 SRCBLEND=0 DESTBLEND=0 CULLMODE=1 ZWRITEENABLE=0 |

No technique for: deferred static, deferred skinned, forward static, forward skinned, shadow static, shadow skinned.


### TRAdditiveDiffMapDetMapDecMapVertColorHue

File `TRAdditiveDiffMapDetMapDecMapVertColorHueSP_3.fxc`; default Phase **Additive**. Pieces 1 in 1 models (static 1: (default) 1; skinned 0: -); AlphaTestEnable true 1; LOD>0 / swap 99: 0. Example: `arch_hum_outpost_fence_entrance_v01_forcefield_hued.geo`.

| Slot (RM/TM/TechMode) | Technique (CF) | Passes: VS / PS / states |
|---|---|---|
| forward static `0/0/0` | AdditiveDiffMapDetMapDecMapVertColorHue (30.0) | AdditiveDiffMapDetMapDecMapVertColorHue0: `vsAdditive_Array[DecalTexCoord/DetailTexCoord]` / `PSAdditiveDetDetHueCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 ALPHATESTENABLE=0 |
| forward skinned `0/1/0` | AdditiveDiffMapDetMapDecMapVertColorHueHWSkin (30.0) | AdditiveDiffMapDetMapDecMapVertColorHueSkin0: `vsAdditive_Skinned_Array[DecalTexCoord/DetailTexCoord]` / `PSAdditiveDetDetHueCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |
|  `0/2/0` | AdditiveDiffMapDetMapDecMapVertColorHueHWMorphedIndexed (30.0) | AdditiveDiffMapDetMapDecMapVertColorHueHWMorphedIndexed0: `vsAdditive_MorphedIndex_Array[DecalTexCoord/DetailTexCoord/gMaxWeightsPerVertex]` / `PSAdditiveDetDetHueCompiled` ALPHABLENDENABLE=1 SRCBLEND=5 DESTBLEND=2 ZWRITEENABLE=0 FOGENABLE=0 ALPHATESTENABLE=0 |

No technique for: deferred static, deferred skinned, shadow static, shadow skinned.

