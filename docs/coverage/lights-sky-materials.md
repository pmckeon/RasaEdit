# Coverage: lights, skies and material parameters

Audit of 2026-11-04 (read-only). Data: `E:\Games\Tabula Rasa 1.16.5.0 - Dev\data` - lights.glm (157 `.ltmp`), the 77 map folders'
`lights.xml`, sky.glm (144 files, 143 `<SkyData>` + the legacy `<FogData>` one), every `.geo` in mesh01-10.glm (7,240 models, 18,749
pieces, 41 effects). Code: RasaEdit `src/SceneView.cpp` (`loadModel` ~1737-2266, `modifiedLight` 1089, sky lighting 1185-1290,
`queueSkyLayers` 3059), `external/trformats/sky.cpp` (`readSky` 132, `readLights` 192, modifiers ~630); OpenRasa
`src/scene/SceneView.cpp` (same structure: loadModel ~2650-3130, modifiedLight ~1250, `queueSkyLayers` ~4200),
`external/trformats/sky.cpp` (differs from RasaEdit's only by the BackColor / ConeAngle / PenumbraAngle modifiers).

Survey scripts (scratchpad, not in the repository): `cov/survey_xml.py` (ltmp / lightsxml / sky), `cov/geoparams.py` (every EFCT /
PARM chunk of every .geo).

Status key: **VERIFIED** = CLAUDE.md records a check against the game (screenshot / apitrace / in game); **IMPL** = implemented, not
checked against the game (UNVERIFIED); **PARTIAL**; **MISSING** = read nowhere or read but unused; **N/A** = nothing to reproduce
(constant in the data, a default, or dead in the engine). "RE" = RasaEdit, "OR" = OpenRasa. Where both share code the status is the
same unless stated.

## Ranked gaps (most visible first)

Status updated 2026-11-04 after the fixes (the tag at the start of each gap); the RE / OR columns are the audit's.

| # | Gap | Where seen | RE | OR |
|---|---|---|---|---|
| 1 | DONE (RasaEdit 0.4.6, OpenRasa 576633d). **TRLava has no shader.** 93 pieces / 57 models (`terra_arieki_lava_lake_*`, `_lava_river_*`, cavern lava). Its VolumeMapTexture, EmissiveTexture (+ EmissiveTexCoord / Address), ModifierTexture, DecalTexture, ClampDepth, TexCoordTransform3 are never read; `trDescription` does not know `trlava`, so the piece falls to the generic deferred path (diffuse only, no vertex colour) - and `part.lavaForward` (SceneView.cpp 2131 RE / 3004 OR) sits inside `if (trDesc.known)`, so it is never set (dead code). The lava surfaces of every Arieki lava map are drawn as flat lit textures. | Arieki lava maps | MISSING | MISSING |
| 2 | DONE (RasaEdit 0.4.7 sun halo / mattes; 0.4.21 / OpenRasa 9b2da0b every other layer piece with its forward technique). **Sky layers with other effects are not drawn.** `queueSkyLayers` draws only TREmissive* and TRAdditive*/aniso pieces. Left out: `TRSkyAdditiveDiffMapVertColor` - the sun's halo / glow (`sky_foreas_default_sun_halo.geo`, `sky_arieki_default_sun_glow.geo`); `TRDiffMapVertColor` - `sky_concordia_fog_ring.geo` (7 Concordia-family skies) and `vfx_arieki_fog_billowing_sky_v01.geo`; the Pal piece of `sky_arieki_torden_mires_bane_mothership_v01.geo`. (`vfx_sky_shooting_star.geo`, named by 11 layers, is in no archive.) | every Foreas / Arieki day sky, Concordia horizon | MISSING | MISSING |
| 3 | DONE (RasaEdit 0.4.21, OpenRasa 9b2da0b). **PalMaterialNoMap draws white.** 75 pieces / 50 models, mostly weapons (`hp_hum_machinegun_*`, `hp_hum_polaritygun_*`, `hp_hum_propellant_gun_*`, `hp_forean_shotgun_physical`, `hp_hum_netgun_ice_v01`, `flaregun_flare`, `creature_neph_nergal_chair_v01`). The colour is MatDiffuse = MatAmbient (22 distinct colours, e.g. 0.345 0.780 0.882). No DiffuseTexture -> the renderer's `white_`; not `paldiff`, not VertColor, MatDiffuse rgb unused -> plain white. Its shader is not disassembled (UNVERIFIED how MatAmbient / MatSpecular / MatPower enter). | the player's / NPCs' guns | MISSING | MISSING |
| 4 | DONE (RasaEdit 0.4.10, OpenRasa 6577125). **Forward-phase pieces lose their decal (and Pal maps).** Translucent / Additive Phase pieces of non-TRAdditive effects keep only diffuse + detail (`forwardLit`); the decal of `TRDiffMapDetMapDecMapVertColor` (41 forward pieces), `TRDiffMapDecMapVertColor` (1), and the forward Pal pieces (`PalDiffAlpha_..._Dec_Parallax` Phase Translucent 13, `PalDiffNormalGlossEnvDecHue` Additive 1, `..._Glow_Parallax` 1) draw without their normal / gloss / decal / env maps (the Pal forward shaders are decoded only for the distance fade, mode 6). | waterfall foam, translucent fabrics / glass | PARTIAL | PARTIAL |
| 5 | DONE (RasaEdit 0.4.10). **Forward MatEmissive** (x gModulateScale 0.5) on TR forward pieces: OpenRasa adds it (static pieces only, SceneView.cpp 3075); RasaEdit not (790 of 1,023 forward pieces set grey 0.18, some colours up to 2.0). | glows on forward pieces, ability props | MISSING | IMPL |
| 6 | N/A (traced: m_bLensFlare is never read and no flare effect exists - dead in both builds). **Lens flares**: sky LightData `Flare` true in `sky_arieki_ligo_thunderhead.sky` and `sky_mycon_default.sky`. Not read. Engine path (SkyLight m_bLensFlare) NOT traced. | 2 skies | MISSING | MISSING |
| 7 | DONE (RasaEdit 0.4.9, OpenRasa a528fb1). **Map-light `Offset` ignored.** lights.xml: 63 point lights (53 x (0, 0.081, 0.169), 2 x (-0.89, 0.89, -3)) and 8 spots (6 x (0, -0.62, -0.62)). `readLights` stores it; only template (contact-point) lights use it (RE 2334 / OR 3261). Per "Lights on models" Offset is the light's child-node translation, so the light sits at Position + rot x Offset (UNVERIFIED for map lights). | up to 3 m misplaced lights | MISSING | MISSING |
| 8 | DONE (additive / aniso pieces RasaEdit 0.4.14, OpenRasa 1f46c67; the 2 TREmissive sun mattes and the water modifier RasaEdit 0.4.26, OpenRasa c512000 - TREmissiveDiffMapDetMapDecMapVertColor's PerVertex pass and TRWaterReflectRefract's ModifierTextureSampler read the Address parameters; no visible change: the textures are uniform at their edges). **Sampler address modes ignored.** `DiffuseAddressU/V`, `DetailAddress*`, `DecalAddress*`, `ModifierAddress*`, `EmissiveAddress*` are never read; every scene sampler repeats. Value 3 (CLAMP) on ~25 pieces: TRAdditiveDiffMapDetMapDecMapVertColor (4 diffuse, 7 detail, 1 decal), TRAdditiveDiffMapVertColor (6), aniso detail / diffuse V (4), TREmissiveDiffMapDetMapDecMapVertColor (2), TRSkyAdditive (2). Wrap vs clamp shows as a bright / dark seam at the edge of glow cards. Water's samplers are hard-wired as traced (VERIFIED). | edges of additive cards | MISSING | MISSING |
| 9 | DONE (RasaEdit 0.4.9 / 0.4.11, OpenRasa a528fb1 / c5c66a2). **Alpha cut-out value**: AlphaTestEnable pieces are tested on texture alpha only; the game kills on diffuse.a x vertex.a x MatDiffuse.a (TRDiffMapDetMapVertColor element 1) - thresholds 0.5 / 0.45 / 0.25 are right. Differs only where vertex alpha < 1. | cut-out edges | PARTIAL | PARTIAL |
| 10 | N/A (traced: no light class has the property; SetValue finds none). **ShadowBiasPercent** (48 templates: 0.5 - 15, two at 15.0) not read; the shadow tests use the traced fixed biases. Whether the engine scales its bias by it is NOT traced. | placed-light shadow acne / peter-panning | MISSING | MISSING |
| 11 | N/A (traced: no effect declares g_ShadowVertDisplacement). **g_ShadowVertDisplacement** (319 pieces over 13 effects, always 0.05) not read. Presumably a shadow-caster vertex push along the normal (UNVERIFIED - not disassembled). | sun-shadow acne on those pieces | MISSING | MISSING |
| 12 | DONE (RasaEdit 0.4.25, OpenRasa: TRasa::LightTriage traced - point lights only, RenderMode 0 / 2, at most 3 a body by Priority then distance; per-pass LightCount not applied). **Light `Priority`** (map points: 4,496 x 1.0, 106 x 0.5, 60 x 2.0; templates 0 - 3) not read. Its use in the engine (light / shadow selection?) is NOT traced; the traced shadow selection (distance - radius) does not use it. | which lights get shadows / drawn | MISSING | MISSING |
| 13 | N/A (traced: m_bManualAnimation / m_bManualByRot written, never read; layer Priority unused - draw order = file order). **Sky layer `AdjustAnimByRot`** (165 layers: clouds, mountain ranges, `sky_concordia_fog_ring`, the 128 grey domes) and `AdjustAnim` (all false) - PDB m_bManualByRot / m_bManualAnimation (the layer model's animation driven by the rotation?). Not read; meaning NOT traced. Also layer `Priority` (493 x 0, 324 x 10) unused (draw order = file order, checked in one trace). | cloud / mountain layer animation | MISSING | MISSING |
| 14 | OPEN (UNVERIFIED). **Spot `LocalOrientation` on map lights** (27 non-identity in lights.xml) ignored whenever WorldOrientation is present (always for spots/planes). Whether WorldOrientation already includes it is UNVERIFIED. | some spot aims | UNVERIFIED | UNVERIFIED |
| 15 | TRCylBillboard DONE (RasaEdit 0.4.17, OpenRasa 38cd8b0); TextureTransformFlags OPEN. Small ones: `TRCylBillboard` (2 pieces, `arch_eloh_logos_pcgamer_v01.geo`) skipped as a "billboard" helper; `TextureTransformFlags*` honoured only for TRDiffGlossMapEnvMapVertColor (13 TRDiffMapVertColor pieces and 5 others carry 0 = "no transform", which the code applies anyway - matters only if their transforms are not identity); `GlobeOrientation` (1 template) not read; `PalDiffMap`'s SrcBlend / DestBlend 2 / 2 (ONE / ONE, `prop_hum_seismicdevice_v02`) not read; RasaEdit lacks the Cone / Penumbra / BackColor modifiers OpenRasa has (no shipped file uses them). | | MISSING | MISSING / IMPL |

## 1. Lights

### 1.1 Files

- `.ltmp` (lights.glm, 157): LightImplPropsSpot 97, LightImplPropsPoint 59, LightImplPropsPlane 1; 39 `<Mod>` blocks, 51 tracks
  (IntensityModifier 36, RotationModifier 12, PositionModifier 2, ColorModifier 1), 580 keys.
- `lights.xml` (77 maps): LightImplPropsPoint 4,662, LightImplPropsSpot 1,094, LightImplPropsPlane 136 (5,892 lights); 3,388 `<Mod>`,
  4,315 tracks (IntensityModifier 3,148, RotationModifier 738, ColorModifier 257, PositionModifier 166, RangeModifier 6), 45,297
  keys. (Per CLAUDE.md 2,678 of the `<Mod>` blocks are LightID 0 = dead.)
- Tags / attributes: `<Light Type>` (fourcc = ImplTag), `<Mod LightID>`, `<Track>`, `<Keys><Key time weight>`.

### 1.2 Light properties

Counts: map = lights.xml lights carrying it, tpl = .ltmp. "RE/OR" status applies to both unless split.

| Property | Classes | map / tpl | Values seen | Status RE / OR | Notes / code |
|---|---|---|---|---|---|
| Name | all | 5892 / 157 | free text | N/A (editor shows / edits it) | |
| ID | all | 5892 / 157 | 64-bit | IMPL | `PlacedLight::id`; joins `<Mod LightID>`; ID 0 skipped (traced) |
| ImplTag / Type | all | all | LIPT 1279873108, LISP 1279873872, LIPL 1279873100 | IMPL | kind from the PropertyObject class |
| LightType | all | all | Point / Spot / Plane | N/A (redundant) | |
| RenderMode | all | all | point 1 x4079, 2 x575, 0 x8; spot / plane 1 | IMPL (mode 1 not on forward pieces VERIFIED on the fountain trace; 0 / 2 UNVERIFIED) | `renderMode`, slot w flag |
| Priority | all | all | 0.25 - 3 (mostly 1) | IMPL (forward triage, 0.4.25) | gap 12 |
| Enabled | all | all | all true | IMPL | `if (!light.enabled ...) return` |
| CastsShadows | all | all | point 122, spot 41, plane 11 true (map); tpl 63 spot / 20 point | VERIFIED (spot firing range, plane stairs, point command tent) | |
| ShadowQuality | all | all | 0 - 3 | VERIFIED (map sizes match the firing-range trace) | |
| ShadowOpacity | all | most | 0.5 - 1 | VERIFIED (tent lamps 0.5) | |
| ShadowSoftness | all | all | 0.25 - 10 | IMPL (g_ShadowSoftness = it; runtime value of the sun's NOT traced) | |
| ShadowBiasPercent | point / spot / plane | 0 / 48 (+1 plane tpl) | 0.5 - 15 | N/A (dead) | gap 10 |
| IsStatic | all | all | false: 10 point, 50 spot, 3 plane (map) | VERIFIED (characters only in non-static maps; stairs trace) | |
| Position | all | all | world (map) / ignored (tpl) | VERIFIED (map); template Position ignored - VERIFIED it is not where the light shows | |
| Offset | point, spot | all | 63 point / 8 spot non-zero (map); 1 tpl | IMPL (map lights since 0.4.9 / a528fb1) | gap 7 |
| WorldOrientation | spot, plane | all | quaternions | VERIFIED (flashlight / lamp frames = trace Light2World) | |
| LocalOrientation | point, spot | most | 62 point / 27 spot non-identity (map) | IMPL: point globe frame (VERIFIED identity for rotating map lights), template child rotation (VERIFIED at the medic tent / waypoint); map spots ignored | gap 14 |
| GlobeOrientation | point | 0 / 1 | identity | MISSING (value is identity: no effect) | |
| Color | all | all | 0 - 1 (13 map points at 2.0) | VERIFIED (light buffer matches at several places) | |
| BackColor | plane | 136 / 1 | 61 non-black | IMPL (plane shading disassembled; no capture with a back colour) | |
| Range | all | all | 0.7 - 110 | VERIFIED | |
| FalloffPercent | point, spot | all | 0 - 1 | VERIFIED (spot range fade fixed against image 286) | |
| FalloffPercentVec | plane | 136 / 1 | per axis | VERIFIED (stairs) - field order assumed | |
| Intensity | all | all | 0 - 35 | VERIFIED | |
| GlobeMapFile | point, spot, plane | point 64, spot 348 non-empty (map) | cube (`globe_*`) and 2D cookies (`globemap_human_flashlight`) | VERIFIED (Light_08 crystal globe; flashlight cookie frame) | plane always empty |
| ConeAngle / PenumbraAngle | spot | 1094 / 97 | 0 - 140 / 18 - 150 | VERIFIED | |
| Width / Length | plane | 136 / 1 | 1.5 - 250 | VERIFIED (stairs) | |

Contact-point overrides (`beginlight` ... `endlight` pairs in a .geo CPDF): any property by name - IMPL (`readLights(..., overrides)`).

### 1.3 Modifiers

| Class | Properties | map / tpl tracks | Status | Notes |
|---|---|---|---|---|
| (all) | Enabled | 4315 / 51 (801 Intensity tracks disabled) | IMPL (`if (!track.enabled) continue`) | |
| (all) | Keys time / weight, loop at the last key | | VERIFIED (Light_08 colour lerp to 3e-6; waypoint template 11 s turn; Magma Caverns Range r 0.975) | |
| IntensityModifier | Intensity1 / 2 | 3148 / 36 | VERIFIED | |
| ColorModifier | Color1 / 2 | 257 / 1 | VERIFIED (endpoint order) | |
| RotationModifier | RotationAxis | 738 / 12 | map point lights: identity (VERIFIED what the game does; why NOT understood); templates VERIFIED; map spots / planes IMPL (UNVERIFIED) | |
| PositionModifier | Offset1 / 2 | 166 / 2 | IMPL (endpoint order UNVERIFIED; added to Position) | |
| RangeModifier | Range1 / 2 | 6 (4 disabled) / 0 | VERIFIED in game (Magma Caverns) | |
| ConeAngleModifier / PenumbraAngleModifier / BackColorModifier | Angle1 / 2, Color1 / 2 | 0 / 0 | RE MISSING / OR IMPL (2007 PDB) | N/A for shipped data |

## 2. Skies (.sky)

144 files; 143 `<SkyData Version="3">` (one legacy `<FogData>`, used by no region - N/A). Classes: Skydata 143, GlobalLightData
143, LightData 426, LightKeyFrame 4,381, SkyLayerData 817, ColorKeyFrame 2,168, AlphaKeyFrame 74 (5 files), OffsetKeyFrame 195,
FogKeyFrame 658.

| Class / property | n | Values | Status RE / OR | Notes |
|---|---|---|---|---|
| Skydata.WeatherActive | 143 | all true | N/A (read, unused) | |
| LightData.Name / ID | 426 | | N/A | |
| LightData.Hemi | 426 | 258 true | VERIFIED | hemi sum (CombinedHemiLight) |
| LightData.RenderMode | 426 | 99 x159, 1 x124, 0 x114, 2 x29 | VERIFIED (mode 1 hemi only; layer lights all apply) | |
| LightData.Orientation | 426 | | IMPL: layer lights rotate it (VERIFIED sun direction; engine order 2026-11-01 UNVERIFIED in game); hemi ignores it (VERIFIED: shader uses world up) | |
| LightData.CastsShadows | 426 | 151 true | VERIFIED (Bane interior) | |
| LightData.Flare | 426 | 2 true | N/A (dead) | gap 6 |
| LightData.Active / Priority | 426 | all true / all 0 | N/A | |
| LightData.ShadowOpacity | 16 | 1.0 | N/A (the keys' ShadowOpacity is used - VERIFIED) | |
| LightKeyFrame.Time / Type (1-4) | 4381 | | VERIFIED | front / back / dir front / dir back |
| LightKeyFrame.Diffuse (b, g, r) | 4381 | | VERIFIED (byte order) | |
| LightKeyFrame.DiffuseColor | 4381 | = Diffuse reversed | N/A (redundant) | |
| LightKeyFrame.DIntensity | 4381 | 0 - 3.46 | VERIFIED (scalar + 0x14) | |
| LightKeyFrame.AIntensity / SIntensity / DBrightness | 4381 | SIntensity all 1; DBrightness derived | N/A (read, unused; engine uses DIntensity) | |
| LightKeyFrame.ShadowOpacity | 4381 | 0 - 1 (0.75 at noon in _tranz) | VERIFIED | type-3 track |
| SkyLayerData.Enabled | 817 | all true | IMPL | |
| SkyLayerData.ID | 817 | | N/A | |
| SkyLayerData.Priority | 817 | 0 / 10 | N/A (draw order = file order, checked in tabula_rasa.4.trace) | gap 13 |
| SkyLayerData.AdjustAnim / AdjustAnimByRot | 817 | false / 165 true | N/A (dead) | gap 13 |
| SkyLayerData.RotationAxis / RotsPerDay / InitialPitch / Yaw / Roll | 817 | | VERIFIED (dome matrix in trace 4; sun direction) | |
| SkyLayerData.UseFogColor | 817 | 462 true | VERIFIED (Luna Cavern dome MatDiffuse) | |
| SkyLayerData.DiffuseColor (packed b, g, r) | 817 | | VERIFIED (incl. green-into-blue engine quirk) | |
| SkyLayerData.Diffuse (float) | 786 | = DiffuseColor | N/A | |
| SkyLayerData.CloudTexture1 / 2 | 817 | all empty | N/A | |
| SkyLayerData.CloudVelocity1 / 2, CloudCastShadows, CloudRenders | 817 | CloudRenders true in sky_mycon_default only (textures empty) | N/A | |
| SkyLayerData.GeoFilename | 817 | 67 models | TREmissive / TRAdditive / aniso pieces VERIFIED (post-sky-phase snapshot at Alia Das); other effects with their forward technique IMPL-UNVERIFIED | gap 2 |
| SkyLayerData.ClassID | 817 | | N/A (GeoFilename used) | |
| SkyLayerData Lights (LightData in a layer) | | | VERIFIED (_tranz second light, 08:00) | |
| ColorKeyFrame.Color / Alpha / Time / ID | 2168 | Color.a = Alpha in all 2,168 | VERIFIED (alpha; rgb added to base, Luna Cavern) | |
| AlphaKeyFrame.Alpha / Time | 74 | | IMPL (colour (0,0,0) + Alpha) | |
| OffsetKeyFrame.X / Y / Z / Time | 195 | | IMPL (position argument UNVERIFIED) | |
| FogKeyFrame.Time / Color (b, g, r) | 658 | | VERIFIED | |
| FogKeyFrame.StartDist / EndDist | 655 | | VERIFIED (density 2.354 / (end - start), far-plane clamp on trace 7) | |
| FogKeyFrame.Used | 658 | all false | N/A | |
| FogKeyFrame.Density | 3 | 0.003 / 0.012 | N/A (engine derives density) | |
| Sky cross-fade (4 s) | | | VERIFIED (disassembly; video fits) | layer alpha weighting UNVERIFIED |

## 3. Material parameters

41 effects; 18,749 pieces. Keys with piece counts (all effects): MatDiffuse 18,746, TexCoordTransform0 18,618, DiffuseTexture 18,604,
AlphaTestEnable 17,426, DiffuseAddressU/V 17,339, TexCoordTransform1 10,658, ZWriteEnable 9,611, gBlendFade 8,517, NormalMapTexture 8,146,
MatSpecular 8,110, DecalTexCoord 8,007, DecalTexture 7,990, GlossMapTexture 7,743, DecalAddressU/V 7,709, TexCoordTransform2 7,569,
MatEmissive 6,672, Hue 5,299, DetailAddressU/V 5,137, DetailTexCoord 4,297, DetailTexture 4,287, GlowTexture 2,983, ModifierTexture
1,907, LightTexture 1,623, ModifierAddressU/V 1,512, ModifierTexCoord 1,433, Phase 1,081, MatPower 1,081, MatAmbient 963, GlowTexCoord
932, Hue2 556, DeferredMode 437, RefractionDisplacement 389, g_ShadowVertDisplacement 319, gFadeRate 313, gStartFadeDist 313, gSwayRate
311, gSwayAmplitude 287, TextureTransformFlags0 278, IsFading 256, AlphaBlendEnable 206, ClampDepth 172, TexCoordTransform3 171,
VolumeMapTexture 170, EmissiveTexture / TexCoord / AddressU/V 92, MatRefractColor 80, MatReflectColor 80, WaterReflectivity 80,
VolMapTexCoord 80, InvProjection 79, DefaultWaterDepth 79, VolumeDisplacement 79, NormalMap0TexCoord 79, NormalMap1TexCoord 79,
NormalMap1Texture 77, TextureTransformFlags1 6, TextureTransformFlags2 4, RippleSpeed 1, SrcBlend 1, DestBlend 1.

### 3.1 By parameter

| Parameter | Where / values | Status RE / OR | Notes |
|---|---|---|---|
| DiffuseTexture | all but PalMaterialNoMap | VERIFIED | |
| NormalMapTexture / GlossMapTexture | Pal*, TRHair, TRRefract, water | VERIFIED (/dl_shownormals, /dl_showspecpower shots 340-344) | |
| DecalTexture + DecalTexCoord | TR deferred, Pal*Dec*, aniso, plain additive | VERIFIED (Caves of Donn carvings; Pal decals vs shot 269) - forward pieces IMPL (gap 4 done) | |
| DetailTexture + DetailTexCoord | TR, aniso, additive | VERIFIED (bridge corridor) | |
| ModifierTexture + ModifierTexCoord | TRDiffMapDiffMap* (modifier blend), TRRefract (edge ramp), water (depth ramp) | VERIFIED (blend: Caves of Donn; refract tube; water) - TRLava MISSING | |
| GlowTexture + GlowTexCoord | Pal*Glow, TRDiffMapGlowMap* | IMPL (glow added after lighting) | |
| LightTexture | aniso (1,623) | VERIFIED (hologram trace per piece) | |
| EmissiveTexture / TexCoord / Address | TRLava (92) | IMPL (gap 1 done) | gap 1 |
| VolumeMapTexture | water 77 (VERIFIED), lava 93 (IMPL) | | |
| NormalMap1Texture, NormalMap0/1TexCoord, VolMapTexCoord | water | VERIFIED (basin, Alia Das pond) - other TexCoord values UNVERIFIED | |
| TexCoordTransform0-2 | TR / aniso / refract / forward / water | VERIFIED (MATRIX_COLUMNS; offsets) | |
| TexCoordTransform3 | water 79 (VERIFIED), lava 92 (IMPL) | | |
| TextureTransformFlags0-2 | 278 / 6 / 4 | PARTIAL (only TRDiffGlossMapEnvMapVertColor) | gap 15 |
| *AddressU / *AddressV | 1 wrap / 3 clamp | IMPL for additive / aniso (0.4.14), TREmissive Det/Dec and water Modifier (0.4.26); others repeat | gap 8 |
| MatDiffuse | 18,746 | alpha: VERIFIED (fade, aniso, additive); rgb: billboards (x0.5), TRRefract (x0.5), sky layers (computed, not the stored value) IMPL; Pal / TR deferred do not read it (VERIFIED); PalMaterialNoMap MISSING | gap 3 |
| MatAmbient | billboards (844), PalMaterialNoMap, a few TR | billboards IMPL; PalMaterialNoMap IMPL (0.4.21) | |
| MatEmissive | 6,672 | TR deferred (DetMapDecMap / DiffMapDiffMap) IMPL; TR forward IMPL in both (gap 5 done); billboards IMPL; sky computed | |
| MatSpecular | 8,110 | TR deferred spec power / intensity IMPL; aniso VERIFIED; water VERIFIED | |
| MatPower | 1,081 | water VERIFIED; billboards / TR not read (TR uses MatSpecular.x - disassembled) | N/A elsewhere |
| Hue | 5,299 (0.5 neutral; 5 pieces 0 0 0 0) | VERIFIED (Hue - 0.5; McAllister; TRHair) | |
| Hue2 | 556 | N/A - never drawn by any shipped technique (fx_2_0 parse) | |
| Phase | 1,081 (Additive 877, Translucent 158, Opaque 46) | VERIFIED (waterfall foam, Ranja Gorge) | |
| AlphaTestEnable | 17,426 | IMPL (thresholds per shader; TRDiffMapVertColor x vertex alpha) | gap 9 |
| AlphaBlendEnable | 206, all false | N/A | |
| ZWriteEnable | 9,611, all true | N/A (default) | |
| SrcBlend / DestBlend | 1 piece (PalDiffMap, 2 / 2) | IMPL (default phase Particle -> additive, 0.4.8) | gap 15 |
| gBlendFade | 8,517, all 1 | N/A (VERIFIED never set otherwise) | |
| gSwayRate / gSwayAmplitude | wave foliage | VERIFIED (sway frequencies in game, 2026-10-21) | |
| gFadeRate / gStartFadeDist / IsFading | wave, all 1e9 / 0 | N/A (disabled values) | |
| g_ShadowVertDisplacement | 319, 0.05 | N/A (no effect declares it) | gap 11 |
| RefractionDisplacement | TRRefract 309, water 80 | VERIFIED | |
| ClampDepth / VolumeDisplacement / MatRefractColor | water | VERIFIED | |
| DefaultWaterDepth | water 79 | N/A in deferred (thickness from depth); fallback forward object unused | |
| MatReflectColor / WaterReflectivity | water 80 | RE N/A (retail never reflects - VERIFIED in the assembly); OR IMPL as an optional extra | |
| InvProjection | water 79 (zeros) | N/A (engine-set) | |
| RippleSpeed | 1 | N/A (not in the traced shader) | |
| DeferredMode | refract / water / lava | N/A (selects the shader element the trace showed) | |

### 3.2 By effect

| Effect | Pieces | Status RE / OR | Missing pieces of it |
|---|---|---|---|
| PalDiffNormalGlossEnvGlowHue, PalDiff_NorHeight_Gloss_Env_Parallax, PalDiffNormalGlossEnvDecHue, PalDiff_NorHeight_Gloss_Env_Dec_Parallax, PalDiffNormalGlossEnvVertColor, PalDiffAlpha*, PalDiff_..._Glow_Parallax | 2019 / 1870 / 1701 / 1025 / 715 / 253 / 38 | VERIFIED (albedo, hue, env, decal) | forward-phase pieces (gap 4), g_ShadowVertDisplacement |
| TRAdditiveDiffMapDetMapDecMapVertColor[Hue], TRAdditiveDiffMapVertColor | 1149 + 1 / 295 | VERIFIED (glowstick) | clamp address (gap 8) |
| TRAdditiveAnisoSpecMapDiffMap[DetMapDecMap]VertColor | 844 / 784 | VERIFIED (hologram trace per piece) | |
| TRDiffMapDetGlossMapEnvMapDecMapVertColor, TRDiffMapDetGlossMapDecMapEnvMapVertColor | 1125 / 115 | VERIFIED (albedo shots) - reflection strength unmeasured | |
| TRDiffMapVertColor, TRDiffMapDecMapVertColor, TRDiffMapDetMapDecMapVertColor, TRDiffMapDetMapVertColor | 1117 / 576 / 400 / 120 | VERIFIED (deferred) | forward decal (gap 4), forward emissive RE (gap 5) |
| TRDiffMapDiffMapDecMapVertColor, TRDiffMapDiffMapDetMapVertColor | 839 / 594 | VERIFIED (modifier blend; fade band) | |
| TRDiffMapGlowMap[Hue]VertColor | 175 / 757 | IMPL | |
| TRDiffGlossMapEnvMapVertColor | 253 | IMPL | |
| TRSphBillboard | 844 | VERIFIED (Caves of Donn logos) | |
| TRCylBillboard | 2 | IMPL (0.4.17) | gap 15 |
| TRDiffMapVertColorWave | 313 | VERIFIED (sway, cut-out) | |
| TRRefract | 309 | VERIFIED (hologram tube) | |
| TRHair | 161 | VERIFIED (cut-out, hue) | |
| TRWaterReflectRefract | 80 | VERIFIED (basin, pond) | |
| TRLava | 93 | IMPL (0.4.6) | gap 1 |
| TREmissiveDiffMapVertColor / TREmissiveDiffMapDetMapDecMapVertColor | 60 / 9 | sky: VERIFIED (dome); detail / decal of the second not drawn | |
| TRSkyAdditiveDiffMapVertColor | 2 | IMPL (0.4.7) | gap 2 |
| TRDiffuseDiffMap | 2 | OR IMPL (ground target decal); RE generic | |
| TRDiffMapVertColorNoFog | 46 (front-end scenes) | IMPL (front-end forward scene VERIFIED against login / char select) | |
| PalMaterialNoMap | 75 | IMPL (0.4.21) | gap 3 |
| PalDiffMap / PalDiffMapVertColor | 1 / 1 | IMPL (two-sided, additive) | |
