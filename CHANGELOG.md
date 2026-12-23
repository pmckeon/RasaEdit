# Changelog

RasaEdit's versions follow `MAJOR.MINOR.PATCH`. Each release build bumps `project(... VERSION ...)` in CMakeLists.txt, gets an entry
here and a git tag `v<version>` on the commit it was built from. The version shows in the window title and in Help > About, which also
gives the commit (`-dirty` when the build had uncommitted changes); packages are named `RasaEdit-<version>-<platform>`.

- MINOR: new workspaces, panels or editable data.
- PATCH: fixes and rendering corrections without new editing features.

## 0.17.1 - 2026-12-23 - In step with Rasa.NET development 633781a7 (92 commits after f9130175; no table or column added or removed).

- Mission checks: the scene setting squadFollowObjective is known (mission 1190, Out of Thin Air, was reported as stopping the server), and so is the server's rule for it - the objective must exist and the mission be accepted by radio from the "squad.follow" source.
- Spawn pools: arrival "from orbit" (anim_type 3; each creature plays its class's birth where it is set down).
- The Eloh door (class 10605) counts as a force field.
- Navmesh: links joining parts that do not touch are drawn as cyan arcs with a ring at each end, and counted in the layer's status.
- Navmesh workspace: Rasa.NavMesh's corrections for 21 maps (MapNavFixes.cs, read from the Rasa.NET source) are applied when one of them is built - the whole map or some tiles on its fine grid, terrain left out over tunnel mouths, and links; "Rasa.NET's corrections for this map" in Build turns them off, and the fine grid is a preset of its own. These maps take their terrain heights as Rasa.NavMesh reads them (up to about 11 cm above the client's), which the corrections were made on.
- Navmesh polygon references are 64-bit, as the server's: maps of many tiles (Purgas Station) build, and path tests on them are right.
- Checked with the server's own navmesh tests on the 21 rebuilt maps: 86 of 88 pass (59 of 92 failed on builds without the corrections). The two others: one compares the server's file byte for byte; in the other an escaping NPC stops 1.95 m from a spot in Velon Hollow, the test allowing 1.5.
- Checked on a migrated copy of the World database: 377 of 377 enabled missions pass, as on the server; 41 of 41 injected scene defects and 8,000 changed scene documents are judged as the server judges them; ui_smoke_test 0 failures.

## 0.17.0 - 2026-12-23 - Text workspace: "Enabled in Options Menu" for each language.

- The checkbox beside the language list decides whether the game's Options menu offers that language. As shipped, Korean, Japanese and Chinese are off although the client has text for them. Switching one on also clears its "public test server only" mark (Korean, Japanese) and fills in the texts it lacks with the English ones, which the client would otherwise report as missing: 64 in Korean, 70 in Japanese, nearly all in Chinese, whose shipped text is only a placeholder. One undo step; English stays on. It saves with the texts.
- Not checked in game; nor which Korean and Chinese characters the game's fallback font, MS UI Gothic, has.

## 0.16.0 - 2026-12-23 - Text workspace: new languages, CSV export / import of texts, and a font for Cyrillic letters.

- "New language..." adds a language to the client: one it has an id for but no text (Russian, Spanish, Italian, Portuguese) or any other name. Every text starts as the English one, the language is switched on for the game's Options menu, and it saves into the patch zip (or game.zip) as other text edits do. One undo step until it is saved.
- "Export..." writes a language's texts (all modules or one, optionally only those still in English) to a CSV file with the English text beside an empty column to fill in; "Import..." takes it back as one undo step. Comma, semicolon and tab files are read. Rows with an unknown id or with placeholders (%s, %(name)s) that do not fit the English text are left out and listed.
- "Cyrillic letters..." (Text workspace, and UI workspace > Definitions > Fonts) gives every UI font a range of its own for them (U+0400 - U+052F) in Arial, Tahoma, Microsoft Sans Serif, Segoe UI or Calibri: the game's fonts have none, and MS UI Gothic, which stood in, spaces them far apart. Styled like the font's Latin letters and sized so that lines keep their height; other scripts stay as they are; one undo step; choosing the game's font puts the file back byte for byte. It saves with the UI layout, not with the texts.
- Client side only: Rasa.NET needs no change.
- Checked: all six shipped languages export and import unchanged; a full Russian file (73,323 rows) imports in 0.5 s and reads back; the client's own clientlanguagemanager.py under Python 2.4 offers RUSSIAN and loads all 42 modules from both save forms. Not checked in game.

## 0.15.20 - 2026-12-22 - trrender in step with OpenRasa 5fc4edc: Renderer::prepareGamePiece, a no-op by default (OpenRasa's D3D9 renderer makes the pieces of bodies out of view ahead with it); RasaEdit does not call it. Checked: Windows builds.

## 0.15.19 - 2026-12-19 - trrender in step with OpenRasa ad49e1f (the committed tree; `diff -r` against its export empty): VulkanRenderer.h's glowShape(mesh, texture, mode) is an overload instead of a `= {}` default argument, which GCC rejected - the Linux build of trrender (and so RasaEdit) had failed since 0.15.x took OpenRasa 80fdba2. Checked: Windows builds, the Bootcamp flag view (particles off) renders byte-identical to 0.15.18.

## 0.15.18 - 2026-12-19 - trrender in step with OpenRasa c7f2c83 (the committed tree; `diff -r` against its export empty): an SVGF denoiser for the ray-traced bounced and glow light (new rtdenoise.hlsli; a new pipeline and two targets in VulkanRenderer; rtaccum keeps a second moment; rtfilter no longer filters the bounce; build_shaders.py, RayShaders.h). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.17.

## 0.15.17 - 2026-12-18 - trrender in step with OpenRasa d455e20 (the committed tree; `diff -r` against its export empty): ray-traced glow - area emitters within twice their radius are weighed by their exact light in the reservoir (rtaccum.hlsli, RayShaders.h). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.16.

## 0.15.16 - 2026-12-18 - trrender in step with OpenRasa 2386018 (the committed tree; `diff -r` against its export empty): ray-traced glow - pixels with a short history take more ReSTIR candidates and shadow rays (rtaccum.hlsli, RayShaders.h). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.15.

## 0.15.15 - 2026-12-17 - trrender in step with OpenRasa 0672f99 (the committed tree; `diff -r` against its export empty): ray-traced glow - visibility tested once, /dl_showglowlight shows the glow as lit (rtaccum.hlsli, build_shaders.py, RayShaders.h). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.14.

## 0.15.14 - 2026-12-17 - trrender in step with OpenRasa 4cb0b70 (the committed tree; `diff -r` against its export empty): ray-traced glow without camera-dependent bright bands - ReSTIR glow without neighbour reuse, a blocked history keeps its sample count (rtaccum.hlsli, RayShaders.h); Renderer gains wantsOffscreenGlow / rayKeepsBody (defaults); VulkanRenderer glowOnlyDraws_ and the OPENRASA_RTGLOWALL log. RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.13.

## 0.15.13 - 2026-12-17 - trrender in step with OpenRasa c24b087 (the committed tree; `diff -r` against its export empty): ray-traced glow - glowing pieces as area lights (rtaccum.hlsli, VulkanRenderer.cpp / .h, RayShaders.h). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.12.

## 0.15.12 - 2026-12-16 - trrender in step with OpenRasa 35aeb7e (the committed tree; `diff -r` against its export empty): glow maps and additive glow pieces no longer emit into the ray-traced bounce (rtaccum.hlsli, RayShaders.h; VulkanRenderer's rayFrameData[35].y flag removed). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.11.

## 0.15.11 - 2026-12-15 - trrender in step with OpenRasa 4c8795e (`diff -r` empty again): OpenRasa's OPENRASA_RTWATERDEBUG views are written without specular or fog (diagnostic only; RayShaders.h, build_shaders.py). RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.9 / 0.15.10.

## 0.15.10 - 2026-12-15 - trrender in step with OpenRasa e96a930 (`diff -r` empty again): the ray-traced water reflection's Fresnel share uses the flat geometric normal, not the rippled one (build_shaders.py WATER_RAY patch, RayShaders.h), and VulkanRenderer passes OpenRasa's OPENRASA_RTWATERDEBUG diagnostic into the ray frame data. RasaEdit draws no ray tracing. Checked: the Bootcamp flag view (particles off) renders byte-identical to 0.15.9.

## 0.15.9 - 2026-12-15 - trrender in step with OpenRasa f4d835d (`diff -r` empty again): the ray-traced water reflection runs only on pieces with MatSpecular > 0 (OpenRasa's Eloh glass floors were mirrors). RayShaders.h and build_shaders.py only; RasaEdit draws no ray tracing. Checked: Bootcamp fountain view as 0.15.8.

## 0.15.8 - 2026-12-15 - trformats in step with OpenRasa a3b43e0 (`diff -r` empty again): the TCKL package event (SfxCullingShapeTickleEvent: marker, maxCount, intervalMs; v1 / v2 marker only, the parser seeking to the chunk end as retail does) is parsed into SfxPackage::tickles. Not acted on by RasaEdit: it re-measures a body's culling shape in its current pose, which a frozen preview does not need. Checked: all 2,637 shipped packages parse; Bootcamp fountain view as 0.15.7.

## 0.15.7 - 2026-12-14 - The culling shape's remaining rules, as OpenRasa 6210f96 (traced in both builds). Skinned pieces add their bone boxes in the bind pose (gfxGeometryPieceSkinned::BuildCullingShape, retail 0x00684b30: per palette bone the stored vertices weighted >= 0.499 on it, each box's corners through that bone's skin matrix) instead of their BBOX chunk. A map usable's use-state package counts while it lives: its lights (SfxLightProduct attaches each to the body), its accessories (each its model's highest LOD level box) and its particle systems (a system's radius x its own node's scale). The shape is rebuilt only when what is attached comes or goes (the game marks it dirty only on AttachBody / DetachBody and piece / skeleton changes), so lights changed later by modifiers keep the values of the rebuild. viewport_test RASA_SHAPEDUMP=1 prints every entity's culling sphere (SceneView::entityCullSphere). Checked against 0.15.6: Bootcamp - no entity's sphere changed by 1 mm (fountain camera: same fades and entities drawn, the render the same but for one particle pixel); Concordia Divide (with the World database and Rasa.NET's map usable states) - the Thoria Das fire pit 2.03 -> 5.53 m (its use-state light and flames), 19 skinned models by 1 - 6 cm; ui_smoke_test 0 failures. UNVERIFIED against a game frame.

## 0.15.6 - 2026-12-14 - Map entities cull and fade by the game's run-time culling shape, as OpenRasa ff50c61 (traced in retail: gfxBodyBase::RebuildCullingShape, phyBoundingBox::AbsorbOriented): once a model has loaded, its entity's sphere = the box of its highest LOD level's pieces, merged with every attached child's sphere - the model's contact-point lights (point: Range; spot: the cone's circumscribed sphere; plane: its box) and its live particle systems (their PSYS BBOX). Replaces the 0.15.3 model box for 2.44 maps and the .map's stored bounds on 2.45 maps, which wrap each light's sphere in a cube (with lights the sphere is ~1.73x smaller now). SceneView::updateCullingShape, rebuilt when the entity's running particle systems change; Model::lodBounds. Only systems the editor runs count (within the particle distance, Particles on). viewport_test RASA_NOMODELBOUNDS=1 = the .map's bounds. Checked: Bootcamp fountain camera - the same fades, 219 entities drawn against 227; Energy Weapon Center's 12 views as 0.15.3; ui_smoke_test 0 failures. UNVERIFIED against a game frame.

## 0.15.5 - 2026-12-14 - trrender in step with OpenRasa ff50c61 (`diff -r` empty again; the shader headers rebuild byte-identical): OpenRasa's bloom, ray-tracing shader and Vulkan renderer changes since 5759bbf, incl. texture thumbnails for its glow shapes. Unused by RasaEdit, which is forward. Checked: Bootcamp renders byte-identical.

## 0.15.4 - 2026-12-14 - trformats in step with OpenRasa ff50c61 (`diff -r` empty again): ParticleSystem keeps the PSYS BBOX chunk (hasBounds / boundsEmpty / boundsMin / boundsMax / boundsCentre / boundsRadius), which OpenRasa's run-time culling shape uses. RasaEdit does not use it yet (map entities with .map bounds still cull and fade by them). Checked: Bootcamp renders byte-identical.

## 0.15.3 - 2026-12-14 - Map entities of .map 2.44 maps no longer vanish from the viewport. 2.44 stores no per-entity bounds (2.45 added them; the four shipped 2.44 maps are Energy Weapon Center, Bane Conscript Facility, Incurables Ward and Sanctus Grotto), so every entity there was culled, faded and shadow-tested by a 1 m stand-in box at its origin: whole buildings disappeared once their origin left the view (as in OpenRasa, fixed there in 6567390). Such an entity now takes its loaded model's box (the pieces' boxes, else the vertex bounds; SceneView::takeModelBounds, Placement::boundsFromModel / localBounds), which also makes these entities pickable in the viewport (they were not: picking needed .map bounds) and draws their selection outline round the model. The game's culling shape for them also takes in attached lights / particle systems and the last LOD level (UNVERIFIED for these maps). viewport_test RASA_NOMODELBOUNDS=1 = the old stand-in. Checked: 12 views at Energy Weapon Center (36 98 86 / 30.6 98 88.4) - more entities drawn in all 12, and in 5 of them 14 - 42 % of the pixels change (architecture that was missing, grey sky where the base stands, now drawn); Bootcamp (2.45) renders byte-identical either way; ui_smoke_test 0 failures.

## 0.15.2 - 2026-12-08 - Stored bounds of unlit entities explained (no change to the editor's drawing). viewport_test RASA_BOUNDSCHECK now also checks unlit entities whose .map box exceeds their pieces: (1) particle systems - the box = the pieces plus each contact-point .pfx's PSYS BBOX at its point, a system with an empty BBOX adding a 1 m cube in world units (Bootcamp 118 / 123, Concordia 168 / 171 within 0.2 m; the BBOX is read from the file, trformats' reader skips it); (2) the model's last LOD level (flora_foreas_gen_tree01_v07 = its lod02 piece, tree02_v04 = its lod01 piece, exactly); (3) light templates no longer shipped (the Eloh obelisks v02 / v03, the Dell tower). Lists the remaining mismatches and the unlit meshes without particle systems. SceneView::entityParticleMounts accessor.

## 0.15.1 - 2026-12-08 - Entity bounds and the distance fade checked (no change to the editor's drawing). Traced: the game fades a body from its culling shape (BodyContainer::ComputeOpacity), which retail builds from the model's pieces plus every attached child - attached lights (Light::AttachToBody) and particle systems included; the .map's stored bounds are that shape, so a lit entity's selection box takes in its lights' reach and the editor's fade from the stored bounds is the game's. viewport_test: RASA_BOUNDSCHECK=1 compares each entity's stored bounds with its model's geometry, its pieces' BBOX chunks and its attached lights (Bootcamp 109 / 109 and Concordia 411 / 411 lit entities hold every light); RASA_FADEDUMP also prints the scene's own fade (0 differ at the fountain camera). SceneView::entityPieceBounds / entityFadeAlpha accessors. Also: 0.15.0 left project(VERSION) at 0.14.20, so its builds showed that version; fixed here.

## 0.15.0 - 2026-12-08 - Attached lights: with Light markers on, the viewport also draws a marker (an orange 0.5 m box, Legend "attached light") for every light a map entity carries - its model's contact-point lights (`lsys` .ltmp templates) and, for a map usable in a server-sent use state, that state's special-FX lights (SLIT) and its accessories' lights - where the scene lighting places them this frame (light modifiers and animated bones applied; SceneView::entityAttachedLights, which lighting() now shares through worldModelLights / stateLightWorld). Clicking a marker selects its entity and that light. The Entity panel's new "Attached lights" section lists the entity's lights (kind, contact point, colour, intensity, range) and shows the chosen one's source, template (Open in Assets), contact point, the contact point's beginlight overrides, world position, orientation / spot axis, colour, intensity, range, falloff, cone / penumbra, plane size, globe map, render mode, priority, static flag, shadow settings and its template's modifiers, with "Show light in viewport"; the chosen light's reach is drawn as for map lights. Read only (the lights live in the models, templates and packages). Preview hook RASAEDIT_CLIENT_SELECT=<entity>|lit:<n>. Checked: Bootcamp trench bunker (3 spots on hps_lit1 / hps_lit2) in the window; viewport renders unchanged (byte-identical where the old build is deterministic); ui_smoke_test 0 failures, with a new check on Concordia (411 lit entities, 579 lights, all with their source; marker clicks select entity and light).

## 0.14.20 - 2026-12-08 - trrender in step with OpenRasa 5759bbf (`diff -r` empty again): OpenRasa's light shafts removed (they lowered the scene's readability). Unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (3 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.19 - 2026-12-08 - trrender in step with OpenRasa 5efe599 (`diff -r` empty again): OpenRasa's light shafts count lit steps only after the view ray has passed through shadow, and only in runs of two or more (dappled specks no longer sum into a fog indoors). Unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.18 - 2026-12-08 - trrender in step with OpenRasa 72b1c9b (`diff -r` empty again): OpenRasa's light shafts count a step only where the air round it is mostly shadowed (a ring of taps across the sun's direction) and are screen-blended over the composite. Unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.17 - 2026-12-08 - trrender in step with OpenRasa 83e6f83 (`diff -r` empty again): OpenRasa's light shafts as beams beside shadow instead of a haze (deferred.hlsl lightShafts counts a step's sunlight x how shadowed the air beside it is), drawn in their own half-size pass (psShafts, VulkanRenderer::recordShafts) and blurred. Unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.16 - 2026-12-08 - trrender in step with OpenRasa e0f2e5a (`diff -r` empty again): pieces whose model has no normal no longer draw black. flora_foreas_gen_plant06_v02 (TRDiffuseDiffMap; POSITION and TEXCOORD0 only - the game's deferred vertex shaders for it write a zero normal) drew as a black silhouette, in RasaEdit's viewport too (the Alia Das pond's water plants); a zero normal is now kept zero (lighting.hlsli safeNormalize), which the lighting turns into the hemi light half way and no sun, as the game's light passes do. Checked: the pond plants render dark green; a viewport_test Alia Das view renders as before (9 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.15 - 2026-12-07 - trrender in step with OpenRasa add7e5b (`diff -r` empty again): bloom.hlsl counts the additive pieces' light by how far it stands out from a ring of samples round it (a big soft source such as the Luna Cavern hologram no longer blooms over its whole area), and VulkanRenderer's bloom extract takes the frame before the refraction shells (they brightened the hologram into the bloom twice). OpenRasa's, unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (0 bytes differ).

## 0.14.14 - 2026-12-07 - trrender in step with OpenRasa 080ee9f (`diff -r` empty again): bloom.hlsl's extract counts the additive pieces' light from 0.15 again, except where the frame clips (0.14.13's rule was backwards: it kept only the clipped light, the bright buttons whose glow is painted in, and dropped the screens'). OpenRasa's, unused by RasaEdit, which is forward. Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.13 - 2026-12-07 - trrender in step with OpenRasa d629b52 (`diff -r` empty again): bloom.hlsl's extract counts the additive pieces' light only where the frame after them clips (strongest channel from 0.8, fully at 1) - the game's additive art paints its own glow, which the old 0.15 threshold bloomed a second time (OpenRasa's, unused by RasaEdit, which is forward). Checked: a viewport_test Alia Das view renders as before (9 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.12 - 2026-12-07 - trrender in step with OpenRasa 1d052fc (`diff -r` empty again): bloom in three scales (half / quarter / eighth, weighted 1 : 0.35 : 0.10; OpenRasa's, unused by RasaEdit, which is forward). Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.11 - 2026-12-07 - trrender in step with OpenRasa af0221d (`diff -r` empty again): Renderer::setLightShafts and deferred.hlsl's lightShafts (OpenRasa's light shafts in the deferred composite; RasaEdit is forward and never sets it). Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.10 - 2026-12-07 - trrender in step with OpenRasa ed04de9 (`diff -r` empty again): Renderer::setNextFadeBand - a depth-only pre-pass for fading opaque pieces and their alpha by the opacity alone (scene.hlsl trFlags.w 0x800; OpenRasa's fade-band fix; RasaEdit never sets it). Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.9 - 2026-12-07 - trrender in step with OpenRasa 965072c (`diff -r` empty again): Renderer::setSoftParticles and scene.hlsl's psSoftParticle variant (OpenRasa's soft particles; RasaEdit never sets it, its particles stay as before). Checked: a viewport_test Alia Das view renders as before (6 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.8 - 2026-12-07 - trrender in step with OpenRasa eeee12f (`diff -r` empty again): its bloom separates the additive pieces' light from the particles' (a second frame copy; unused by RasaEdit, which is forward). Checked: a viewport_test Alia Das view renders as before (3 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.7 - 2026-12-07 - trrender in step with OpenRasa 63fb299 (`diff -r` empty again): Renderer::setBloom and its passes (shaders/bloom.hlsl, VulkanRenderer::recordBloom - OpenRasa's bloom on deferred frames; RasaEdit is forward and never sets it). Checked: a viewport_test Alia Das view renders as before (3 bytes of 2 million differ, the run-to-run particle noise).

## 0.14.6 - 2026-12-07 - trrender in step with OpenRasa d1cbf65 (`diff -r` empty again): Renderer::setAnisotropy (anisotropic filtering of the trilinear samplers, OpenRasa's Client.Graphics.AnisotropicFiltering; RasaEdit never sets it, so its samplers stay trilinear) and OpenRasa 63523e5's ray tracing of placed lights as light volumes (unused: RasaEdit is forward, without ray tracing). Checked: a viewport_test Alia Das view renders as before (9 bytes of 2 million differ, within the run-to-run particle noise of 3).

## 0.14.5 - 2026-12-07 - trrender in step with OpenRasa dccf483 (`diff -r` empty again). Additive pieces (TRAdditiveAnisoSpec* holograms / light cones, the plain TRAdditiveDiffMap* glowsticks) clamp their colour to 0 .. 1 before the alpha, as the game's shader output is clamped in its 8-bit target before the SRCALPHA / ONE blend (OpenRasa: a green lamp housing at Chaukas Robotics Facility; the spotlight rays now game (70 75 20) where unclamped gave (63 96 18)); over-bright additive cores no longer exceed the game's. Also brought along, unused by RasaEdit (forward only): OpenRasa c829193's deferred placed lights drawn as per-light volumes (shaders/lightvolume.hlsl, deferred.hlsl, VulkanRenderer). Checked: viewport_test Bootcamp views render, ui_smoke_test 243 ok / 0 failures.

## 0.14.4 - 2026-12-06 - RichText runs are drawn with their glyph cells starting at the line's y, as retail does. RichUIText::TextData::Render (0x008e5c10) passes Widget::AddText the line's y + its height less the run font's line height, without UIText's internal-leading adjustment. RasaEdit drew runs with the Text rule, so chat lines sat the internal leading (~3 px at 1920 x 1080) too high. Ported from OpenRasa 7058cec, where the chat line tops now match a retail apitrace (Chaukas Robotics Facility) row for row. Plain Text is unchanged.

## 0.14.3 - 2026-12-06 - trrender in step with OpenRasa d97ce2d (compared there with a retail apitrace at Chaukas Robotics Facility, which draws ~183 light passes in one frame): no 32-light cap - every placed light in view goes into the light list (SceneLighting::maxLocalLights 512); RasaEdit's forward viewport still lights each fragment with the nearest 32, and forward pieces take their two triaged lights from the whole list (Renderer::setForwardLightMask now names two light indices + 1 instead of a 32-bit slot mask; SceneView::forwardLightMask to match). Placed-light specular takes the light's globe / 2D globe as retail's TRSpotLight does. TRAdditiveAnisoSpecMapDiffMapVertColor (prop_brann_spotlight's light cones) applies alpha once, not twice: the doorway cone at Chaukas Robotics Facility (88 20 -168 looking -z) is brighter. Checked with viewport_test: McAllister and fountain views change only slightly (specular through globes; nothing over 15 levels but one pixel), the Chaukas doorway cone brightens.

## 0.14.2 - 2026-12-01 - UI text line height as the game's: gfxFontImpl + 0xa0 = tmHeight + tmExternalLeading (gfxFontImpl::Create), the external leading from the fonts' hhea / win metrics (matches GDI: Conduit 0, EurostileTRegExt 1 - 2). Lines are spaced by it and centred text is placed on it; "ACCOUNT LOGIN" (Eurostile bold em 20) was 1 px low against the retail login trace and is now on retail's row (ported from OpenRasa 31c0a9a). Edit-box text keeps tmHeight. Its first column is still 1 px right of retail's (glyph rasterisation, not position).

## 0.14.1 - 2026-12-01 - UI text and widgets placed as the game places them (ported from OpenRasa 1de2c3f; traced in tabula_rasa.exe and measured against a retail login-screen apitrace capture, whose vertex data gives every UI quad's pixel position): pixels are rounded per window (round(window origin x scale) + round((position - origin) x scale)), not from absolute positions; a line's first glyph loses its left bearing (PalantirWindow::AddText); text is aligned in logical units with the game's width (FontUtil::GetTextSize: advances - first abcA - a negative last abcC + 1 for the shadow, rounded up) and centred height rounded half up; a wrapped line keeps the space it broke at (FUN_008f9860), so centred wrapped text sits where the game puts it. The login screen's copyright, ESRB notice, account labels, Remember Account, button labels, frame, checkbox and edit boxes now land on retail's pixels at 1920 x 1080 (before: 1 - 3 px off); "ACCOUNT LOGIN" is still 1 px off (unexplained). Edit-box text keeps its own centring.

## 0.14.0 - 2026-11-26 - Clutter set editing: the Terrain layers panel's Clutter sets section lists the map's sets (with the layers that grow each), makes new ones, duplicates, renames (the layers naming a set follow) and deletes them (the layers' references go too), and edits a set's models - add (a copy of the selected one), reorder, remove; per model the mesh (any .geo, searched), density, fade distance, alignment, orientation, scale range, slope band (degrees), height band, Sways with its rate and amplitude, casts shadows and seed - the clutter placed again as values change, one undo step per field. An edited set is written as format 5 (`tr::writeTribbleSetBlock`, `parseTribbleSetBlock`); untouched sets keep their bytes. Checked: 717 of the 719 shipped sets rewrite byte-identical from their parsed form (the 2 others, Sanctus Grotto's, store a slope maximum of pi that the reader - as the game's - clamps to pi / 2); ui_smoke_test adds, renames, edits, saves into a copy of the archive, reads back, deletes and undoes a set. Preview hook RASAEDIT_CLUTTERSET=<set name>.

## 0.13.3 - 2026-11-25 - Terrain clutter as the game draws it, traced (2007 PDB + retail): a clutter set's models are TRasa::Terrain::TribbleLayer - trformats' `TribbleModel` renamed to it with the game's field names (geoName, density, fadeDistance, alignment = Vertical / Near Vertical / Normal Bias / Normal / Near Normal, orientation = Static / Random, altitude / slope bounds, scale, flags bit 0 = Swaying, seedModifier, castsShadows, swayRate, swayAmplitude - the last three were 'unknown'; `TribbleSet::tribbleVec`). Each cell's TribbleGeoContainer (one per mesh, from its first entry) hands every piece gSwayRate / gSwayAmplitude = the entry's sway values, or 0 / 0 without the Swaying flag, replacing the material's, and draws nothing in the shadow pass without castsShadows (TribbleGeoContainer constructor 0x0073a7.. / Submit 0x0073afc0). The editor now does both: Bootcamp's Eloh lilies and other non-swaying clutter hold still, and clutter such as Concordia's 'Light Base' grass casts no sun shadow (1,644 shipped entries do not sway, 1,749 do not cast). viewport_test RASA_TRIBBLESCAN=1|<map> surveys the sets, RASA_CLUTTERLEGACY=1 draws the old way. The container's distance fade (gStartFadeDist = 0.8 x fade distance, gFadeRate) reaches only the forward pixel shaders, not the deferred ones: not reproduced.

## 0.13.2 - 2026-11-25 - The terrain layer structures use the game's own field names (2007 PDB): `tr::LayerBlend {layerIndex, opacity}` -> `tr::TextureLayerInfo {channelId, opacity}` (m_iChannelID / m_iOpacity), `tr::TextureLayer::texture` -> `textureName` (m_sTextureName), `tiling` -> `scale` (m_fScale; trformats, shared with OpenRasa and trtools), trrender's per-layer `tilings` -> `scales` and the terrain / ray reflection shaders to match (regenerated: the Bootcamp test render is byte-identical), the brush's `BrushLayer::channelId`; the Terrain layers panel says "Scale (m)". No behaviour change.

## 0.13.1 - 2026-11-25 - Terrain brush fixes (user report): the Paint section's "Paint" tool button had the same ImGui id as the section's "Paint" header (Dear ImGui's conflicting-id error); the viewport no longer draws a faint ring for every dab of a terrain stroke, which covered the texture being painted (the navmesh brush keeps its trail: its result shows only after the rebuild).

## 0.13.0 - 2026-11-25 - The terrain brush carries a whole sample: up to four layers, each with an opacity (0 - 255), stacked by layer number as a terrain sample's slots; the Paint section shows each layer's relative opacity and warns when part of the sample is uncovered (black in game). Paint moves the ground under the brush towards that sample's relative opacities (strength and the soft edge as before; one layer at 255 paints exactly as 0.12 did), Erase takes the brush's layers out, Fill gives every sample the brush's sample, and Pick (new tool) loads a spot's four slots into the brush without changing the terrain. Existing samples are not edited one by one - only painted over. The brush's layers follow layer moves, deletes and undo; double-clicking a layer in the list makes the brush that layer alone. viewport_test RASA_PAINTTEST checks two- and three-layer brushes (amount 1 = the brush's sample, 0.5 = halfway, erase) on Bootcamp and Concordia: 5.3 M cases, 0 wrong; ui_smoke_test: the brush follows a layer move, Pick.

## 0.12.3 - 2026-11-25 - "Coverage" -> "relative opacity", the game's term (TerrainSample::GetTextureLayerRelativeOpacity), in all terrain code: `tr::slotCoverage` -> `slotRelativeOpacity` (trformats, shared with OpenRasa and trtools), TerrainPaint's `LayerRelativeOpacity` / `sampleRelativeOpacities`, trrender's `TerrainMaterial::layerRelativeOpacities` and the terrain / ray reflection shader names (regenerated; the Bootcamp test render is byte-identical), comments, test output. No behaviour change.

## 0.12.2 - 2026-11-25 - No terrain code calls a layer's opacity or coverage a weight any more: trrender's per-sample texture `TerrainMaterial::layerWeights` -> `layerCoverages` (it holds tr::slotCoverage, what shows after the stacking rule), terrain.hlsl / rtreflect.hlsli names to match (shaders regenerated: only names change, SPIR-V sizes equal), SceneView's terrain upload, viewport_test output. trrender is identical with OpenRasa's again, which brings OpenRasa 5d97cc2's `Renderer::prepareTerrain` (a default that RasaEdit's renderer does not override). No behaviour change.

## 0.12.1 - 2026-11-25 - A terrain sample slot's 0-255 value is called opacity, the game's own name (2007 PDB: TextureLayerInfo m_iOpacity; TerrainSample::GetTextureLayerOpacity / ComputeRelativeOpacity): `tr::LayerBlend::weight` -> `opacity`, `tribbleLayerWeight` -> `tribbleLayerOpacity` in trformats (shared with OpenRasa and trtools), and the terrain comments, tooltips and test output to match. No behaviour change. The game layers keep `weight` (their own name, m_iWeight).

## 0.12.0 - 2026-11-25 - Terrain painting: the Terrain layers panel's Paint section paints or erases the selected layer in the Map viewport (radius, strength, hardness; Ctrl + wheel for the radius) on the samples' four layer slots as the game blends them, fills the whole terrain with one layer, undoes per stroke and saves the painted patches with the map's terrain archive.

## 0.11.3 - 2026-11-24 - trrender from OpenRasa 2b2bd92: the debug views' pipeline table gains a fourth stencil mode (particles overran its row), so the complexity view no longer draws white after the overdraw view (VulkanRenderer.h).

## 0.11.2 - 2026-11-24 - trrender from OpenRasa fa46b3d: material bit 0x400 gives spec intensity 1 at spec power 0 (scene.hlsl), the game's oC1 = (0, 0, 0, 1) for TRDiffMapVertColorWave and TRDiffMapDetMapDecMapVertColor, which SceneView now sets; the overdraw debug view's terrain no longer writes the debug stencil (VulkanRenderer). Only the spec intensity / overdraw debug views change: specular needs power > 0.

## 0.11.1 - 2026-11-24
- trrender from OpenRasa f926aad: a beam segment's glow shadow ray goes to the segment's point nearest the pixel (rtglow.hlsli), which removes the dither along beams. Ray tracing only: RasaEdit's forward view is unchanged.

## 0.11.0 - 2026-11-23
- Creatures panel: a "Body tint (creature_tint)" section (Rasa.NET development f9130175) - no row (the server's choice: none for a friendly creature, two random colours for any other), a row with no tint (stock colours), or the creature's own hue with an optional second hue (unset = the hue again). Warns where the client ignores the tint (an equipable item class, a default.geo mesh, opaque black, which SetHue2 skips) and for swap-set avatars, where its meeting with the swap-set hues is not traced. Saved with the creatures (NULL hue / hue2 where unset), exported as a migration like every server save. The viewport draws a row's hue on non-avatar creature figures (Valverde Plateau's Goliath now red, as its row). viewport_test RASA_SAVETEST round-trips a hue, a no-tint row and a removed row; the migration rolls back to the untouched copy.
- Test hooks: RASAEDIT_FRAMES=<n> stops the editor after n drawn frames (no unsaved-changes prompt); RASAEDIT_SCREENSHOT=<file.png> saves the main window's last drawn frame (ImGui's draw data drawn again into an offscreen texture; panels dragged out of the window are not in it). Suggested by OpenRasa (its OPENRASA_FRAMES / OPENRASA_SCREENSHOT).

