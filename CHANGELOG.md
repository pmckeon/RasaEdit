# Changelog

RasaEdit's versions follow `MAJOR.MINOR.PATCH`. Each release build bumps `project(... VERSION ...)` in CMakeLists.txt, gets an entry
here and a git tag `v<version>` on the commit it was built from. The version shows in the window title and in Help > About, which also
gives the commit (`-dirty` when the build had uncommitted changes); packages are named `RasaEdit-<version>-<platform>`.

- MINOR: new workspaces, panels or editable data.
- PATCH: fixes and rendering corrections without new editing features.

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