## 0.10.7 - 2026-11-23
- trrender from OpenRasa 2ef397c: ray tracing's glow light from beams and shots as one unbroken strip - long glow triangles split before binning, a group spread along a line lit as one segment over its length, segment emitters integrated in closed form (rtreflect.hlsli rayGlowEntryLight). RasaEdit draws no ray tracing, so its view is unchanged.

## 0.10.6 - 2026-11-23
- Particle systems on a model's contact points take the body's scale, not their bone's (as the game's AddParticleToCP / AttachBody): the bone chain's scale is divided out of the mount frame. Waterfall sprays whose bone is scaled to 1 - 2 % (vfx_waterfall_*.geo, bone Plane16) now show, e.g. at Eloh Vale. From OpenRasa 27aafb5.

## 0.10.5 - 2026-11-23
- trrender from OpenRasa: under ray-traced reflections a forward TR piece is glass only through an environment weight (waterfall sheets no longer mirror). RasaEdit draws no rays: no change to drawing.

## 0.10.4 - 2026-11-22
- trrender from OpenRasa: the ray tracing levels reworked (half-size bounce at medium, half-size sky and bounce at low, blended again at full size) and the gpu:: layer's sampler slots per stage raised from 16 to 32 (the ray lighting pass uses 17). RasaEdit draws no rays: no change to drawing (viewport_test renders as before).

## 0.10.3 - 2026-11-22
- trrender from OpenRasa: ray tracing quality levels (`Renderer::setRayQuality`; OpenRasa's /dl_rtlow, /dl_rtmedium, /dl_rthigh). RasaEdit draws no rays: no change to drawing.

## 0.10.2 - 2026-11-22
- trrender from OpenRasa: `OPENRASA_RTALPHADEBUG=3` traces every ray-scene instance as opaque (a timing diagnostic for OpenRasa's ray tracing; RasaEdit draws no rays). No change to drawing.

## 0.10.1 - 2026-11-22
- trrender from OpenRasa: GPU pass timestamps (`OPENRASA_GPUTIME=1` prints `[gputime]` pass times every 2 s; off by default). No change to drawing.

## 0.10.0 - 2026-11-22
- One renderer with OpenRasa: the viewport, previews and tests draw with trrender (`external/trrender`, the same copy OpenRasa
  keeps, as with trformats): the gpu:: Vulkan layer, the Renderer interface, the Vulkan renderer and all the shaders
  (`external/trrender/shaders/build_shaders.py`). RasaEdit's own Renderer, GpuTexture, GpuMath, ShaderBytecode.h and shaders/
  are gone; SDL GPU is no longer used (SDL stays for the window and input) and ImGui draws through `imgui_impl_gpu` (imgui's SDL GPU
  backend ported to gpu::, multi-viewports kept).
- Vulkan only: the Direct3D 12 fallback is gone. Without a Vulkan device the editor says so and stops.
- The viewport stays forward-rendered and plain: RasaEdit sets trrender's renderer to its forward path and makes the Vulkan device
  without ray queries, so no G-buffer, ray-tracing targets or acceleration-structure inputs are made (OpenRasa's deferred path and
  ray tracing are OpenRasa's).
- trformats is the same library as OpenRasa's again: the two copies, which had drifted apart, are merged. Terrain samples are now
  kept per patch with a palette of layer sets (OpenRasa's, for its 32-bit build); new maps and the terrain layers panel write through
  it. Checked: all shipped terrain archives rebuild as before (62 / 66 byte-identical, the others entry for entry), texlayers /
  tribbleset files 66 / 66 and 50 / 50, the layer edit and New Map tests, 77 / 77 navmeshes byte-identical.
- Checked: viewport_test renders of the Bootcamp flag view, McAllister with the World's avatars and the fountain (water, placed
  lights) are byte-identical to the previous build's; ui_smoke_test 0 failures; the editor window draws Bootcamp. Not tried on Linux yet.

## 0.9.1 - 2026-11-19
- Mission checks follow Rasa.NET development f9130175: its two new scene scripts, marshes.escort and marshes.defence (the Valverde
  Marshes quests), are known to the editor. Before, a World with those missions was reported as one the server would not start.
  Checked against the server's own validator (tools/missioncheck): the live World 341 / 341 enabled, 0 diagnostics in both; 63
  injected-defect diagnostics identical; scene_defects 39 / 39.

## 0.9.0 - 2026-11-19
- Map workspace: a "Terrain layers" panel - the map's texture layers (thumbnail, name, texture, tiling, how many terrain samples paint
  each) and, per layer, its normal / extra maps and clutter sets. Every texture any shipped map's layers use (148 over 66 maps) is a
  palette: give a layer another map's texture, add a layer with one, or copy another map's whole layer with its clutter sets (a set
  whose name this map already uses for different clutter is copied as "<name> (<map>)"). New textures from an image (PNG / JPG / TGA /
  BMP), encoded as the shipped ones are (DXT1 with mip levels, 512 or 1024 square), into RasaEdit's patch archive under a new name -
  or replacing an existing texture, in its own format and size. Layers move up / down (higher layers are drawn over lower ones; the
  samples are renumbered so the ground looks the same), and only a layer no sample paints can be deleted. Tiling, names and clutter
  sets are edited in place; every change is one undo step. Save writes the map's terrain archive (texlayers.tab, tribbleset.tab, the
  patches when samples were renumbered; read back from a scratch copy first, `.rasaedit-original` kept). NOT yet checked in game.
- trformats: `parseTextureLayers`, `parseTribbleSetBlocks / writeTribbleSetBlocks` (clutter sets kept byte for byte),
  `remapTerrainLayers`. viewport_test `RASA_TERRAINLAYERTEST=<map>[,<source map>]`: all 66 texlayers.tab and 50 tribbleset.tab written
  back byte-identical; a copied, swapped and deleted layer on Bootcamp keeps all 1,347,216 painted sample slots on their textures.

## 0.8.0 - 2026-11-16
- File > New Map: a new, empty map. Name, context and template ids (suggested: one past the largest), map version, context type;
  terrain size (centred on 0, floor(size / 128) + 1 patches - the rule every shipped .thd follows) and height range, flat or from a
  greyscale PNG (16-bit kept; top = north); a map to copy the terrain texture layers and clutter sets (byte for byte), region 0's
  sky / environment map / ambient / music, day length and terrain view distances from; the ground layer. Writes data/maps/<name>/
  (<name>.map 2.45 with the map version, t<template>_terrain.glm, empty lights.xml / audioemitters.xml), the client's gamecontext and
  maptemplate entries into RasaEdit's text patch (game.zip untouched), and with a World database open its map_info row (a migration),
  then opens the map. NOT yet loaded in game (pending test).
- viewport_test `RASA_NEWMAPTEST=<name>[,<source map>]` (+ `RASA_NEWMAPPNG`) creates one in a game folder copy and checks it read back.
- PNG reads keep the first channel at 16 bits (`RgbaImage::first16`), for height maps.
- Fixed: a World database reload (after applying a migration) listed every map_info row twice.

## 0.7.0 - 2026-11-16
- Terrain writer (trformats): the terrain header (.thd), patches (.tpc) and texture layer list (_texlayers.tab) are written back from the
  parsed terrain (`writeTerrainHeader`, `writeTerrainPatch`, `terrainArchiveFiles`, `writeTextureLayers`). Checked with viewport_test
  `RASA_TERRAINROUNDTRIP=1`: every entry of all 66 shipped terrain archives rebuilds equal, 62 archives byte-identical (the other 4
  differ only in archive layout). The first step towards new maps.
- Terrain sample fields named from the 2007 PDB: the four flags are m_bExists (the hole flag), m_bWalkable, m_bTribbles (clutter) and
  m_bCompletelyWalkable (`tr::terrainExists / terrainWalkable / terrainTribbles / terrainCompletelyWalkable`); the sample's last two
  bytes are two "game layers" (channel 1 - 63 and a weight), never set in any shipped map (`TerrainSample::gameLayer1 / gameLayer2`).
- Viewport: Layers > "Walkable mask" tints terrain whose walkable flag is clear magenta, as the game's own world builder (the Molder,
  BuildWalkableTexture) showed it. The flag is the level designers' walkability mask: it mostly follows slope but is hand-painted in
  places. The client never uses it; its query (ClientWalkableSurfaceManager::GetTerrainWalkable) is server-side code.
- Navmesh workspace: Build > "Terrain walkable mask" feeds terrain quads holding an unwalkable sample as obstacles (solid, never
  walked on). Off by default (Rasa.NavMesh does not do it). Concordia Wilderness (wilderness profile): 176,019 quads, 76,949 -> 67,429
  polygons; long routes still complete, a few metres longer. viewport_test `RASA_NAVWALKMASK=1`, `RASA_WALKABLEMASK=1`.

## 0.6.1 - 2026-11-13
- Sun shadow map placed as the game's ComputeGlobalShadowMapParams: its near plane 300 m toward the sun from the point ahead of the
  camera, 400 m deep (was +-200 m about the camera), so casters 200 - 300 m up-sun - tall towers such as the Twin Pillars outpost
  beacons - are no longer clipped out of it.

## 0.6.0 - 2026-11-10
- RasaEdit's game patches follow the client mod folder layout: the patch archive is now `mods/rasaedit/archives/rasaedit_patch.glm`
  and the text patch `mods/rasaedit/data/rasaedit_text.zip` (were `data/rasaedit_patch.glm` / `data/rasaedit_text.zip`); deleting
  `mods/rasaedit` takes every RasaEdit change out of the game.
- tabula_rasa.cfg lines for mods (`GameConfig.h` modcfg): every `mods/<mod>/archives/*.glm` goes in `[Paths]` and every
  `mods/<mod>/data/*.zip` in `[Data]`, under keys starting `AAA_Mod` chosen so the game takes them before its own archives / game.zip,
  in `mods/mods.cfg` order (disabled mods left out). The same rule as the Dev client's mod loader (modloader.py), which rewrites the
  lines at each start; RasaEdit writes them itself after writing a file, so the next game start already loads it. Checked: RasaEdit's
  and the loader's cfg are byte-identical on the same test folder.
- The first write moves an earlier version's `data/rasaedit_patch.glm` / `data/rasaedit_text.zip` into `mods/rasaedit` and drops their
  old `AAA_RasaEdit*` lines; the text zip's package `__init__.py` files now forward to every other zip on Python's path (not by the
  file's name), so a patch works from any folder - checked under Python 2.4: a patched module from the patch, the rest from game.zip.
- Blender panel / Text workspace show the mod folder's state (disabled in mods.cfg, its [Paths] / [Data] key, an old patch to move).
- `tr::configKeyBucket` (trformats): the bucket of a key for a section of n keys.

## 0.5.0 - 2026-11-09
- Rasa.NET development 23351216 (144 commits after ac4ad95f; 95 new World migrations, all data - no table or column changed):
  - control_point_link kind 8 = force field (a world_destructible row that is the point holder's: AFS blue while the AFS hold it, Bane
    red while the Bane do - ControlPoints.ApplyFields): the control point inspector lists, adds and removes them, warns about a class
    that is no force field, the destructible's inspector shows its point, deleting it drops its links, the viewport draws its line.
  - The validator port: ForceFields.Classes gained 10749 (Brann corridor door); MissionMarkerProjection.Validate (scene
    `indicatorMaps`: objective -> indicator -> map; an unknown objective, an indicator the objective lacks or map id 0 stop the server)
    is a start-up error. MissionSceneSchema.h regenerated (65 types: indicatorMaps, PublicEncounterBinding.freeWhenUnreserved, ...).
  - Checked on a migrated copy of the World: compare.py 278 enabled / 0 diagnostics in both; defects.py 64 diagnostics identical;
    scene_defects.py 39 / 39 (3 new indicator map cases); scene_fuzz 3,000 + 3,000 documents, 0 disagreements; RASA_SAVETEST;
    ui_smoke_test 235 / 235.
- Model exchange (the geo / anim / effect changes since 0.4.5):
  - `anim` property values are "<animation>[,<marker file>]": the export's own animations and the Assets "Plays on" index now split at
    the comma - the 794 Logos stones ("arch_eloh_logos.anm,") and 10 other models had no own animation offered before.
  - Effects by their technique tables: export and import warn about a piece the game would not draw (no technique for its phase and
    transform mode - e.g. a skinned TRDiffMapDetMapDecMapVertColor piece), and about effects without a compiled file; glTF blending
    and generated collision use the effect's default phase (TREmissive, billboards, PalDiffMap).
  - Blender schema version 2: each effect carries `compiled`, `defaultPhase` and its `techniques`. Add-on 0.2.3: Check and the material
    panel say when a material would not be drawn on that mesh (static or skinned) and when an opaque one casts no shadow.

## 0.4.45 - 2026-11-08
- Builds: build.cmd (Windows: finds Visual Studio or Build Tools through vswhere, its compiler environment, CMake and vcpkg) and build.sh
  (Linux: checks the tools and prints the install command for apt, dnf, pacman or zypper; vcpkg from VCPKG_ROOT, PATH, or cloned into
  out/vcpkg); no configuration or environment variables needed. Both checked from fresh clones (Windows, Ubuntu 24.04 under WSL).
- Packages take their version from git when they are made (cmake/PackageVersion.cmake): the v* tag, commits since and the commit,
  -dirty for uncommitted changes.

## 0.4.44 - 2026-11-08
- Packaging: the zip / tarball holds its files at the top level (no folder inside); the Visual C++ runtime is no longer shipped
  (README.md links Microsoft's x64 redistributable); the project README.md is the package's readme (packaging/README.txt removed,
  its requirements, Blender add-on and licence notes moved into README.md).

## 0.4.43 - 2026-11-08
- UI font size as the exe: size = trunc(pointSize x screen scale) (at least 7), em = MulDiv(size, 96, 72) (InitMultiFont FUN_009013c0, gfxFontImpl::Create) - `UiCanvas::fontEm`. At 1080 point 12 is em 17 (the earlier round(trunc(point x 4 / 3) x scale) gave 18): the map window's list, title and tooltip body now measure as retail to the pixel.
- Line heights take GDI's tmAscent / tmDescent from the font's VDMX table where it lists the size (Conduit ITC Light em 20: 18 / 5, tmHeight 23 - the win metrics gave 22); checked against this machine's GDI.

## 0.4.42 - 2026-11-07
- UI text wraps by the exe's rule (FUN_008f9860): the width is ROUND(logical width x screen scale), a glyph fits while kern - C + line +
  advance <= width, and the line grows by kern + advance (A + B + C, gfxFontImpl::AddGlyph + 0x18) - not the cell width. RichText runs
  measure the advance too (the cell-width reading of 0.4.33 was wrong).
- Kerning pairs round as GDI's GetKerningPairs: floor(raw x em / unitsPerEm + 0.5) (939 of 943 pairs against this machine's GDI); FreeType's
  hinted kerning was up to a pixel larger. Long single-line texts that just fit (map tooltip titles) no longer wrap.

## 0.4.41 - 2026-11-07
- Particle TCOL (pfxTargetColor) reads the target colour then the rate (2007 Unserialize 0x007cf000); the other order put the rate into the
  colour - particles fading to black never faded (the rocket launcher's muzzle fire grew to 5 m, its rocket's shockwave stayed white;
  compared with retail in tabula_rasa.18.trace). Every .pfx with a TCOL changes.
- viewport_test RASA_PFXTREE prints an emitter's size, growth, velocity, stretch and colour generators and TCOL / TALP targets.

## 0.4.40 - 2026-11-07
- The Sky phase draws with fog off (FOGENABLE FALSE at every sky draw of tabula_rasa.17.trace): additive sky pieces - the sun quad, the
  sun glow (TRSkyAdditiveDiffMapVertColor, a 315 m quad that lifts the whole Arieki sky), the stars - were faded by the per-vertex fog.
  The Ligo Crucible sun at 10:00 now measures (238 224 160) against retail's (234 220 158).

## 0.4.39 - 2026-11-07
- A sky layer's own particle systems draw just before that layer's pieces, not after every layer: in tabula_rasa.17.trace (Ligo
  Crucible, 09:00) the Arieki sun's ejecta and corona smoke draw after the sun matte and before the sun's additive quad, which then
  brightens them. Drawn after it, the alpha-blended corona smoke dimmed the disc.
- viewport_test RASA_PKGINFO prints an accessory event's marker, target, connection point, accessory selector, follow and phase assets.

## 0.4.38 - 2026-11-07
- Sky layers' own particle systems (the Arieki sun's flares and corona, the Torden Mires mothership's haze and debris) draw in the Sky phase:
  at the far plane, only where the background shows. GraphicsUtil::SetPhase(body, "Sky", true) (2007 0x0086db20) also moves the particle
  systems connected to the layer body, which CreateSkyLayer attaches before the SkyLayer constructor sets the phase. Before, they were
  depth-tested at their real distance (the sun's mount is 90 m from the camera) and drew over nearer hills.

## 0.4.37 - 2026-11-07
- Refraction: a GSKN piece drawn rigidly on its bone keeps the world-space normals of the game's skinned vertex shader. The Bootcamp
  hologram's refraction tube (npc_eloh_hologram_large) drew nothing with the camera inside it: in view space every wall faced away and the
  edge fade cleared it.

## 0.4.36 - 2026-11-06
- Pal normal maps: a zero tangent or binormal (a piece whose UVs are all one texel, e.g. the sniper scope's tube in
  camera_scope_sniper_v01.geo) adds nothing to the normal, as the game's shader normalizes only the sum; normalizing it alone gave NaN and
  drew the piece black.

## 0.4.35 - 2026-11-06
- Linux: SDL's X11 driver is preferred (XWayland on a Wayland desktop). vcpkg's SDL3 is built without libdecor, so on GNOME Wayland the
  window had no frame and could not be moved, resized or closed. SDL_VIDEO_DRIVER in the environment still chooses the driver.

## 0.4.34 - 2026-11-05
- Forward-lit pieces take at most two placed point lights, as the game's light triage does (FUN_0087be70 keeps 2 per light type; the editor had three). A body in the game also drops to one or none by its relevance (a frozen preview shows every body at full relevance, so two).

## 0.4.33 - 2026-11-05
- UI canvas: RichText widgets are laid out as the game does (markup tags a / br / font / p, entities, word breaks and kinsoku, cell
  widths, line heights, link colour) instead of being drawn as plain Text. Ported from OpenRasa's src/engine/RichText.* (traced 2026-10-26
  in tabula_rasa.exe); runs are drawn through the Text path. Checked on the ChatHistoryRow template (text drawn, 193 px wide); not
  compared with a game frame.
- UI Interactive mode: an edit box counts as enabled when an ancestor has enabled="true" (the composite loader enables everything
  already loaded under it), so the chat entry and other boxes take typing.

## 0.4.32 - 2026-11-05
- Translucent / Additive-phase TR pieces add their MatEmissive (x gModulateScale 0.5) after the lighting, as the effects' preferred forward
  pixel shaders do ("... x lit vertex colour x 2 + MatEmissive"; TRDiffMapDiffMap* read none). 48 of the 224 shipped non-billboard
  forward pieces set one (ability effects, micromech vials, Luna Cavern's crystals). Ports OpenRasa bb497a0; not compared with a game
  frame (the shader bit 0x200 was already in scene.hlsl). viewport_test RASA_NOFORWARDEMISSIVE=1 turns it off.

## 0.4.31 - 2026-11-05
- Sky layers run their model's own particle systems: BaseWeatherManager::CreateSkyLayer wraps each layer body in a SceneBody, whose
  SetGraphicsBody adds the model's psys mounts, so the Arieki sun (sky_arieki_default_sun.geo, sky_arieki_sun_fx.pfx on hps_vfx1) shows its
  flares and ejecta. One system per mount of each drawn sky's layers, following the layer's node, kept while its sky is drawn (Burning Steps
  at 11:00 checked in a render; not compared with a game frame).

## 0.4.30 - 2026-11-05
- The sun's shadow map follows Client.Graphics.ShadowDistance (traced in DeferredLightingPhase): the same limit 25 + 50 x ShadowDistance that
  chooses the placed-light shadows sets the map size, trunc(limit / 0.035) rounded to a multiple of 128 (at most 2048, the old fixed size at
  100); width = size x 0.035, centre 28 x clamp((width - 15) / 58, 0, 1) ahead (27.37 m at 2048, was 27.7). A lower setting shrinks the area
  sun shadows cover, as the user saw in the game.
- Note: 0.4.20's weapon-idle barrel slide was not noticeable in the game or in OpenRasa (user, 2026-11-05) - the animation data holds a
  13 cm slide; not visible in practice.

## 0.4.29 - 2026-11-04

- viewport_test's RASA_STATEPKGSCAN counts particle attaches and lights hung on an accessory selector. Only two world state packages use
  one, and on their bodies it falls back to the body as RasaEdit draws them, so nothing changes in the editor.

## 0.4.28 - 2026-11-04

- trformats names the last two unread .pfx fields: the PGRP v8 byte is the group's FogEnabled and the PSYS tail its warm-up interval and
  count (2007 PDB). Neither has an effect in the game (no particle shader reads FogIsEnabled; nothing runs the warm-up), so drawing is
  unchanged. viewport_test's RASA_PFXSCAN prints `fogEnabled`.

## 0.4.27 - 2026-11-04

- terrain.hlsl's G-buffer variant carries TRTerrainClient's Terrain_Deferred_NormalGlowSpec (per-layer normal / glow / specular maps, used
  by OpenRasa under `/dl_hqt`). The game draws it only as a debug view, so RasaEdit's terrain is unchanged.

## 0.4.26 - 2026-11-04

- TREmissiveDiffMapDetMapDecMapVertColor pieces (the Arieki / Mycon sun mattes) sample their diffuse / detail / decal textures with the
  material's AddressU / V (3 = clamp), as the effect's pass sets them; water's ModifierTexture wraps where ModifierAddressU / V is 1 (6
  pieces) and clamps otherwise. No visible change on shipped data (those textures are uniform at their edges).
- viewport_test `RASA_PARAMFIND=<key>=<value>` (with RASA_PARAMSCAN) names the models whose pieces set that value.

## 0.4.25 - 2026-11-04
- Forward pieces' placed lights follow the engine's TRasa::LightTriage (2007 PDB, traced): only point lights (spot and plane lights have
  no forward implementation) whose RenderMode is not 1, at most 3 per body, by `Priority` (now read from lights.xml / .ltmp) then
  distance (`SceneView::forwardLightMask`, a per-draw slot mask in the lighting uniforms). Forward pieces with their material maps now
  take those point lights too (their PerVertex shaders add them), except TRDiffMapDiffMap*. viewport_test `RASA_NOFORWARDTRIAGE=1`
  allows every selected light, `=2` none. No shipped view checked changes (no forward piece found in a RenderMode-2 light's reach).

## 0.4.24 - 2026-11-04
- A map usable's embedded (`anim` property) animations keep playing beside its state animation, as the engine's AnimationBlender runs
  both (SceneBody::PlayEmbeddedAnimations and the state's PlayAnimation share it): the state model merges them ("%state;embedded"), their
  material tracks run under the state pick's. Shipped, over all maps (viewport_test `RASA_USABLEANIMSCAN`): only the 3 Forean fire pits
  differ - their coals' scroll ('Material #40') now moves beside the fire. Bone-less models with a state animation load its tracks too.

## 0.4.23 - 2026-11-04
- Pal UV tracks settled: no vertex or pixel shader of the Pal normal-map effects or TRHair reads TexCoordTransform (only their Overdraw /
  Complexity debug techniques do), so their stored transforms and EFCT UV tracks do nothing in game - the forward (Additive / Translucent
  phase) path no longer applies them. PalDiffMap's own vsStaticNoLight does apply TexCoordTransform0 (MATRIX_COLUMNS), and its pixel shader
  outputs the texture as is: PalDiffMap pieces are now drawn unlit.

## 0.4.22 - 2026-11-04
- Bodies out of view still cast sun shadows (as OpenRasa c1cb6d6): map entities, terrain chunks and server objects whose volume reaches
  the sun's shadow map are queued shadow-only (`Renderer::setShadowOnly` / `sunMapCovers`) - the game gathers the sun map's casters
  with the shadow view (DeferredLightingPhase::RenderGlobalShadowMap), not the main view's list. Before, a tree just off screen lost
  its shadow on the ground in view, so shadows changed with the field of view. Checked at Alia Das (eye 789.5 296 317.4, noon, FOV 8
  aimed at the camp's shaded ground): the dappled band whose canopy is out of view now shows (40,464 pixels differ from the old
  build). Clutter is still left out off screen (its off-screen casting is not traced).

## 0.4.21 - 2026-11-04
- Effects are read from their compiled files (trformats `effect.h`: each .fxc's techniques - RenderMode / TransformMode / TechniqueMode -
  and default Phase; the highest SP_ variant). The engine's rule (gfxDisplayList::AddPieceInstance, 2007 build): a piece is drawn only
  with a technique of the render mode it is asked for - the deferred one in the Opaque phase, the forward one in forward phases (Sky,
  Translucent, Emissive, Additive ...) and the fade band, the shadow one in shadow maps; no fallback. So the skinned opaque pieces of
  TRDiffMapDetMapDecMapVertColor / TRDiffMapGlowMapVertColor and an Opaque-phase TRAdditive piece are not drawn; shadow casting follows
  the table (no name list). viewport_test RASA_FXSCAN=1 lists every effect, RASA_FXSCAN=pieces the shipped pieces the rule hides.
- An effect's own default Phase applies to pieces that set none (TREmissive* Emissive, PalToolMaterialNoMap / billboards Translucent ...).
- Untextured materials: PalMaterialNoMap (deferred albedo = MatDiffuse; forward vertex-lit), TRMaterialNoMapStatic (forward only, x 2),
  PalToolMaterialNoMap (forward only: a Ghost pass where hidden - depth GREATER, GhostAlpha - and a Solid pass, DepthBias). Shader mode 7.
- TREmissive* pieces on models draw in their Emissive phase: unlit, opaque, no fog, no shadow, texture x vertex colour x MatDiffuse x 4 +
  (MatEmissive - 0.5) x 2 (psNormal; the offset's preshader reads MatEmissive).
- Sky layers: every piece draws with its forward technique (SkyLayer puts the whole body in the Sky phase, a legacy subphase) - the fog
  ring of sky_concordia_fog_ring.geo and the Mires mothership's Pal hull again (0.4.17's "not drawn" rested on a capture search that could
  not find any layer but the dome).

## 0.4.20 - 2026-11-04
- Posed objects and figures take their texture-transform (material) tracks from the idle / state pick being played, at its own time,
  instead of the model's first animation (e.g. the Brann dissection table's laser follows its current pick).
  viewport_test RASA_NOIDLEMATERIAL=1 = the old sampling.
- NPC weapons play their Weapon Idle (objectanimationmgr.PlayWeaponAnimation(WEAPON_IDLE) from UpdateAppearance: spec 1, family 155,
  looping) on the weapon slot's accessories - e.g. the rifles' barrel slide. viewport_test RASA_NOWEAPONIDLE=1 turns it off.

## 0.4.19 - 2026-11-04
- Special-FX accessories (ACCY) read their v7 / v8 fields: bodyScale (only those with it take the body's scale - the rest, about 600 of
  the 859 shipped events, are drawn at scale 1, e.g. on a scaled map usable) and minRelevance (OpenRasa's relevance gate).
  viewport_test RASA_PKGSCAN=accyflags lists them.

## 0.4.18 - 2026-11-04
- An AOPC (animate opacity) event with an accessory selector fades only that accessory, not the body (SfxAnimateOpacityEvent::Trigger,
  2007 build): such events no longer fade a state object. 57 gesture packages use it to hide the weapon in hand.

## 0.4.17 - 2026-11-04
- TRCylBillboard pieces are drawn: upright sprites turning about the world vertical (vsCylBillboardDirHemiPnt, disassembled): the
  "PC Gamer" Logos accessory's flag panels (arch_eloh_logos_pcgamer_v01). Billboard shaders copy UV set 0 unchanged, so material
  tracks on billboards (vfx_enemy_halo) have no effect in the game either - nothing to play.

## 0.4.16 - 2026-11-04
- Particle groups with the multiply blend (SrcBlend ZERO, DestBlend SRCCOLOR: frame x texture colour) draw through their own pipeline
  (they were drawn alpha-blended).

## 0.4.15 - 2026-11-04
- Placed lights follow the engine's RenderMode (2007 PDB TRasa::Light::RenderMode: 0 Legacy, 1 Deferred, 2 All, 3 None): a RenderMode 0
  light lights forward pieces only (8 map lights, e.g. Concordia's "Ambient Light LEC Cave"), RenderMode 3 none.
- Special-FX package lights take the SLIT event's ShadowQuality and (v5) RenderMode.

## 0.4.14 - 2026-11-04

- Additive pieces read their textures clamped where the material sets Diffuse / Detail / DecalAddressU or V to CLAMP (3): the Arieki /
  Mycon sun discs and coronas, the Brann bomb acceptor, a toroid cannon effect (both axes clamped when one is - UNVERIFIED).

## 0.4.13 - 2026-11-04

- Use-state accessories (special-FX ACCY events of map usables and server objects) hang on the connection point the event names (on
  the object's model, or the outer accessory for a nested package's) instead of the object's origin, and show their loop phase when
  they have one (the intro animation before). One-shot accessories still stay (the game removes them after one play - UNVERIFIED here).

## 0.4.12 - 2026-11-04

- Models with several `anim` properties play all of them (SceneBody::PlayEmbeddedAnimations blends each in, looping): merged at load,
  each track looping on its own animation's length; a bone both drive keeps the lower-priority track. 8 models: sky_light_rays (clouds +
  rays), the Foreas / Arieki stars, the Torden Mires mothership (+ dropships), the Eloh Vale waterfall canyon (cliff obelisks + waterfall),
  the messenger machine room, the Brann junkyard entrance, a Logos stone. Before, only the last value played.

## 0.4.11 - 2026-11-04

- Alpha-tested TRDiffMapVertColor pieces cut on texture alpha x vertex alpha (the deferred shader's 2 x diffuse.a x vertex.a x MatDiffuse.a
  below 0.9; their vertices keep their alpha now) - 7 shipped pieces have vertex alpha below 255 (the Forean armour / weapon shops, the urn,
  Pinhole Falls, lily pollen / glow, a water leak).

## 0.4.10 - 2026-11-04

- Translucent / Additive-phase TR pieces keep their material maps, from the forward pixel shaders: TRDiffGlossMapEnvMapVertColor (glass in
  display cases, counters, barrels, crystals) reflects the region's environment cube by diffuse alpha x MatSpecular.z and blends by vertex
  alpha x MatDiffuse alpha (it used the gloss alpha as opacity and drew frosted white); TRDiffMapDetMapDecMapVertColor gets its decal;
  the others' forward "+ MatEmissive". Skinned pieces only for the gloss-env effect (the others' skinned Fallback techniques have no decal
  or reflection). Translucent Pal* pieces use the Pal forward path. viewport_test RASA_NOFORWARDMAPS=1 = the old drawing.

## 0.4.9 - 2026-11-04

- lights.xml lights sit at Position + WorldOrientation x Offset (71 map lights have an Offset; Position / WorldOrientation set the light's
  world node, Offset its local transform). The light inspector shows and edits the file's Position.
- Cut-out thresholds as the deferred shaders: TRDiffMapDetMapDecMapVertColor cuts below 0.9 (was 0.45); the DetGloss pair's colour pass
  does not cut at all (AlphaTestEnable cuts only its shadow pass). viewport_test RASA_ALPHATESTSCAN lists alpha-tested pieces' vertex alpha.
## 0.4.8 - 2026-11-04

- The DetGloss TR pair (TRDiffMapDetGlossMap(Env/Dec)MapVertColor, 1,240 pieces) fades in the distance band: its forward shader does read
  vertex alpha x MatDiffuse alpha (an earlier note said it did not, so these pieces popped).
- Sun shadow cut-outs follow the shadow shaders: alpha-tested pieces cut at diffuse alpha 0.8 (not the colour pass's 0.45 / 0.5), TRHair
  hair cards cut on their diffuse alpha (they cast whole quads before), swaying foliage at 0.25; the same for placed-light shadows.
- TRDiffMapGlowMapHueVertColor's specular power is MatSpecular.x / 255 (a broad sheen, not a tight highlight).
- TRDiffMapVertColorNoFog (front-end scenes) is a known TR effect, so its material tracks play.
- PalDiffMap takes its effect's default phase (Particle: additive) when the piece sets none (prop_hum_seismicdevice_v02).
## 0.4.7 - 2026-11-04

- Sky: the sun glow / halo layers (TRSkyAdditiveDiffMapVertColor: the plain additive shader x the layer's MatDiffuse) are drawn, and
  the sky mattes of TREmissiveDiffMapDetMapDecMapVertColor (Foreas / Earth moons, Arieki and Mycon suns, the NYC skyline) get their
  detail and decal maps - the Foreas moon's grey matte crescent, the suns' surface detail.

## 0.4.6 - 2026-11-04

- Lava (TRLava, 93 pieces on 57 models: Arieki lava rivers, lakes, falls, Bane goo lakes) is drawn with the game's shader: unlit,
  diffuse / emissive blended by vertex alpha, plus the volume map, decal, and an alpha that fades with the depth beneath the surface
  (ClampDepth, the ModifierTexture ramp); drawn in the water phase, two-sided. Its material tracks now play. Before, it was drawn as
  a plain textured surface.

## 0.4.5 - 2026-11-04

- Model `anim` values of the form "name.anm,markers" are split at the comma, as the engine does (SceneBody::PlayEmbeddedAnimations):
  396 Logos stone models name "arch_eloh_logos.anm," and their energy glow did not play.
- A posed model's static aniso piece takes its bone's frame for the facing term (it faced away on rotated bones and vanished).

## 0.4.4 - 2026-11-04

- Server teleporters and Kraftwerks stations play their use state's animation (usabledata.animation), as ambient figures and map usables
  already did: the Gangus Outpost wormhole opens its arms and shows its ring of lights and vortex glow.
- Material (texture) tracks bind to piece groups ignoring case, as the game's string ids do ("LIGHTS" drives the 'lights' pieces).
- Special-FX lights on a contact point are oriented by the whole point frame (its bone x the point), not the point's rotation alone:
  spots on rotated bones pointed the wrong way (the dropship beam's light lit the ground beside the landing pad).
## 0.4.3 - 2026-11-04

- Lit pieces no longer turn their normal towards the camera; only a face seen from behind (two-sided materials) turns it round, as
  the game's G-buffer shaders do. Smoothed normals on corner faces seen edge-on lean away from the camera and were turned round, so
  lights behind lit them (bright strips on the edges of Alia Das's walkway pedestals, arch_forean_village_junction_straight_v02;
  compared with retail /dl_shownormals and /dl_showlight).
- Sky layers turn about their axis in their own frame, then the initial yaw / pitch / roll (the engine's order); special-FX particles
  towards a target play nothing without targets.
- Shared shaders for OpenRasa: forward-phase pieces' MatEmissive (trBits 0x200), the game's unused reflective water technique as a
  variant. trformats: PFX / PFXP / PFXS / PFXT fields and hue flags as traced.

## 0.4.2 - 2026-11-01

- Terrain holes are cut by a per-sample mask filtered over the four surrounding samples, as the game's base alpha mask (flag 0 clear,
  no patch data or outside the terrain's bounds = no terrain), instead of the mesh's interpolated vertex alpha. Holes look the same
  in RasaEdit; the shared shader needs it for OpenRasa's game terrain mesh, whose triangles span many samples.

## 0.4.1 - 2026-11-01

- Water shader: the game's WaterFallback technique (retail draws it when the Refractions option is off; the water body blended over
  the scene without distortion, plus specular, unfogged). RasaEdit itself still always draws the refraction technique; the shader is
  shared with OpenRasa, which switches it with the option.

## 0.4.0 - 2026-10-31

Rasa.NET development ac4ad95f (World migrations 318):
- Squad types: "Tether (m)" (how far a member goes from its leader in a fight, 0 = none) and "Leader is a bystander".
- World destructibles: "Sealed" (a force field players cannot shoot down; a mission's TakeDownField action takes it down).
- Missions: action kind 14 "take down force field" (item intent take-down-field with its destructible), events 17 "spawn pool
  cleared" and 18 "player detected" (subject = a spawn pool, picked from a dropdown).
- Server checks follow the new validator: take-down / cleared-pool / player-detected references, scoped scene set targets 1..N,
  scene counterGroups (a mission whose groups do not part its scene set is shown as not operational - never offered, readiness
  unaffected), mission.rewarded radio sources, the new scene world intents (hide spawn pools, kill, bark, pose), damagedSequences,
  boundMapContextId, item counterObjectiveId, the seven new mission scripts; scene contract regenerated.
- Older worlds without the new columns load and save as before.

## 0.3.1 - 2026-10-31

- Maps list: a table with Name and Folder columns and a horizontal scrollbar.
- Overview: choosing a region in the radar dropdown (or Auto) fits that region's map to the panel; before, it kept the previous
  region's framing.

## 0.3.0 - 2026-10-31

- Navmesh workspace: an Overview panel (radar map or terrain relief, the camera's arrow; a click selects a map object, a double-click flies
  the 3D view there), tabbed with the Viewport. An older saved layout shows it floating: View > Reset panel layout docks it.
- Maps list: each map by the client's English name with its folder (e.g. "Velon Hollow  (adv_foreas_howlingmaw_deathburrow)"); the
  filter matches either.
- UI canvas text: the fonts' gasp table followed (1-bit hinted glyphs at 9 - 16 px, as GDI draws them) and antialiased text as bright as
  GDI's.
- Material animation tracks in the game's order (translation before rotation and scale): scrolling textures with a scale or rotation
  move at the game's speed.
- Format work for OpenRasa: special-FX accessory phases and the follow flag, sound and projectile event fields; deferred shading entry
  points in the shaders.

## 0.2.1 - 2026-10-29

- The Navmesh workspace moved to the SERVER group (the navmesh is a server file). It still reads no World database data.
- Navmesh comparison (off by default): Result > "Compare with the server's navmesh" draws Rasa.NET's own .nav for the map in blue / amber
  over the built one and runs the path test on it too (orange path, "Server:" line).

## 0.2.0 - 2026-10-29

- Navmesh workspace: builds a map's server navmesh (.nav) and cover (.cover) from the client's collision with Recast / Detour,
  Rasa.NavMesh's presets, a path test.
- Navmesh exclusions: map objects become obstacles and their footprint is cut out (`<map>.navexclude.json`).
- Navmesh brush: paint or erase the navmesh with an adjustable radius and height; each stroke rebuilds only the tiles it touches;
  undo / redo (`<map>.navpaint.json`).
- Squad editors (NPC squad types, paths, spawns) and creature scale (Rasa.NET development ec5d1916).
- Client workspaces no longer show server data (the server navmesh layer is in the World database workspace only).
- Rendering and format work since 0.1.0b: particle systems on the engine's clock and step budgets, the game's view far plane and fog
  limits, terrain heights as the game scales them, foliage sway rate, shadow casting by class, sky layers turning by the day, TRN2 / TRNS
  overlays and AOPC fades, Bink movie preview, UI canvas fixes (frames, radar mask, buttons, 1-bit glyphs).
- Version shown in the window title and Help > About.

## 0.1.0b - 2026-10-24

- Server navmesh layer and viewport Go to.

## 0.1.0 - 2026-10-22

- First tagged build.
