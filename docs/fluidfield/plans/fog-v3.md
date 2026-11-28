# Ground fog v3: a heavy fog layer on a baked height map (D194)

Goal: replace fog v2's three nested wind levels with one simple model, a thin heavy layer of fog lying on a baked height
map, drawn as a volume. Simpler, lighter and better looking, in the same budget: 1 ms GPU in total, nearly nothing on the
main thread. Fog-v2 (`fog-v2.md`) sections 4 (placement and timing) and 5 (look) carry over unless noted; its sections 1-3
are replaced.

Why: fog isn't air. Carrying it on an incompressible air sim leaked across ledges, needed a pressure solve, and every fix
added machinery (air-height tags, face walls, two fog layers, level matching, three levels with hand-offs). In a fog layer
fog only flows from a higher fog surface to a lower one: ledges, pooling and draining all follow from that one rule.

## Design

### 3.1 Ground (`GroundTiles`, replaces `GroundHeightMap`)

**Tiles:**

- **Size:** fixed world squares, 1,024 units across at 8 units per texel (128²).
- **Contents, two channels:** **height**, and **flags** (bit 0 _fog may form_, bit 1 _rock/log_, bit 2 _steep_, carries no
  fog).
- **Built from** the landscape plus `GroundMeshes`' triangles, with today's classification:
    - plants, clutter, effects, markers and critters are ignored;
    - rocks, logs, trees, stumps and mountains are rock/log;
    - everything else goes by facing: up within 300 u of the landscape is ground, except `Landscape\` meshes which count at
      any height; steep is flagged.
- **Solid hollows:** boats, ships, carts, wagons, furniture, coffins and troughs count as rock: fog forms inside a boat
  otherwise (Riverwood, 2026-11-11). Tents stay ground. Add a model family here with the spot that showed it.
- **Fires** (campfires, fire pits, fireplaces, braziers, forges, smelters, hearths, fire effects) clear the fog round them.
- **Overhangs (D195):** two levels per column: the top surface and, under an overhang, the floor below it (height and
  flags for each).

**Building:**

- On a **worker thread** under a time budget, nearest first and biased toward the direction of travel.
- The main thread only copies the statics' triangles (as `GroundMeshes` does now) and later uploads finished tiles.
- **Disk cache:** per worldspace, keyed by the load order (plugin list hash) and the tile's coordinates. Written once, when
  a tile is first built, never during normal play.

**Resident texture:**

- The tiles round the player, mapped into one toroidal texture (for example 1,024² at 8 u = ±4,096 u). Scrolling copies
  tiles; nothing is rasterised.
- Where a tile isn't ready, it's filled from the landscape (tier 2) at once, and replaced when the tile arrives.

**Far ground (agreed deviation, 2026-11-12):** the landscape's own depth (`LandscapeDepth`): during the depth pre-pass every
landscape pass (LOD landscape included) is drawn once more into a depth target of its own, the way Terrain Blending does
(hooks chained, no CS core change). The distant fog is one lookup per pixel: a layer on the surface where the scene's depth is
the landscape's (trees, rocks and buildings stand in front; water lies over its bed), reaching Distant Fog Reach (default
90%) of the drawn landscape's reach. Replaced a first try the same night that rasterized the LOD meshes into a height map
(its heights did not match the terrain drawn). Replaces the Terrain Shadows height map below: decoded on 2026-11-11 it is quantized in ~2,056 u steps, too coarse
for a 20 u layer. The loaded-landscape middle tier (below) was built late, the same day.

**Far ground (as first planned):**

- The Terrain Shadows height map for the worldspace (`features/Terrain Shadows - Heightmaps`). Its filename encodes the
  extents; reuse `TerrainShadows::HeightMapMetadata` and its loader. Load it ourselves if Terrain Shadows is off.
- **Modded worldspaces without one:** loaded-cell landscape only, so the far fog's range is shorter. A user-generated
  height map (xLODGen style, which Terrain Shadows already parses) is the fix.

### 3.2 Fog solver (`FogSolver`, replaces `WindSolver` for the fog)

**Grid:** one 512² toroidal grid round the player, 12 u a cell (±43 m; fixed since item 9k, which removed the Fog
Detail setting's 16 and 24 u). The bed for each cell is the tiles' ground, from 2×2 fine texels, keeping
steps sharp (the highest where a step crosses the cell).

**State:**

- `Depth` (R32F);
- `Flux` (RGBA16F: outflow east, west, north, south);
- `Velocity` (RG16F, derived from flux/depth, for confinement, wisps and the draw).

**One step per frame, three passes:**

1. **Inputs:**
    - **Sources:** fill toward Ground Thickness where _fog may form_, at a rate set by Ease In:
      `depth += SourceRate * max(GroundThickness - depth, 0) * dt`.
    - **Evaporation:** `depth -= EvapRate * max(depth - PoolDepth, 0) * dt`.
    - **Cuts:** remove depth.
    - **Pushes, weather wind and vorticity confinement:** add to the flux, using last step's velocity.
2. **Flux:** each outflow accelerates by the surface difference to that neighbour, `(ground + depth) here − there`, times
   the fog's reduced gravity.
    - **Rocks and logs (one-way):** flow _into_ a rock/log cell is allowed only if this cell's ground is above the rock's
      top. Fog may land on it from above; it drains off by the same rule.
    - **Ledges and spill:** nothing special, they follow from the rule.
    - Scale outflows so a cell never sends more than it holds. This is the standard pipe-model limit, and it keeps depth
      ≥ 0 and conserves fog.
3. **Depth and output:** depth += inflow − outflow. Derive the velocity, and write the column texture (3.4).

**Seeding the settled field:**

- **After a load, fast travel, teleport or reset**, depth starts from the settled field instead of zero:
  `min(PoolDepth, GroundThickness + hollowness · k)`. Hollowness is the ground's depth below its blurred surroundings,
  computed on the GPU from the ground in one pass.
- **During play:** nothing is seeded, so fog builds and pools gradually.

**Weather and time:** for now, scale Ground Thickness and Pool Depth by one _fogginess_ value (0–1, fixed until the
placement step). Fog arriving raises both slowly, so fog forms on slopes, drains, and fills low spots first. Fog leaving
lowers both, so pools shrink from the top.

**Removed:** levels, parent/child, absorb, edge bands, wake/idle, the far update rate, air height, the wall mask, face walls
and the second fog layer.

### 3.3 Movers (push and cut)

- **Gathering:** the existing `AirSources` (bones: feet, calves, hips, whole bodies for creatures), extended, under one
  ranked list (distance × speed, caps per kind, coarsening skeleton → capsule → none), as in fog-v2 section 3.
- **The primitive:** a segment (from, to), a radius, a z range (bottom, top), a push velocity and a cut amount.
- **Mid range:** one capsule per actor (or per limb group) **splatted** into a force texture at the sim's resolution. The
  splat stays area-bound, with integer atomics as now, but needs only **force x, force y and cut**, not seven channels.
  Pushes go into the flux in pass 1, so fog piles in front, parts, and leaves a wake.
- **Close range (Contact Radius, 18 m, fixed since 2026-11-24, item 9f):** every bone, weapon and projectile capsule is also drawn each
  frame into a **contact map**: a 2D texture round the player at about 6 u per texel (512² ≈ ±22 m), storing the cut's
  bottom and top height. The draw reads one texel per march step and clears fog inside that height range, smoothly. That
  gives exact leg- and blade-shaped holes in 3D without a finer sim. The same capsules also push the sim.
- **Mover order** (after the foundation works):
    1. bones and torso motion;
    2. melee swings (swept segment from last frame: push along the swing, cut along the blade);
    3. projectiles and spells (path segments, beams as continuous lines, a burst on impact);
    4. explosions (radial burst plus cut);
    5. shouts (a cone push);
    6. physics bodies above a speed threshold (ragdolls by their bones).
       Projectiles and explosions come from hooks or events, not reference scans.

### 3.4 Column texture

Written by the solver's output pass for the sim area: **depth**, **velocity**, and **churn** (speed plus |curl|, for the
lift). The ground comes from the resident ground texture at 8 u, so ledges stay sharp in the draw even though the sim is at
16 u. A **max mip** of `ground + depth` lets the march bound each ray cheaply.

### 3.5 Draw (rework of `GroundFogCS.hlsl`)

**Keep:** the half-resolution march, the depth-aware composite, the sun HG plus ambient lighting, and self-shading from
the distance to the fog top.

**The slab:** per march sample, ground (fine) + depth (column) give the fog's bottom and top.

- **Density:** `Density × profile(height in column) × noise3D`.
- **Profile:** dense at the bottom, breaking into clumps toward the top.
- **Across a step:** bilinear only between columns whose ground is within a step of the sample's ground, so there's no fog
  ramp hung across a ledge. That's one comparison per tap.

**Ray bounds:** from the max mip, replacing the 10 band probes. Start at 16–24 steps and keep the existing geometric step
growth.

**Far fog:** beyond the sim grid, the same slab with the far height map and the settled-field depth (no sim). Fade from the
sim's depth to the settled depth over a band at the grid's edge. They match because the sim starts from the settled field.

**Fluff:**

- **3D noise:** 64³, R8, built once at startup like today's 2D texture. Carried by the column's velocity (two-phase flow
  mapping on xy) and drifting slowly upward.
- **Puff by depth:** clumping and top billows scale with depth, so 40 u pools billow and 20 u flats stay calmer.
- **Lift:** churn raises the top locally, and it settles back.
- **Wisps:** a few above the top around movers and in deep pools.

**Contact cuts:** within Contact Radius, density is zero (soft edge) inside the contact map's height range.

**Removed:** the two ground maps' level logic, the overhang floor, the three-level fog/wind sampling, level matching, the
resting-pattern hash per sample, and the 2D wisps and billows.

### 3.6 Settings and debug

**Settings:**

- Enabled.
- Density.
- Ground Thickness (20).
- Pool Depth (40).
- Ease In (s).
- (Fog Detail is gone since item 9k: the cell size is fixed at 12 units.)
- Stir (push strength).
- Debug View.

**Gone:** Pressure Iterations, Sim Levels, Fine Radius, Far Update Rate, Wind Damping, Refill, and Fog Thickness (now
Ground Thickness).

**One debug view:**

- **Grey:** fog depth on the ground.
- **Green:** fog may form.
- **Red:** rock/log.
- **Yellow:** steep.
- **Blue:** unknown, or the far tier.
- **Overlay:** the contact map.

**Always switch the debug view off after a test, and say so.**

### 3.7 Code: keep, rewrite, delete

| Keep                                                                                                                                                                                                                  | Rewrite                                                                                                                                                                             | Delete                                                                                                                                                       |
| --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `GroundMeshes` (triangle reading and classification), `LandscapeCache`, `Field`, `AirSources` (extend), the noise builder (make it 3D), the half-res march and composite plumbing, the profiler and GPU-span wrapping | `GroundHeightMap` → `GroundTiles`; `SplatCS` (three channels plus the contact map); `GroundFogCS` (slab, far tier, fluff); `FluidFieldGroundFog.{h,cpp}` (one solver, new settings) | `WindSolver.{h,cpp}`, `AddForcesCS`, `AdvectCS`, `DivergenceCS`, `JacobiCS`, `ProjectCS`, `AbsorbCS`, `WallsCS`, `FogCS`, `Levels.hlsli`, `FogPattern.hlsli` |

`ShallowWaterSolver.h` includes `WindSolver.h` only for `StepParams`, `NameFn` and `CompileFn`. Move those three into a
small `FluidField/SolverCommon.h` first, so Shallow Water builds unchanged; note that one-line touch in the commit.
Nothing else uses the wind solver; checked on 2026-11-11.

---

## Steps

Each step ends with a build, an in-game check by Victor, and its own commit. Measure GPU time standing and walking at the
test spot each time.

| Step                       | Contents                                                                                                                                                 | Accept when                                                                                                              |
| -------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------ |
| 1. Ground tiers            | `GroundTiles` (worker, budget, cache), resident texture, landscape fill, far height map, flags                                                           | Debug view correct at the Riverwood ledge spot; fog area complete instantly on arrival; main thread under 0.1 ms walking |
| 2. Fog solver              | `FogSolver` (three passes, one-way rocks, sources and evaporation, settled seeding, confinement); delete the wind levels; new `SolverTest` cases (below) | Tests pass on WARP; in game, pooling in hollows, 20 u flats, ledge fog spilling but never climbing, rocks clear          |
| 3. Draw                    | Column texture, slab march, far tier, max-mip bounds                                                                                                     | No arc, no fog hung across ledges, seamless sim-to-far; draw ≤ 0.65 ms                                                   |
| 4. Movers foundation       | Three-channel splat; contact map; bones at close range, capsules at mid                                                                                  | Walking parts the fog with leg-shaped holes up close and wakes further out; the ledge A/B test passes                    |
| 5. Fluff                   | 3D noise, profile, puff by depth, lift, wisps                                                                                                            | Victor judges real Z depth, not a sheet                                                                                  |
| 6. More movers             | Attacks, magic, projectiles, explosions, shouts, physics, in that order                                                                                  | Each one visible and within budget in a fight scene                                                                      |
| 7. Placement, timing, look | Fog-v2 sections 4 and 5: sources by water, swamp, forest and dungeon; weather and time; sun shadows, sky light, local lights                             | As fog-v2                                                                                                                |

**`SolverTest` cases (WARP, CPU reference):**

1. With no sources, evaporation or movers, total fog is unchanged after N steps.
2. A bowl fills level and stops at Pool Depth.
3. A ledge: fog on top spills over the brink; fog on the floor never rises onto the top.
4. A rock cell: fog beside it never enters; fog from a higher neighbour lands on it and drains off.
5. A push conserves fog: it piles in front and thins behind.

**Budget:** 1 ms GPU in total at Riverwood, standing and walking.

- Rough targets: solver ≤ 0.15 ms, splat and contact ≤ 0.1 ms, draw ≤ 0.65 ms, uploads near 0.
- Main thread ≤ 0.1 ms; the tile worker is separate.
- These are estimates. Report the measured numbers, and say plainly if a step goes over.

---

## Testing in game

- **Spots:** record a new save at the Riverwood ledge used on 2026-11-11, `FluidField_FogLedge`, in
  `C:\dev\cs-deploy\tools\test_spots.json`.
- **Standard conditions:** 12:30, clear weather (send `fw 81a` twice after a load), timescale 0.
- **Ledge A/B test** (as on 2026-11-11):
    1. Victor stands on the ledge, camera looking down at the floor below. Shot A.
    2. He walks along the edge, then takes shot B.
    3. Repeat with the debug view on and off.
    4. Do the same from the floor.
- **Fast travel test:** arrive at a foggy spot and check the fog is settled at once.
- **Weather test:** switch to a foggy weather and check the fog gathers in low spots first.
- **Build and launch:** `REPO=/c/dev/skyrim-community-shaders-fog bash build.sh`, and the same `REPO` for `launch.sh` and
  `fxc2.sh`'s `ROOT`. The staging folder is shared with the waterfall work: rebuild before testing.

---

## Working rules

- **Ask before restarting or closing Skyrim while Victor is in it or looking around.** Don't drive his camera or teleport
  him mid-look. Save his view before a restart and restore it after.
- When a script relaunches the game, make sure it's finished (fog on, time and weather set, camera restored) before
  handing over. Say when it's ready.
- Never leave a debug view on without saying so.
- Pixel-shader-only changes can be swapped into the running game. Compute-shader and DLL changes need a restart.
- Comments are the shortest clear message: why and constraints only, no history (memory `fluid-field-comment-style`).
- Commit locally per step and never push. Keep formatter churn in its own commit.
- Report honestly: measured versus estimated, seen in game versus only built.

---

## Open

- **Pipe model look:** if wakes look too smooth even with confinement, switch the solver to full shallow-water equations
  (same state plus advection).
- **Brink spill:** it stays. Revisit only if it's hard to make look good.
- **Overhangs:** two levels per column (D195), replacing one.
- **Interiors and dungeons:** no landscape or world height map. Ground from the mesh tiles alone (fog-v2 section 4 has the
  dungeon list).
- **Water:** still water counts as ground at its surface, with a strong source; fast water gets strong evaporation. That
  belongs to step 7.
- **Next round (Victor, 2026-11-24):** after the merge of upstream dev (b4003cca8), a RenderDoc capture to read the
  fog's cost per pass in one frame (and whether it is drawn twice a frame), and to investigate where the fog is placed
  wrongly. **Captured (2026-11-24, two interior frames, 2560 x 1440, Samples 48):** drawn once a frame in both; the
  march 0.84 and 1.67 ms, the composite 0.13, the temporal blend 0.05, the cell pass 0.08 to 0.09, the top map 0.09,
  the sim 0.26 to 0.28 (GPU, least of 5 replays). The costs are taken up in items 2b to 2d; the placement is still open.
- **Vanilla ground fog effects (Victor, 2026-11-24, for later):** remove the game's own ground fog and mist effect
  meshes and use where they stood as sources for ours. `GroundMeshes` already sees and skips the `effects\` models; the
  `HiddenObjects` helper removed in 89a73930f hid such meshes for the water features and can come back for this.
- **Upstream since the merge:** Linear Lighting now follows the Post Processing mode (no setting of its own): the fog's
  look was tuned with it on. Exponential Height Fog's near grid mapping changed (`ComputeGridZParams`): item 18 should
  use that helper.
- **Distant layer (Victor, 2026-11-24):** the landscape depth pass stays, but the distant fog itself needs a visual and
  logic pass: it lights badly and climbs steep mountains far off. Its reach slider only fades it; the pass still draws
  the terrain to the horizon. Terrain Blending's terrain depth cannot replace the pass (near terrain only, overwritten
  before the fog draws).
- **Ground logic (Victor, 2026-11-24):** indoors the navmesh puts fog in unwanted places and the build runs the whole
  outdoor pipeline to pick a floor: the indoor logic needs refining as a whole, after the hole log's result (TEMP log in
  `GroundTiles::Build`, cache version 17). Outdoors wants a logic pass too, later.
- **Navmesh seams (fixed 2026-11-24, approved by Victor):** indoor tiles were handed navmesh triangles within 8 units
  but spread the floor over 56, so strips along tile borders got no ground (Bleak Falls Barrow: 799 texels in 41 of 100
  tiles). They are now handed the triangles within 56 units; cache version 18.
- **Hole log result (2026-11-24, seven tiles of Bleak Falls Barrow, the hall's not among them; log removed):** of the
  navmeshed texels left without ground, 2,406 had nothing drawn and 1,069 only wall-class faces (settled tiles with no
  floor read), 1,350 had rock in place of a floor within the navmesh's reach, 2,289 a top out of reach (one sample: the
  same rock-over-floor case after the step-edge rule cleared its flag). Both causes go into the indoor ground rework.
- **Coexistence:** agreed change (Victor, 2026-11-12): coordinate with Exponential Height Fog (action plan items 18-23);
  back off only for GroundFog (Nexus 198571).

---

## Action plan 2026-11-12

**For:** the agent continuing Ground Fog on Windows, in worktree `C:\dev\skyrim-community-shaders-fog`, branch
`fluid-field/fog-v3` (last commit `034618321`).

**Source:** a review of that commit's code and the 2026-11-11/12 session, and Victor's selection and order of the items
on 2026-11-12. Nothing here is built.

**Plan record:** add this as a section of `docs/fluidfield/plans/fog-v3.md` ("Action plan 2026-11-12"), in its own docs
commit.

**Order change (Victor, 2026-11-19):** after item 9, items 18, 18b and 20 (as rewritten on 2026-11-19, below) come
next, ahead of items 10–17.

**Order:** Victor's (revised 2026-11-12): correctness first, then the optimisations (draw, sim, CPU), then the missing
features. The draw items (3–4) should bring the fog back under its 1 ms budget before the features add cost. Report the
measured cost after every item.

**Rules:**

- Follow `fog-v3.md`. Explain before changing anything; warn Victor before deviating, even when he asks for the deviation.
- Ask before restarting Skyrim while he's in it. Never leave a debug view on without saying so.
- Report measured versus estimated, and seen in game versus only built.
- Commit locally per item. Never push.
- Staging still has **Waterfalls and Shallow Water switched off** (crash isolation). Leave them off for fog work unless
  Victor says otherwise, and remind him before any waterfall session.

---

### 1. Ground fallback in the sim (review problem 1)

**Problem:** where a ground tile isn't resident, `FogBedCS.hlsl` falls back to the Terrain Shadows far height map
(`FarHeight`). That map is quantised in ~2,056-unit steps. The draw falls back to the loaded landscape (`LandMap`,
32 u), so after a load and at the tile window's edge the sim runs on wildly wrong ground until tiles land.

**Do:**

- In `FogBedCS`, fall back to `LandMap` (the same lookup as the draw's `LandGround`: height, and the flags for fog may
  form and water). Closed only where neither exists.
- Remove the far height map entirely: the `FarHeight` binding, `FarScale`/`FarOffset`/`FarZ`/`HasFar` in both shaders'
  constants, the unused `FarGround` in `GroundFogCS.hlsl`, and its loading in `GroundTiles` / `FluidFieldGroundFog`.
  Nothing else uses it. Check with a search before deleting.
- Bump the tile cache version only if the tile format changes; it shouldn't.

**Accept:**

- A new `SolverTest` case: with no tile resident, the bed equals the landscape map's height.
- In game, after a fresh load (`coc Riverwood`), fog lies on the right ground from the first second, with no sliding
  or reshaping as tiles arrive.

### 2. Ray bounds from a max mip (review problem 2; also draw optimisation 2)

**Problem:** `FogOverRay` clips the fog band from the ground under the camera and under the ray's end only. A rise
between them, higher than both, gets its fog cut out. That's the moving-arc failure from v2.

**Do (the plan's max-mip bounds; one implementation covers both review items):**

- **Build the mip:** after `FogDepthCS`, a pass builds a max mip chain of the fog's top, `bed + depth × FLUFF_REACH`,
  over both levels, per cell. Down to about 8×8 cells a texel. Past the sim grid, use the settled-fog top over the tiles
  and `LandMap`.
- **Use it in the march:** walk the ray on a coarse mip to find the intervals where it's below the fog's top, then march
  only those. A cheaper first version: about 8 probes along the ray on a coarse mip to set the band top, as v2's fix
  did, then the full interval walk.
- The steps go into the intervals actually inside the fog, so fewer are wasted.

**Accept:**

- At the Riverwood ledges and on a crest between the camera and distant fog: no arc, no clipped fog on rises, from low
  camera angles too (Victor's checks).
- Draw time measured before and after at `FluidField_FogBattle` (standing, same camera).

**Outcome (2026-11-12, agreed deviation):** the first version only. The probes keep the draw at its old cost (0.87–0.90
ms; the top map adds 0.066 ms). The full interval walk drew the same picture for 0.22 ms more (1.09–1.12 ms): the walk
itself costs about 0.12 ms, and the samples it skips, in clear air, were already cheap. Victor chose the probes.

**Measured again (2026-11-24, the march review, items 2b to 2d):** that result no longer holds since 2a ties a ray's
steps to its band's length: in two interior captures (2560 x 1440, Samples 48) only 6 to 10% of the march's samples
held fog and 62 to 70% of the marched rays found none. A walk over a per-cell top map cut the march from 0.845 to
0.452 ms and from 1.667 to 0.850 ms in a RenderDoc replay (the walk itself 0.03 to 0.10 ms), with a fifth fewer samples
in the fog; at a 12-unit step span, the same number as before, 0.513 and 0.961 ms. Victor chose the per-sample test
alone (2b) for now: the walk is not built.

### 2a. Rays pay only for the fog they cross (added 2026-11-24, review B6)

**Why:** every ray took Samples steps whether it crossed 30 units of fog or 3000, and `FogAt` read the contact map,
the banks and the rain holes even where the fog had already come to nothing.

**Do:**

- `FogAt` returns as soon as the body and the wisps are both zero, before `Uncut`, `Banks` and `RainHoles`.
- Each half of a ray takes one step per `STEP_SPAN` (16 units) of its band-clipped length, at least 2 and at most
  Samples / 2. Samples stays the maximum; the growth stepping, the jitter and the temporal pass are unchanged.

**Accept:** the fog looks as before (steep and short rays included); draw time measured before and after, looking down
and across a valley.

### 2b. Samples over the cells' fog top stop at one read (added 2026-11-24, march review A)

**Why:** a RenderDoc replay of two interior captures (2560 x 1440, Samples 48, the build at b4003cca8; the march's
shader replaced by instrumented copies, least of 5 passes) showed where the march's 0.845 and 1.667 ms go: 14.1 and 33.2
million samples a frame, of which 9.8% and 6.4% hold fog. Every other sample still reads its four cells whole (13 texture
loads indoors, 16 to 20 outdoors, 4 more with 4l's cell lights) before it finds no fog there.

**Do:**

- A map of the highest fog top a sample can find, per 2 x 2 blend of cells (`CellTop`, R32F, one texel a cell, toroidal
  as DrawA): over the four cells a sample at that place blends and both their levels, the highest floor plus depth times
  `FLUFF_REACH`, from DrawA as the march reads it; outdoors plus `GROUND_FIX` (the ray's end shifts the ground that
  far). A small pass after TOP 3 (TOP 4).
- `CellFog` reads it first, inside the grid's interior: a sample over it returns no fog, before any other cell read (4l's
  cell lights too).
- Exact, not a margin: `FogAt` gives no fog over the blended floor plus the blended depth times `FLUFF_REACH`, and a
  blend never rises over its highest part.
- Proof without a cost in the game: a compile-time variant of the march (`CELL_TOP_CHECK`) that works the bound out in
  place, drops nothing and writes how many samples with fog lay over it; run in a replay, it must write 0 everywhere.

**Accept:** the same picture (the half-resolution output equal bit for bit in a replay); 0 samples with fog over the
bound; the march's time measured before and after.

**Outcome (2026-11-24, f74e274b5):** built as written; the pass runs inside the Fog Cells marker and the march reads the
map at t30. Replay of both captures with the committed march (the captured build's constant layout and noise constants
put back, since the captures predate both): `CELL_TOP_CHECK` wrote 0 everywhere (and 179,890 with the bound lowered by
30 units, so it can fail); the half-resolution output equal bit for bit, with the bound worked out in place and with it
read from a stand-in texture (the captures have no such texture: a replaced TOP 3 wrote it into the indoor-unused lower
level of DrawA); the march 0.890 to 0.662 ms and 1.766 to 1.179 ms with the stand-in. The pass itself costs about
0.005 ms (its shader run in the march's slot: 0.002 ms over an empty pass). Not proven: the pass's own write and
binding (built, compiled, not in the captures), and anything outdoors (two levels, `GROUND_FIX`): both captures are
interiors.

### 2c. Small costs out of the march and the composite (added 2026-11-24, march review B, D, E)

**Why:** three reads or sums the draw did without need, found in the same review.

**Do:**

- Indoors `CellFog` no longer reads the bed: TOP 3 gives a cell a floor (DrawA.x) only where its bed is not closed, so the
  floor alone says the cell is open.
- The composite reads its nine half-resolution fog texels first and returns where all are clear, before the depth, the
  nine distances and the weights.
- `StepGrowth` once a ray: both halves have the same length and step count.

**Accept:** the same picture bit for bit (the march's and the composite's outputs compared in a replay); times measured.

**Outcome (2026-11-24; 4d19076d7, 5bb3e6ad4, b1d3b18d9), replay of both captures:**

- No bed read: equal bit for bit; the march 0.663 to 0.656 ms and 1.178 to 1.168 ms after 2b.
- Composite: the scene target equal byte for byte; 0.129 to 0.095 ms and 0.133 to 0.094 ms.
- One step growth: the march 0.656 to 0.607 ms and 1.172 to 1.110 ms. Equal bit for bit in one frame; in the other 92 of
  921,600 texels differ by one half-float step (the far half's length differs from the near half's by a float rounding).
- **The march's time moves with the shape of the code, not only its work:** twice in this round a change of a few
  instructions inside a block that was not even running (the rain holes' early outs as branches; the wisps' fade written
  as smoothstep's upper edge) made the whole march 7% slower on the test GPU, the same every run, and an equal rewrite
  took it back. Single items' savings of a few percent are within that; the sum is what counts: the march, all items in,
  0.890 to 0.616 ms and 1.766 to 1.129 ms. Measure after every change to the march (the replay does it in a minute).

### 2d. The top map's mips overlap (added 2026-11-24, march review bug 3)

**Why:** a ray's band takes the highest of 9 probes, each one texel of the top map's mip whose texels span the probes'
spacing. Only mip 0 is dilated (a texel, 64 units): a ray crossing mip texels diagonally passes through the corner of a
texel no probe reads, up to about a third of a texel (90 units on mip 2), and fog standing higher there than in the
texels read could be cut. Not seen: the band's margins (`FLUFF_REACH`, `LEVEL_STEP`, `GROUND_FIX`) hide it.

**Do:** each mip texel is the highest of the 4 x 4 texels of the mip before it round its own four (one more on every
side), in place of its own four. A texel then holds every top within one of its own widths of any point in it, so a
probe covers the ray half a spacing to either side whatever the ray's direction.

**Accept:** no fog cut on a rise between the camera and distant fog (Victor's check, as item 2); the band's growth and
the cost measured in a replay.

**Outcome (2026-11-24, 20b3ee221):** built as written. Replay of both captures with the six mip passes replaced: no fog
was being cut in them (the 7,913 rays newly marched in one frame found none); the band grows by 5% and 10% on average,
the samples by 6%; the march 0.605 to 0.620 ms and 1.106 to 1.136 ms (the march before 2b would have paid 0.03 and 0.07);
the mip passes cost the same.

### 3. Lighting per cell (draw optimisation 1)

**Problem:** every march sample reads Volumetric Shadows' shadow map and evaluates Skylighting's probes. That's tens of
millions of evaluations per frame, and the main reason the draw went from 0.62 to 1.03 ms.

**Do:**

- **A light pass:** after `FogDepthCS`, one evaluation per cell per level at the fog's mid-height (`bed + 0.5 × depth`):
  sun visibility (`VolumetricShadows::GetVSMShadow2D`) and sky visibility (Skylighting). Stored in a small texture per
  level (RG8 or RG16F).
- **The march** reads it bilinearly, level-matched like the column, instead of evaluating per sample.
- **Unchanged:** the self-shadow (per sample, cheap) and the local lights (once a ray).
- **Interiors:** sun off; sky from the cell's ambient (item 9).

**Accept:**

- Light shafts through trees still read at the 16-unit cell size (Victor's look at the battle save at dawn or dusk).
- Draw time measured before and after.

### 3a. Per-cell light only in view (added 2026-11-24, review B4)

**Why:** TOP 3 looked up the sun's shadow and the sky probes for every cell with fog on both levels, and LightFar for
every far texel in reach, behind the camera too; the march reads none of those.

**Do:** TOP 3 tests each cell's light point, and each far texel's, against the four side planes of the draw's own camera
(b12, the same snapshot the march reads), as a sphere wide enough for every sample that reads it: three cells (the
march's 2 × 2 blend) and the fog's whole height over its floor (a far texel: two texels and the settled fog's). Outside,
no light lookup; the stored light is not read. The pass runs before every draw with that draw's camera, so a cell is lit
the frame it comes into view. The sim is never culled.

**Accept:** no dark or flashing fog at the screen's edges while turning fast, in both the main view and any other draw;
Fog Cells' time down, about in proportion to the share of the grid behind the camera.

### 4. One draw texture per cell (draw optimisation 3)

**Problem:** per sample, `Ground` reads five 8-unit ground texels with slot checks (plus `LandMap` past the tiles), and
`FogColumn` reads twelve bed and column texels with level matching.

**Do:**

- Have the solver's output pass write, per cell and level, everything the march needs, already resolved: floor height,
  depth, velocity, churn, the fog-may-form and carries shares, and the ceiling under an overhang.
- The march reads that texture (bilinear, level-matched) and the noise, plus the 8-unit ground only where it keeps edges
  sharp: near the ray's end (the existing ground fix), and as one nearest-texel level check instead of five texels.

**Accept:**

- No visible stair-stepping or seams at ledges and overhang lips compared with before (side-by-side shots at the
  Riverwood ledges).
- Draw time measured. Target: the whole fog back under 1 ms GPU at `FluidField_FogBattle`.

### 4a. Banding along the wake's walls (added 2026-11-12)

**Problem:** running through the fog leaves a trench whose walls show streaky, layered bands (Victor's shots,
2026-11-12, at `FluidField_FogBattle`). The self-shadow change of 2026-11-11 (`min(depth, top)`, the sun slant floor) did
not cure it. Cause unknown. Candidates: too few samples across a steep, thin fog wall (the steps grow away from the ray's
ends); the self-shadow; steps in the sim's depth along the trench edge, a cell (16 u) each.

**Do (after items 3 and 4, on the draw they leave):**

- **Diagnose first:** one announced hot-swap at a time in the game: self-shadow off; then twice the steps; then a debug
  colour per sim cell. Explain the cause and the fix to Victor before changing anything.
- Then fix it at its cause.

**Accept:**

- Running through fog at the battle save: the wake's walls read smooth, near and far (Victor's check).
- Draw time measured before and after.

### 4b. Pixelated wisps, fog top and edges (added 2026-11-12)

**Problem:** the wisps and the fog's top layer look pixelated in game: speckled, dotted texels instead of a soft fade.
It shows most against things standing in the fog: round the moving player, and on vegetation and shrubs (Victor's shot,
2026-11-12, at `FluidField_FogBattle`). Likely causes, unconfirmed: the half-resolution march's per-pixel jitter not
resolved (the composite's 3 × 3 blur rejects texels across a depth edge, and thin geometry is mostly edges); the
nearest-of-four depth the march takes for each half-resolution pixel; and the wisps' hard noise threshold.

**Do (after 4a, on the same draw):**

- **Diagnose first,** as 4a: announced hot-swaps one at a time (no jitter; full-resolution march; softer wisp threshold)
  to find which part makes the dots. Explain before fixing.
- Then fix it at its cause: a smoother fade at the wisps' and top's edges, a jitter the frame's TAA resolves, and an
  edge-aware upsample that keeps fog soft round thin geometry without spilling over near surfaces.

**Accept:**

- The fog top and wisps fade softly, round the moving player and through grass and shrubs, near and far (Victor's
  check, moving and still).
- No fog spilling over near surfaces' edges (the reason for the nearest-of-four depth).
- Draw time measured before and after.

### 4c. Stirred fog keeps its surroundings' shading (added 2026-11-12)

**Problem:** fog lights up a little where an actor moves through it, even in shade (Victor's shot SS 2537, 16:30
clear, at `FluidField_FogBattle`). Not the sun: two of the draw's shading terms follow the stirred fog. Lifted fog and
wisps sit high in the layer, which is lit up to about 40% brighter than its bottom (`TOP_LIGHT` against `BOTTOM_LIGHT`);
and the self-shadow counts the fog over a point, which a wake thins and lifted wisps rise above.

**Do (Victor's choice of fix, option A):** the self-shadow and the bottom-to-top light follow the undisturbed fog round
the stir (its settled depth), not the stirred depth, so a wake doesn't glow. Explain the exact change before making it.

**Accept:**

- Running through fog in shade: no glow round the actor; the fog stays as dim as the fog round it (Victor's check).
- Sunlit fog and still fog look as before (side-by-side shots).
- Draw time measured.

### 4d. Actor shadows in the fog (added 2026-11-12)

**Problem:** since item 3, the sun's shadow in the fog is per 16-unit cell, so an actor's shadow (30–50 units wide)
shows at best as a blocky smudge. Unknown: whether Volumetric Shadows' shadow map holds actors at all (test swap,
2026-11-12: the fog coloured by the per-sample sun visibility).

**Do:**

- **If the shadow map holds actors:** within about the contact radius of the camera, the march's samples read the
  shadow map themselves again (as before item 3); past it, the per-cell light.
- **If it doesn't:** explain to Victor what it would take (likely our own shadow from the actors' capsules, which the
  contact map already has) and let him decide.

**Accept:**

- The player's and nearby actors' shadows read in sunlit fog, moving with them (Victor's check at 16:30 clear).
- Draw time measured before and after.

### 4e. Fog lit and coloured by Volumetric Lighting (added 2026-11-12)

**Problem:** with CS's Volumetric Lighting on, the air shows sun shafts and takes the sun's colour, but our fog keeps
its own, mostly sky-lit look: it doesn't scatter the sun the way the air round it does (Victor, 2026-11-12, 16:30 clear).

**Do:**

- **Research first:** what Volumetric Lighting computes and exposes (its in-scattered light, its density and colour,
  and where and when it's available to our draw). Explain to Victor how the fog would take light and colour from it, and
  the cost, before building anything.
- When it's on, the fog's sun light and colour follow it; when it's off, the fog keeps its own lighting. Little extra
  cost: read what Volumetric Lighting already computed rather than lighting the fog again.
- Fold in the sun's share in the fog (`SUN_SHARE`, `SKY_SATURATION`, `SUN_MULTIPLE`) only as far as needed to match.

**Accept:**

- With Volumetric Lighting on, at 16:30 clear and at dawn: sunlit fog scatters and takes the sun's colour like the air
  round it, shafts carry into it, and shade stays dim (Victor's check).
- With it off: the fog looks as before.
- Draw time measured with it on and off.

### 4f. Rain dents where the rain decals land (added 2026-11-12)

**Problem:** the sim's rain dents are random per 16-unit cell, so they don't match Wetness Effects' splashes and ripples on
the ground (Victor's shot SS 2548). Wetness Effects doesn't spawn decals: its shader places one possible drop per
4-unit grid square from a hash of the square and the time (`GetRainDrops`, `RaindropGridSize`, `RaindropChance`,
interval, lifetime), too fine for the sim's cells.

**Do:**

- In the draw, within about 15 m of the camera while it rains: each fog sample checks the same drop hash as the decals;
  over a live splash, a small hole in the fog that fades with the splash's own lifetime. The sim's per-cell rain
  thinning stays.
- Explain the exact change before making it.

**Accept:**

- In rain, fog dents appear at the decals' splash spots, at the same moments (Victor's check).
- Draw time measured in rain, before and after.

### 4g. Wind shear in the noise (added 2026-11-24, review D5)

**Why:** air drags on the ground, so a real fog layer moves faster at its top than at its bottom; ours scrolled its
noise at one speed through the whole layer.

**Do:** `FlowNoise` scales the flow that carries the noise by the sample's height in the layer (its height over the
column's depth): half the speed at the bottom, one and a half at the top, the same on average. The phases still restart
every 2 s, so the shear never stretches the clumps into streaks. No new settings.

**Accept:** in wind and in a wake, the fog's top visibly slides over its bottom; still fog unchanged.

### 4h. Depth smoothed per cell (added 2026-11-24, review D2)

**Why:** the march reads the fog's depth bilinearly from 12-unit cells, so a wake's edge and the fog's rim show the cell
grid as steps (the pixelated trail).

**Do:** TOP 3 writes each cell's depth (DrawA.y) as a 3 × 3 binomial mean over itself and its neighbours on the same
level (array slice) that are open (not rock, not closed, with a floor) and whose floor is within LEVEL_STEP of its own,
inside the grid. Never across rock, closed cells (walls indoors) or a ledge. The sim's own depth is untouched; the indoor
and outdoor branches of `CellFog` both read the smoothed value. Cells under rocks and logs keep their fill.

**Accept:** a wake's edge and the fog's rim are smooth, no cell steps; ledges, rocks and walls stay sharp; no fog appears
on rocks or through walls.

### 4i. Terrain and cloud shadows in the fog (added 2026-11-24, review C1)

**Why:** the fog's sun visibility read only Volumetric Shadows' map (the shadow cascades), so hills' and clouds' shadows
never darkened it, though they darken the ground under it.

**Do:** `SunVisibility` (TOP 3's per-cell light and LightFar) multiplies the shadow map's visibility by
`ShadowSampling::GetWorldShadow`, as Exponential Height Fog's volumetric fog does: Terrain Shadows' height shadow and Cloud
Shadows' cube, each compiled in (`TERRAIN_SHADOWS`, `CLOUD_SHADOWS`, TOP 3 only) only when its feature is loaded, and 1
indoors. Their textures are bound at their own slots for TOP 3 (t60, left bound as Terrain Shadows binds it; t25, which
the temporal pass takes next).

**Accept:** a hill's shadow and a cloud's shadow passing over darken the fog as they do the ground; with either feature
off, the fog as before.

### 4j. Light Limit Fix's particle lights in the fog (added 2026-11-24, review C2)

**Why:** `PickFogLights` took lights from the scene's active lists only. Light Limit Fix's particle lights (fires, glowing
effects, spell particles) live in LLF's own buffer, so they never lit the fog; the "Decided against" note said they did.
Victor wants LLF fully integrated with the fog.

**Do (the minimum, now):** with LLF loaded and its particle lights on, `PickFogLights` also takes LLF's
`currentParticleLights` (under its mutex), built as LLF builds them (radius halved, colour times alpha over pi), into the
same nearest-4/8 pick. No shader change.

**Later (Victor's choice, see the 2026-11-24 answers on D3):** per-cell local lights baked in TOP 3 from all of LLF's
lights, so every light reaches the fog and the light varies along the ray: item 4l. This pick stayed for Nearest and
without LLF; 4r removed it (LLF's particle lights reach the fog through 4l's list).

**Accept:** a campfire's or a glowing spell's particle light tints the fog round it; no change without LLF.

### 4k. Perlin-Worley clumps (added 2026-11-24, review D4)

**Why:** the clumps and the detail were plain value noise (blobby, grid-aligned); Perlin-Worley with a Worley erosion
octave (Schneider 2015, Horizon Zero Dawn and Nubis) is the standard for cloud and fog shapes: rounded puffs with frayed
edges.

**Do:** `EnsureNoise` builds, once on the CPU, tiling and at the same sizes: the clump texture as Perlin-Worley
(gradient fbm from 4 cells a side, remapped by inverted Worley fbm from 4 cells), the detail texture as Worley fbm from 8
cells (the erosion octave). Each is remapped to the mean and spread of the value noise it replaces, so the draw's
thresholds (`noise × 2.2 − 0.6`, `noise × 4.0 − 2.6`, the billow round 0.5) keep their meaning. The draw is unchanged.
Banks keep their value noise.

**Accept:** rounder, puffier clumps with frayed edges, no grid; the same amount of fog and wisps. The thresholds will
likely need tuning in game.

### 4l. Light Limit Fix's lights per cell, with their shadows (added 2026-11-24, review C2/D3)

**Why:** the fog's local lights were the 4 or 8 nearest the camera (4j's pick), evaluated once a ray at the fog's
scatter-weighted middle and unshadowed: the glow slid with the view, could not vary along a ray and shone through walls.
Victor wants Light Limit Fix fully integrated.

**Do:**

- With LLF loaded and Local Lights on All (since 4r, whenever LLF is loaded): once a frame, the lights LLF uploaded this frame (`LightLimitFix::lightsData`,
  made a member for this: engine lights, particle lights, Physical Sky's lightning) whose sphere reaches the fog grid's
  rectangle and lies within half the grid's width of the player's height, nearest the player first, at most 64, into a
  list with world positions (LLF keeps them relative to its cached eye; world positions serve every draw's camera).
  Disabled lights are left out, and, as Exponential Height Fog's volumetric fog does, shadow casters whose shadow is not
  bound (its `SampleLocalLightShadow` gives them 0).
- TOP 3 (compiled with `LIGHT_LIMIT_FIX` when LLF is loaded), per cell and level with fog and in view (3a), at the
  fog's mid-height as the sun and sky: every listed light within its radius, by LLF's own attenuation and fade, shadowed
  from LLF's local shadow cache (t102, t103) or the engine's local shadow maps (`ViewAtmosphere::PrepareLocalShadows`,
  t27 and b1), as `SampleLocalLightShadow`; times one strength constant. Into `CellLight` (R11G11B10F, two slices,
  toroidal as DrawA and DrawB).
- The march reads it per sample, on the same level and with the same weights as the cell's other data, in place of the
  once-a-ray lookup; it fades out over the grid's edge band (no local light in the settled fog past the grid).
- The pick stays: without LLF, and on Nearest (cheaper). Off stays off. No new settings. (4r removed the pick and the
  setting: this path is now the only one.)
- A flat list, not world-tile bins: at most 64 lights, each one distance test a cell (about 80 thousand cells and levels
  with fog in view: 5 million tests, a few float4 loads each, all threads reading the same light), the attenuation and
  shadow only within its radius.

**Accept:** a torch or campfire lights the fog round it and not behind a wall; the glow stays put as the camera moves
and varies along a ray; lightning flashes light the fog; with Nearest or without LLF, as before. The strength constant
needs tuning in game.

### 4r. Local lights always on, no setting (added 2026-11-24, Victor)

**Why:** Victor asked whether "a fixed 16 lights nearest the player" had landed. It had not: no plan item, note or
commit names it. The fog had a Local Lights setting (Off, Nearest: the 4 nearest the camera, All: the 8 nearest the
camera, or with LLF 4l's per-cell list of up to 64 nearest the player). He wants no setting, and all of LLF's lights per
cell if that is reasonable in cost. LLF ships in Community Shaders (a core feature), so the once-a-ray pick for when it
is absent goes too (Victor). LLF can still be absent (Disable at Boot lists it; a missing light buffer): the fog then
draws without local lights.

**Reasonable in cost, from the capture (2026-11-24, frame 21909, Bleak Falls Barrow, 2560 x 1440):** its per-cell list
was full, 64 lights (radii 52 to 1433 units), and the cell pass took 0.28 ms; the outdoor capture (frame 50649) listed 1
light, 0.13 ms; before 4l the pass took 0.07 to 0.17. The list's cap bounds the distance tests a cell (64), so that
capture is the worst case of the list's length; only the attenuation and shadow within a light's radius vary further.
So with LLF the list stays at 64.

**Do:**

- The Local Lights setting goes: its member, its saved key, the combo, its tooltip and translations, the load clamp.
  The shader's `LocalLights` stays as a flag: 1 when `CellLight` holds this frame's lights.
- Local lights are always 4l's per-cell path: every LLF light that reaches the grid, at most 64 nearest the player.
- 4j's pick goes: `PickFogLights`, `FogLights` (t35), `LocalLight` and its call in the march, the constants only it used.
  The march's scatter-weighted point stays: the temporal pass reprojects by it (4p).
- No light pops at the cut: as the pick did, each listed light's strength ramps down over the last 256 units (3.7 m) as
  the first light outside the list comes as near as it (its share `(next − own) / 256`, clamped, applied to LLF's
  `fade`). Only a full list has a cut.
- The march's read of `CellLight` behind one function (`ReadsCellLight`), so a later bounce light can widen it.
- The feature's `.ini` version 0-1-3 to 0-1-4 (a full shader recompile at the next boot).

**Cost, as evaluations:** with LLF, unchanged: at most 64 distance tests a cell in view with fog. The once-a-ray loop's
4 or 8 lights a ray are gone (it was off on All with LLF already). Without LLF no local lights.

**Accept:** in a hall with many candles, walking through it, no light pops in or out; a single torch lights the fog as
before; outdoors at night, the fog lit round torches and fires; the fog unchanged in look and cost where the setting was
on All.

**Outcome (2026-11-24, e052bc514):** built; compiles (every GroundFogCS variant, the DLL), not seen in game. The main
camera's snapshot eye in `FluidFieldSim::Field` went too (only the pick used it).

### 4s. Bounce light from Screen Space GI (added 2026-11-24, Victor)

**Why:** the fog is lit by the sun, the sky and LLF's lights, never by the light the floor and walls round it throw
back: a torch-lit floor or a sunlit patch leaves the fog over it as dark as the fog over shade. Screen Space GI already
holds this frame's lit diffuse scene and its indirect light when the fog draws.

**Do:**

- **Gate:** SSGI loaded, on, its Indirect Lighting on, its strength over 0, its shaders in, no recompile pending, and the
  draw going into the target the deferred passes lit (the main view). Otherwise nothing of SSGI's is bound or read and
  the fog is as before, bit for bit.
- **Floor bounce:** TOP 3, per lit cell and level, four taps on the cell's floor (its quadrants' centres) projected with
  the draw's camera (b12) into SSGI's prefiltered radiance (`texRadiance`: the scene before the composite, linear, not
  pre-exposed, times its strength), on the mip whose texels are about a quadrant on screen (from the projected
  quadrants' area; at most mip 4 counting SSGI's half or quarter resolution, as the depth chain has 5 mips).
- **Nothing from what stands in front:** each tap is kept only as far as SSGI's depth there (`texWorkingDepth`, the
  same mip, texel for texel) matches the floor point's own view depth, within a tolerance that grows at grazing angles
  (a floor's relief reads as more depth there) and is held between one and four cells. An actor or a wall in front,
  sky behind and texels mixing either with the floor fail; the kept taps are averaged; a cell with none gets no bounce.
- **Wall bounce:** SSGI's indirect light at the same taps (`texIlY` L1 SH of luma, `texIlCoCg` chroma, full resolution,
  each pixel kept by the full-resolution depth there): its band 0 as the cosine lobe has it (the sphere's mean, what
  fog scattering in all directions takes, about half the floor-facing value under an open sky), the chroma scaled with
  it.
- **Double counting:** SSGI's strength divided back out; the floor's share of the game's ambient (an assumed albedo
  times the ambient from above) subtracted, as the fog's sky term already holds the ambient from every direction; sky
  texels fail the depth test; the march's unshadowed share of the sun (`SUN_MULTIPLE`) stays, the floor strength
  constant takes it.
- Added to `CellLight` with LLF's lights, so `CellLight` is written and read when either is in. Without Linear
  Lighting the sum goes back to scene space. No new settings; three constants (floor strength, wall strength, the
  assumed floor albedo) to tune in game.

**Cost, as counts:** per lit cell and level in view: four projections, four taps of three reads (radiance, its depth,
the full-resolution depth) and two IL reads: 20 reads, about 80 thousand lit cells and levels (4l's count): 1.6
million reads a frame in the per-cell pass. The march is unchanged.

**Accept:** a torch-lit floor in a barrow lifts the fog over it; an Interior Sun shaft's patch of floor and sunlit
ground next to shade at midday show in the fog; an actor walking between the camera and lit fog carries no light into
the fog behind it; no flashing while turning fast; with SSGI off or on AO only, the fog exactly as before. The constants
need tuning in game.

**Known limits (left as they are):**

- A cell whose floor is hidden from the camera gets no bounce, so an actor walking through fog drags a gap aligned with
  the camera behind it, and spots hidden in some frames can flicker. Next step: a per-cell memory of the last bounce
  (its own R32_UINT packed texture, toroidal as DrawA, reset where the grid scrolls in), used where no tap is kept.
- Nothing comes from off screen; water is not in SSGI's radiance.
- **Later (Victor):** SSGI's ambient occlusion for the fog, for interiors, where there is no sky visibility to shade it.
  From the investigation: it helps mainly indoors; it over-darkens fog that floats above a surface (AO is the surface's,
  not the air's); it has no mips, so one tap is noisy.

**Outcome (2026-11-24, ffd58a821):** built as written; compiles (every GroundFogCS variant, the DLL), not seen in game.
The march's, the composite's and the temporal pass's bytecode is unchanged; TOP 3 without LLF and SSGI differs only in
the compiler's scheduling. Constants in `GroundFogCS.hlsl`: `BOUNCE_FLOOR` (pi / 2), `BOUNCE_WALL` (1),
`BOUNCE_ALBEDO` (0.2), `BOUNCE_RELIEF` (8 units).

### 4s2. The floor bounce subtracts the ambient each pixel holds (added 2026-11-24, from the frame84688 check)

**Why:** replayed on frame84688 (Whiterun, overcast) the floor bounce is invisible: the assumed ambient (0.2 times the
ambient from above, luma 0.110) is larger than the floor radiance (median 0.061), so 84% of the cells with a floor tap
kept get no floor bounce. The game already stores the ambient it put into each pixel: Lighting.hlsl (and RunGrass)
write its YCoCg luma, after Skylighting's occlusion and times the pixel's albedo, to the Masks target's `.z`, and the
deferred composite rebuilds and subtracts it from the same diffuse target SSGI copies its radiance from. Masks is
written by the G-buffer draws only and is not touched again before the fog's per-cell pass.

**Do:** bind the Masks target (`Deferred::Masks`, t38) to TOP 3 with SSGI's buffers; per kept floor tap subtract the
ambient from Masks `.z` at that pixel, its colour the ambient from above scaled to that luma (no albedo read: an extra
SRV for ~7% on the mean); drop `BOUNCE_ALBEDO`. Gate and everything else as in 4s.

**Accept:** offline on frame84688's dumped textures with the shader's own taps, the share of floor-accepted cells with no
floor bounce falls from 84% to under 10%; with SSGI off or AO only, nothing bound and the fog as before; then in game.

### 4s3. Bounce tuning controls (added 2026-11-24, Victor; temporary)

**Why:** with 4s2 the bounce runs, but it adds at most about 0.21 times the lit floor's brightness at full fog opacity
(0.9 x 0.15 x pi/2), barely visible in clear weather, and Victor could not tell in game whether it ran at all.

**Do:** tuning only, not saved, beside Noise Scroll and Clump Contrast: a Bounce checkbox (on; off is the same path as
SSGI's GI off, nothing bound) and a Bounce Strength slider (0 to 8, 1 = today's look) scaling `CellBounce`'s floor and
wall light (one constant, in the constant buffer's last pad). One status line: the bounce running, or the first gate
condition that failed. Once Victor picks a strength by eye (after 4t's ambient level, which changes how visible the
bounce is), it becomes the constant and the controls go.

**Accept:** fxc on every GroundFogCS variant, DLL build, solver test; in game the status line names the bounce's state
and the slider visibly scales it.

### 4t. Unlit fog lit like the scene; no Brightness setting (added 2026-11-24, Victor)

**Why:** Victor: the Brightness sliders (outdoors and indoors) go; Density stays. Fog the sun and local lights miss went
grey and dark, and raising Brightness made it a flat pale grey that clashed with the scene. Captures 102234 (build
deb9a86fd, barrow, Density 0.096), thick fog (opacity over 0.7) per unit opacity over the ground under it: the stream,
all ambient, 0.19 at the fixed albedo (0.15); the hall, 97% local lights, 2.09. Causes: the ambient's self-shading has
no floor, so thick fog keeps 8-9% of `Albedo x sky` (real fog scatters many times); the local lights are added
unshaded (`+ Albedo * local`); `SKY_SATURATION` keeps 30% of the ambient's colour and the barrow tint (0.85, 0.9, 1.0)
cancels the rest (ambient 43 deg sat 0.61, fog 174 deg sat 0.09). Outdoors the unlit fog already sits 2.7x over the
ground (frame 84688), so a single ambient level cannot lift indoors without whitening outdoors.

**Do:**

- Both Brightness settings go: members, saved keys, sliders, tooltip and translations, load clamps, the interior
  override; feature `.ini` 0-1-4 to 0-1-5. The albedo is fixed at 0.15 x (0.9, 0.92, 0.95) x the per-place tint.
  `DistantFog` takes the same light.
- The self-shade gets a floor, `lerp(SKY_SHADE_FLOOR, 1, exp(-SELF_SHADING x above))`, `SKY_SHADE_FLOOR` 0.45. The
  CellLight term takes it and the sky term's bottom/top factor. The bounce shares it: it lives in the same CellLight
  value, and over the layer the fog under a point (the floor's light) averages as the fog over it.
- Indoors only, the ambient's self-shade takes the floor and its level is `SKY_LEVEL` 1.5 over the fixed albedo.
  Outdoors the ambient keeps today's level and shading: with them, the sunlit fog in 84688 went up 36% (unlit 2.7x to
  4.5x the ground). Victor to confirm this indoor gate.
- The ambient is scaled by the albedo's luma, not its colour (the tint no longer cancels its hue); `SKY_SATURATION` 0.6
  (1.0 gives sat 0.60 and reads as brown murk in 37425's crop; 0.3 stays grey).
- Constants from the 102234 replays: F and L solve stream = hall = 1.35 (F 0.42, L 1.56), rounded.
- Dropped: the per-frame ambient-measuring pass.

**Accept:** fxc on every GroundFogCS variant; only the march's bytecode changes. Replays (fixed albedo, after vs before):
stream 35826 / 37425 thick fog/ground 0.19 / 0.17 to 1.37 / 1.33, hue 174 to 43 deg (ambient 43); hall 38188 2.09 to
1.41, the local light's shade over its thick fog p10-p90 0.39-0.53; 84688 sunlit fog -0.3%. Numbers, crops and scripts:
`C:/dev/cs-deploy/tools/rdc/fog-light-102234` (`mk4t.py`, `run4t.sh`, `sw4t.py`, `crop4t.py`, `bc4t.py`). Then in game,
in the barrow and outdoors.

### 4u. The noise keeps its contrast through the flow fade (added 2026-11-24, Victor)

**Why:** at a Density that shows the fog's full height, the whole fog pulses about once a second (Victor timed ~1 s):
the top flattens and the wisps vanish everywhere at once, then return. `FlowNoise` cross-fades its two flow phases with
one weight for every pixel; halfway, the mean of two independent noises has half the variance (`+0.37` made the phases
independent even in still fog), and the billow and the wisps (noise over 0.65) fade together. Offline (the real noise
textures, `FogAt`'s top, clumps and wisps): wisp mass swings 225% of its mean every 1.0 s, at any flow, rise off too.
Not the sim: pools over ~160 u are overdamped.

**Do:** divide the blend by its own spread, sqrt(w² + (1-w)² + 2w(1-w)ρ), round the noise's measured mean (0.474); both
phases sample the same pattern half a flow apart, ρ = exp(-shift / 25 u), measured, so still fog does not morph. Two
constants; no settings.

**Accept:** fxc on every GroundFogCS variant; offline the locked wisp-mass swing falls from 225% to under 10%. In game at
high Density: no common pulse; clumps and wisps come and go place by place. Wisps average ~2.6x as many (the old peak):
`WISP_DENSITY` may want a trim by eye. Draw time measured on a replay.

### 4v. Indoor fog darker in corners: grid openness (added 2026-11-24, Victor)

**Why:** indoors the fog's ambient term is one value per frame: fog in corners, alcoves and corridors is as bright as in
the middle of a hall. Outdoors Skylighting's visibility varies it per point; indoors Skylighting has no probes
(`Skylighting::Prepass` needs sky mode `kFull`) and the fog binds it only outdoors. SSGI's AO is no base: in frame
84688 only 11% of cells with on-screen floor taps had one pass the depth test.

**Do:**

- In TOP 3, indoors only, per lit cell and level: the share of the upper hemisphere the cell's light point sees past
  the beds round it (16 directions, radii 48 and 96; a closed cell blocks its direction whole, an open one by its rise
  over the light point; off the grid counts as open). It multiplies the sky visibility packed in `DrawB.w`.
- The sun, local lights and the bounce are not scaled (the bounce is already local light; SSGI's indirect light holds
  its own occlusion). Outdoors nothing changes.
- Radii from one barrow's floor-to-wall distances (quartiles 36, 76, 125; interior 000371DE, v17 cache);
  `OPEN_STRENGTH` (1.0) is a placeholder Victor tunes in game, after 4t's level.
- Known limit: the ground has no ceilings indoors, so overhangs, tables and low roofs get none; walls thinner than about
  96 units may be lost to the navmesh widening.

**Accept:** fxc on every GroundFogCS variant, and the march's, composite's and temporal pass's bytecode unchanged; the
exterior captures replay bit-identical in TOP 3's outputs. In a barrow: fog by walls, pillars and alcoves visibly darker
than mid-room, no popping as the camera turns, nothing changed outdoors. Fog Cells' time measured with and without in a
lit barrow corridor, under 0.05 ms added.

### 4w. Look round from build 16d28dd55 (added 2026-11-25, Victor's in-game feedback)

One item, one commit, one check each, in this order: 4w1, 4w2, 4w3, 4w4, 4w5, 4w6, 4w7; 4w8 waits for Victor. The exact
edits are in `C:/dev/cs-deploy/tools/rdc/fog-look-4w/spec/spec.py`; `check.py` applies them to HEAD, compiles every
GroundFogCS variant per item and writes each item's expected files, and `verify.py <item>` compares the tree with them.

**Numbers' base:** replays of 16d28dd55's march on the 102234 (barrow) and 84688 (exterior) captures, term-split (the
light is linear in each term), at Victor's saved Density (SettingsUser.json: 0.051 outdoors, 0.06 indoors; the barrow's
x1.2 makes 0.072 against the captures' 0.096, and 0.051 against 84688's 0.02) and with 4w2's depths emulated in the draw.
Thick fog = opacity over 0.7 on the ground; spread = its radiance p90/p10. HEAD as Victor sees it: stream 35826 / 37425
thick fog 1.48 / 1.42x the ground, spread 1.45 / 1.57; hall 38188 1.55; exterior sunlit fog saturation 0.12, unlit 0.21.
TOP 3 is not replayed (it is captured), so 4w5 is emulated in the march (the power on the blended openness).

**Order and conflicts:** 4w2 changes the heights the light is tuned on (thinner fog shades itself less: alone it lifts
the stream 1.48 to 1.55, the hall 1.55 to 1.80, exterior thick fog 2.0 to 2.65x the ground), so it goes first, then the
top's shape (4w3, +7% in the stream). 4w5, 4w6 and 4w7 all move the indoor ambient's level, so `SKY_LEVEL` is re-solved
once, in 4w7, on the whole chain (replayed). 4w4 is outdoors only (`SKY_SATURATION`) plus a grey albedo that keeps its luma.

#### 4w1. Bounce fixed at 2.0; its tuning controls go

**Why:** Victor found Bounce Strength 2.0 best (4s3: the controls go once he picks).

**Do:** 9c330373c's code reverted (Bounce checkbox, Bounce Strength slider and tooltips, the status line, their members
and five `en.json` keys; the bounce gate back to one condition; the constant buffer's last float back to `pad`), and
`CellBounce` scaled by `BOUNCE_STRENGTH` 2.0. No saved settings change.

**Accept:** fxc on every variant (all change: the constant buffer loses `BounceScale`); DLL build; `verify.py 4w1`. In
game: no Bounce controls or status line; the bounce looks as at the slider's 2.0.

#### 4w2. Every layer two thirds as tall

**Why:** Victor: each layer about 2/3 as tall, so the whole fog sits 1/3 lower. The body, the billow, the lift, the wisps
and the fluff reach are all shares of the column's depth, so the depth alone carries it.

**Do:** the defaults: Ground Thickness 20 to 13, Pool Depth 40 to 27, outdoors and indoors; feature `.ini` 0-1-5 to
0-1-6. Victor's SettingsUser.json saves neither depth, so the new defaults reach his game. No shader change.

**Knock-ons:** the sim's flow is gravity on depth, so waves and spills run about sqrt(2/3) = 0.82 as fast; pools fill to
27 (`HollowGain` reaches the cap sooner); the distant fog (`FarDepth`) is 1/3 thinner; a ray's band and step count shrink
with the fog (`STEP_SPAN` 16, `FIRST_STEP` 4 stay); `CEILING_MARGIN` (6) and `INDOOR_BELOW` (24) are absolute, so
relatively larger. Self-shading weakens (see above).

**Accept:** fxc unchanged (`check.py`: no bytecode changes); DLL build; in game the fog's top about 1/3 lower, wakes and
pools still settle (sim behaviour: Victor's look).

#### 4w3. The top rises and falls in clumps

**Why:** Victor: the pulse is mostly gone, but the top layer needs more vertical variety, in distinct clumps, not an even
lid. Offline (the real noise textures, `FogAt`'s top solved per column over 1024 u, 4w2's depths): the top spans p10-p90
0.80-1.11 of the depth in 27 u pools (8 u) and 0.90-1.06 on 13 u flats (2 u); only 1.4% of a pool stands over 1.2x. The
noise's p10-p90 is 0.27-0.62 (mean 0.474), so `noise * 2 - 1` uses a third of the billow's range.

**Do:** the top's noise stretched over its p10-p90 round its mean, `smoothstep(TOP_NOISE.x, TOP_NOISE.y, noise)`,
`TOP_NOISE` (0.3, 0.65). Pools then span 0.55-1.43 of the depth (23.5 u; std of the top 0.12 to 0.31 of the depth), 28%
of a pool over 1.2x; flats 0.78-1.21; the top's mean unchanged (0.97 / 0.98); its highest point unchanged, so
`FLUFF_REACH`, `CellTop` and the top map hold. The clumps' size stays the noise's (correlation 0.5 at 12-16 u, was 24 u):
larger clumps need the clump octave alone for the top, with its own 4u decorrelation measured (later, if wanted).

**Accept:** fxc: the march changes; `verify.py 4w3`. Replays: stream thick fog +7% (in 4w7's level). In game: the top
stands up in clumps and dips between them, no common pulse (4u), wisps as before.

#### 4w4. Lit fog outdoors on the white side

**Why:** Victor: exterior fog a bit too blue/grey; lit, more on the white side. In 84688 (Victor's density, 4w2's
depths) sunlit fog has saturation 0.12 at hue 202: the albedo's own tint (0.9, 0.92, 0.95) colours the sun's term, and
`SKY_SATURATION` 0.6 the ambient. Washing the sun toward white makes it bluer (its warmth cancels some blue), so not that.

**Do:** the albedo grey at its luma, 0.1375 x the place's tint (the sky term already takes its luma, so no level
changes); `SKY_SATURATION` (0.6, 0.3) indoors / outdoors (outdoors 4t's old 0.3).

**Accept:** fxc: the march changes; DLL build; `verify.py 4w4`. Replay 84688: sunlit fog saturation 0.12 to 0.015 (hue
202 to 194), unlit 0.23 to 0.10, luma unchanged. In game, clear 12:30: lit fog white, shaded fog keeps a cool tint.

#### 4w5. Indoor ambient occlusion stronger

**Why:** Victor: 4v is fine, if anything stronger. Openness per lit cell against the distance to the nearest wall
(37425 / 38188): within 32 u median 0.50 / 0.49, 32-64 u 0.67, 64-96 u 0.82, 96-128 u 0.93, past 128 u 0.95-0.96. A
power keeps mid-room near 0.9 and darkens walls most; a strength over 1 would turn the walls black (1 - 2 x 0.5 = 0);
longer radii would darken mid-room too.

**Do:** `Openness` returns `pow(open, OPEN_STRENGTH)`, `OPEN_STRENGTH` 2 (1 is today's look): mid-room 0.95 to 0.90,
64-96 u 0.82 to 0.67, by the walls 0.5 to 0.25. The level comes back in 4w7.

**Accept:** fxc: TOP 3 changes (all 16); `verify.py 4w5`. In a barrow: fog by walls and in alcoves clearly darker,
mid-room as before (after 4w7). Fog Cells' time unchanged (one pow per cell).

#### 4w6. Indoor fog keeps its contrast

**Why:** Victor, in the stream: dark spots a bit darker, bright spots lighter. 4t's floor on the ambient's self-shade
(0.45) flattened it: spread 4.0 to 1.65 at the captures' Density, 1.45 / 1.57 at Victor's. At his Density and 4w2's
depths the self-shade is weak (Density x depth is 0.5x the captures'), so the floor alone barely helps (floor 0: 1.95 /
2.31); with 4w5's power, floor 0.1 gives 1.91 / 2.51 (modelled). A slower second exponential instead of the floor was no
better here.

**Do:** the indoor ambient's floor separate from the local lights': `SKY_SHADE_FLOOR` (0.45, 0.1), x the local lights
(as now), y the ambient indoors. Outdoors unchanged (no floor). The level comes back in 4w7.

**Accept:** fxc: the march changes; `verify.py 4w6`. Numbers after 4w7.

#### 4w7. The fog's floor darker, its top lighter; the indoor level re-solved

**Why:** Victor: the difference between the fog's floor part and its top part more pronounced. Measured as the fog's
radiance where it shows its top (light-weighted height over 0.55) over where it shows its floor (under 0.3), 4w2's
depths: HEAD 1.73 / 1.68 in the stream, 1.46 hall, 1.50 outdoors. 4w5 and 4w6 alone raise the stream's to 3.0.

**Do:** `BOTTOM_LIGHT` 0.78 to 0.6 (blue 0.615), `TOP_LIGHT` 1.1 to 1.2 (top over bottom 1.41 to 2.0; modelled stream
3.6, hall 1.73, outdoors 1.55). `SKY_LEVEL` 1.5 to 2.5: the replayed chain (4w2 to 4w7) holding the stream 35826 at the
1.48x Victor sees now.

**Accept:** fxc: the march changes; `verify.py 4w7`. Replays of the chain at Victor's Density: stream 35826 / 37425
thick fog 1.48 / 1.28x the ground (was 1.48 / 1.42), spread 2.42 / 3.07 (was 1.45 / 1.57), p10 0.69 / 0.59; hall 1.65
(was 1.55, local light); exterior thick fog 2.72x (was 2.0; 4w2 mostly), sunlit saturation 0.015. In game, barrow and
Riverwood at 12:30 clear: corners and deep fog darker, thin fog and tops lighter, no grey murk.

**Risk:** with the lower floor, indoor brightness follows Density x depth more: at the captures' Density (0.096) and
40 u pools the stream would sit near 0.85x the ground (estimate from the model). If Victor raises indoor Density or
Pool Depth, check the stream again.

#### 4w8. The sun at two heights per cell (on hold)

**Why:** Victor approved: TOP 3 takes one sun visibility per cell at mid-height, so wisps cannot rise out of a shadow.

**Measured first (84688, his Density, 4w2's depths):** against the sun sampled at every march sample, the shipped cell
value is off by 1.6% of the sun's light, nearly all of it across the cell (the same xy at mid-height: 0.2%); two heights
(0.25 and 1.45 of the depth) bring the 0.2% to 0.1%. Within 12.5 m the march already reads the shadow per sample (4d).
So it buys nothing visible in a midday frame; it can show with a low sun beside rocks, walls or logs past 12.5 m.

**Design (spec ready, not to do until a capture shows the gap):** `DrawB.w` (32-bit float) packs 24 bits: sun low, sun
high, sky; `LightAt(point, depth)` takes the sun at `SUN_HEIGHTS` (0.25, 1.45) of the depth; `UnpackLight(packed,
height, depth)` blends the two by the sample's height over the cell's floor (in `FogColumn` and both `CellFog` paths);
the far texels keep one sun. No new texture. Cost: one more `SunVisibility` per lit cell and level in TOP 3 (Volumetric
Shadows' map plus the terrain and cloud shadows), a few ALU per texel in the march.

**Accept (if done):** fxc every variant; Fog Cells' and the march's time measured; a low-sun capture with fog by a rock
past 12.5 m, replayed against per-sample sun as above, the error visibly lower.

### 4x. Spikes, wisps, cuts from above, volume, jitter (added 2026-11-26, Victor's feedback on 860db66ff)

Causes and options: `C:/dev/cs-deploy/tools/fog-issues/feedback-4w-analysis.md` (A1, A2, D, C1, E1 + E3, approved);
4x6 and 4x7 added by Victor the same day. One item, one commit, one check each, in order 4x1 to 4x7. The exact edits
are in `C:/dev/cs-deploy/tools/rdc/fog-look-4x/spec/spec.py`; `check.py` and `verify.py` as for 4w. No setting changes
(no `.ini` bump). The game load is batched at the end; the replays wait for new captures (those of 102234 are gone, and
they predate 4w1's constant buffer).

#### 4x1. The whole column smoothed per cell

**Why:** Victor: spiky movement of the top, spiky peaks round the actor. 4h smoothed only the depth. The velocity
(DrawA.zw), which shifts the noise by up to `MAX_FLOW` x `FLOW_PERIOD` = 500 u, and the churn (DrawB.x), which lifts the
top and raises wisps, stayed per cell, so next to a mover they jump from cell to cell: needles and pointed tents.

**Do:** TOP 3's 3 x 3 loop sums the whole `Column` texel; DrawA.zw and DrawB.x take the smoothed values. The fill
branch (cells under rocks and logs) is unchanged. No new loads.

**Accept:** fxc: only TOP 3 changes (all 16); `verify.py 4x1`. In game: no needles in the wake, lift and wisps rounded.

#### 4x2. Pushes at least 1.5 cells wide

**Why:** `LEAST_RADIUS` 0.75 cells (9 u) is under the legs' 11-12 u: the shove peaks inside the first ring of cells, and
the sim piles the fog in ridges one or two cells wide.

**Do:** `LEAST_RADIUS` 1.5 (18 u). `spread` keeps each push's total. The cut is not scaled by `spread`, but every mover
that cuts (spells, wakes, blasts, shouts) is 18 u or wider already, so cuts are unchanged.

**Accept:** `FluidFieldSolverTest` passes with the same numbers (its movers are 24 u, 1.5 of its 16 u cells, so
unchanged); with case 5's mover at 12 u (a temporary edit, not committed) the push conserves fog and piles ahead and
thins behind, before and after. In game: wider, rounder parting; Victor judges whether the wakes are still crisp enough.

#### 4x3. Wisps soft and short-lived

**Why:** Victor: wisps not soft, should fade quicker. Their onset `saturate(noise * 4 - 2.6)` has a kink on a 40% Worley
noise (crisp polygonal edges), and `1 - smoothstep` keeps nearly full density just over the top.

**Do:** `WISP_REACH` 1.0 to 0.6 (`FLUFF_REACH` follows, 2.8 to 2.4: the rays' band and the cell tops tighten, nothing
else shows); onset `w = saturate((noise - 0.62) * 3.3)`, used as `w * w`; height fade `(1 - saturate(x))^2`;
`WISP_DENSITY` 0.35 to 0.75.

**Offline** (real noise textures, still fog, 4w3's top, 27 u pools / 13 u flats): the squared onset halves the wisps'
mean density where they leave the top (0.0134 to 0.0059 / 0.0191 to 0.0092); 0.75 brings it back (solves 0.80 / 0.73),
its p99 too (0.12 to 0.11). The mass over the top is then 0.49x / 0.41x, and its mean height over the top 7.5 to
3.7 u / 4.8 to 2.7 u: half as tall, gone twice as fast. The analysis' 0.45 would leave 0.6x the density at the top.

**Accept:** fxc: the march and the passes that use `FLUFF_REACH`; `verify.py 4x3`. In game: wisps translucent at their
edges, thinning at once over the top, gone within about half the old height.

#### 4x4. The contact cut bilinear

**Why:** Victor, from above: glitchy, see-through like water. `Uncut` reads one 6 u texel with no softness across xy,
so each leg cuts a square hole, larger than the leg, that jumps texel by texel as it moves.

**Do:** the cut worked out at the four nearest texels and blended bilinearly. Gather is no option: R32_UINT has no
`SHADER_GATHER` support (`CheckFormatSupport` on this PC's GPU and on WARP; fxc compiles it, but its result is
undefined). So four Loads of ContactHigh, and only next to a contact four of ContactLow: 4 loads per fog sample within
the contact map (was 2), 8 by a contact. The texels are marked by their centres' distance, so the 0.5 contour stays on
the capsule's edge: `LEG_RADIUS` unchanged.

**Accept:** fxc: the march changes; `verify.py 4x4`. March time by replay once there are captures. In game, from above:
round, soft leg holes that move smoothly.

#### 4x5. Billows shade themselves; softer clump edges

**Why:** a layer reads as volume when its light varies inside it, at clump scale. The self-shade is the column's depth
over a point only, so billows standing over it are lit evenly, like flat fog at their height.

**Do:** the billow's top without the lift (`billowTop`); `shading` gains `BILLOW_SHADE * max(min(billowTop, top) -
max(height, depth), 0)`, `BILLOW_SHADE` 0.15: undersides darken, crowns stay lit, and the lift adds no shade (stirred
fog stays as lit, 4c). The clumps' ramp `saturate(noise * 2.2 - 0.6)` becomes a smoothstep over the same range.

**Offline** (Density 0.051): the billow's mean density is 0.06 / 0.02 of the column's (pools / flats; the top softens
over 0.8 of the depth). Sky shade weighted by density, pools: 0.06 changes nothing visible; 0.15 the body -5.5% (flats
-1.4%), billows 0.90 on average (p10 0.87); 0.25 -8.8%, billows 0.84; 0.5 (the analysis' figure) -16%, which would undo
4w's level. The clumps' smoothstep keeps the body's mass (+0.01%).

**Accept:** fxc: the march changes; `verify.py 4x5`. Replays of 35826 / 84688 term-split when there are captures: thick
fog within 6% of 4w7's (1.48x / 2.72x the ground), the top over the floor not lower than 4w7's. In game, Riverwood at
12:30 clear (Victor's "looking very good"): the same level, clumps with darker undersides.

#### 4x6. Blue-noise jitter

**Why:** speckle at the fog's opacity edges that the history does not resolve (later pass, 2026-11-25, 37425; 4b). The
march jitters with IGN per half-resolution pixel, scrolled over 16 frames.

**Do:** Screen Space GI's spatiotemporal blue noise (`fast_2uges.dds`, FAST: R8G8, 64 frames of 128 x 128 stacked
down), loaded by `ScreenSpaceGI::SetupResources` whenever SSGI is loaded, on or off, bound at t35 for the march; texel
`(pixel & 127, (FrameCount & 63) * 128 + (pixel.y & 127))`, x, as SSGI's `SpatioTemporalNoise`. `HasBlueNoise` takes the
constant buffer's last slot (was `pad`). Without SSGI (or if its noise failed to load) IGN as before. Nothing copied.

**Accept:** fxc: every variant (the constant buffer); DLL builds; `verify.py 4x6`. Not measurable offline (a capture
holds neither t35 nor the history the noise resolves into, before this build). In game: less speckle at edges round the
player and through shrubs, no visible tiling. A replay A/B once there are captures of this build.

#### 4x7. The far half skipped behind an opaque near half (measured first)

**Why:** `MarchHalf` never stops on transmittance, and the far half always runs.

**Do (only if the replay shows a gain):** `OPAQUE_TRANSMITTANCE` 0.002: the far half is marched only where the near half
lets more through; one branch outside the loops. The error is at most 0.2% of the far half's light.

**Measure:** on captures of 4w1 or later, the share of the march's rays whose near half is opaque, and the march's time
with and without (2c: its time follows the code's shape). Kept only if faster on every capture by more than the
run-to-run spread; otherwise the result is recorded here and the item dropped.

### 4y. Dither and spikes from the 26 Nov captures (added 2026-11-26)

Diagnosis and specs: `C:/dev/cs-deploy/tools/fog-issues/captures-1126-dither-spikes.md` (D1, D2, S1 approved; S1 indoor
path only until Victor has tested it). One item, one commit, one check each, in order 4y1 to 4y4. Checks are replays of the
four captures with `C:/dev/cs-deploy/tools/rdc/fog-1126/`; no setting changes.

- **4y1 (D1).** The temporal pass clamps the history to the 3 x 3 mean +- 1 sigma, inside the min/max. Expect the lag error
  down 15-25% on the moving captures, the still one no worse, temporal about +0.005 ms.
- **4y2 (D2).** Twice the steps per half where last frame's history opacity is partial (0.05 to 0.9). Expect about 1.3-1.4x
  less speckle there, at most +0.2 ms of march.
- **4y3 (S1, indoor).** The flow offset shortened where the 2 x 2 DrawA velocity changes fast, so it never folds. The
  outdoor 2 x 2 loop is unchanged. Expect the radial fan gone, about +0.005 ms.
- **4y4 (TEMP).** The 11-24 hole log back in `GroundTiles.cpp` for one session (`ee39abd16`), to be removed again.

### 4z. Haze, god rays, local light depth, movers (added 2026-11-26, Victor's requests)

Diagnosis and options in `C:/dev/cs-deploy/tools/fog-issues/`: `vl-ehf-integration.md` (a, b, d), `local-light-depth.md`
(option 1) and `mover-variety.md`, approved 2026-11-26 (`requests-1126.md`, "Decisions"). One item, one commit, one check
each, in order 4z1 to 4z7. The exact edits are in `C:/dev/cs-deploy/tools/rdc/fog-look-4z/spec/spec.py`. No setting
changes.

- **4z1 (TEMP).** Once a second, a log line with what the player and their mount push (radius, heights over the feet,
  speed) and the mount's leg bones: the horse's real radius, and whether the rider's feet push. For one riding session,
  then removed.
- **4z2 (local light, option 1).** Local lights shade the fog Beer-Lambert from the column's top, at twice the sun's
  coefficient, with a 0.1 floor and a level (1.48) that keeps 4w's lit-fog mean (replay 133354: 1.00). The bottom/top
  factor no longer applies to them. A look lever: Victor judges it in game.
- **4z3 (item 21).** Where Atmosphere and Fog composites the haze (its post-water hook), the fog draws right after it,
  before the effects, so flames and particles draw over the fog. Elsewhere it draws after the world, as before.
- **4z4 (item 18, with a = b = d).** After the haze composite, our composite lays the haze over the fog at the fog's own
  distance `d`: `T_f · scene + T_h(0..d) · L_f + (1 − T_f) · L_h(0..d)`, with `ViewMedium::SampleViewMedium` and the
  haze composite's bindings. t19 and t22 are left to EHF in the composite. Without the haze, unchanged.
- **4z5 (god rays, option d).** Volumetric Lighting's composite multiplies its rays by our fog's transmittance
  (`P · T_f`: all the rays taken as behind the fog). Inert with VL off or no fog drawn. Its look waits on an exterior
  capture.
- **4z6 (shedding).** Every push sheds like a wake: lobes that alternate sides, random in strength and length, weaken
  one side's shove, never strengthen it. Bodies from 96 u wide also get the shed vortex's sideways kick. Lab (4z): the
  horse's wake stops repeating (carry correlation 1.00 -> -0.3 to 0.1 at 1-2 s, 0.87 at 3 s); sharpness p99 and lift at
  or under today's for every kind of push; the single sharpest frame up to 9% over today's for whole-body pushes of
  36-96 u.
- **4z7 (bones only, Victor's pick).** Each creature leg's lowest bone pushes the fog in place of the round body push,
  each as wide as the body (its bound's radius) at half a body part's strength. Lab (4z, horse r 110 at 360 u/s): depth
  sharpness p99 2.42 / max 4.69 / lift 0.135 against today's 2.66 / 8.26 / 0.234, moving 92% of today's fog. Creatures
  with no leg bones, and actors past the contact radius, keep the round push. Humanoids already push by their feet,
  calves and hips.

### 5a. Ground fog placement overhaul (added 2026-11-26)

Design: `C:/dev/cs-deploy/tools/fog-issues/placement-overhaul.md`, with Victor's final answers in
`placement-requirements.md`: keep-lowest is an interior rule; an indoor navmeshed bridge keeps fog; where two navmesh
surfaces bracket a floor the lower decides; a floor with no navmesh counts up to 30 u over the navigable floor beside it,
however far that is. Plan, exact edits and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5a-plan.md`. After 4z. One
item, one commit, one check each, in order; 5a6 is the game session the later steps need.

- **5a1.** The bed clusters each cell's floors bottom-up: the lowest cluster is the base, the next the upper floor, a draw
  floor the mean of one cluster. TOP 3's fill takes only neighbours within a level of the lowest. Offline: under the
  bridge 254 cells with no level at the floor go to 28 (`bridge.py` B).
- **5a2.** The tile build's core moves to `GroundBuild.cpp` (no game headers), run offline by
  `tests/FluidField/GroundBuildTest`. Jobs carry a 32-texel margin and the cell's whole navmesh. A TEMP Debug button
  writes the jobs round the player; the TEMP hole log goes (the dumps replace it). The tiles are unchanged.
- **5a3.** The walk: each texel's surfaces sorted, a floor faces up with 24 u of headroom, the lowest two kept. Indoors the
  navmesh is evidence: a floor it lies on (48 u); else the lowest floor up to 30 u over the nearest navmesh point; else,
  under a navmesh triangle, its height grown in from the floors beside it. One path indoors and out; cache version 20.
- **5a4.** One march: each of the 2 x 2 cells answers from its floor under the sample (CellTop.y marks where a lower level
  applies), a drop votes no fog, the fog is drawn down to the geometry; the ray's end reads the ground only past the grid.
- **5a5.** Light and ceiling: Openness reads each neighbour's level under the light point; TOP 3 keeps the drawn depth
  under the level's ceiling (Bed.w).
- **5a6.** No commit: the release build, then Victor's session: job dumps at the listed places, the look checks and an
  exterior capture for the march's timing.
- **5a7.** Relief, its thresholds from the dumps: outdoors and in cells with no navmesh, a mesh top standing over both
  sides forms no fog, and from TALL with a floor under it is no floor.
- **5a8.** The TEMP dump button goes; release build.

Not in 5a: water carrying thin fog (rule 6) waits for an agreed target look.

### 5b. Visibility savings: the cells' light only where it is used (added 2026-11-26)

Victor asked for three savings to be planned: the march skipped behind thick haze (A), TOP 3's per-cell light skipped for
cells behind walls (B), and a slower sim where the fog is barely seen (C). Measured on replays of three captures (an
exterior in heavy haze, two Bleak Falls halls); measurements, ranking and exact edits:
`C:/dev/cs-deploy/tools/fog-issues/steps-5b-plan.md`. One item, one commit, one check.

#### 5b1. The cells' light in real branches

**Why:** TOP 3 wrote `PackLight(lit ? LightAt(...) * Openness(...) : 1.0)` and `lit ? CellLightAt(...) : 0.0`. HLSL's
`?:` and `&&` evaluate both sides, and fxc kept the sun, sky, openness and local light outside any branch on `lit`: they
were computed for every cell and level, in view or not, with fog or not, and then dropped. The frustum test (3a) saved
nothing.

**Do:** one function computes a cell's light under `[branch]` where it has fog and is in view, the unlit defaults
elsewhere, for the fill and the main path; the far texels' test is a `[branch]` too. No other change.

**Accept:** fxc: only TOP 3 changes (all 16). Replays: DrawA, LightFar, DrawB and CellLight equal bit for bit to the
old TOP 3's; TOP 3 0.135 to 0.104 ms outdoors, 0.294 to 0.099 and 0.292 to 0.113 ms in the two halls (measured on the
planning replays). In game: nothing to see.

**Dropped, measured (2026-11-26):**

- **A, the haze early-out:** in the hazy exterior capture the shared haze volume lets through 0.96 at 1000 u and 0.59 at
  8000 u (medians); no marched ray enters the fog where it lets through under 15%. Nothing to save inside the fog's
  reach (10240 u) unless the haze is several times thicker than in that capture.
- **The occlusion test:** with 5b1, TOP 3's light costs 0.05 to 0.065 ms over the same pass with no light at all; a
  4-load depth test on top saved 0.008 ms in the best hall and cost 0.003 ms outdoors, and indoors the shared max-depth
  pyramid would have to be built for it (0.03 ms; outdoors Grass Optimizations builds it). The march's output stays
  equal bit for bit with an exact test (so it would be safe), but it does not pay.
- **C, a slower sim where the fog is hidden:** the per-cell sim passes (Inputs, Flux, Depth) cost 0.057 to 0.085 ms in
  all; with three quarters of the grid hidden at a quarter rate the most it could save is 0.03 to 0.048 ms, before the
  visibility pass, the border fluxes and the pops it would have to handle.

### 5c. Fog grounded in the scene: its shade on the floor, graded ambient, occluded torches, pooling at walls (added 2026-11-26)

Victor approved four items to make the fog sit in the scene. Plan, measurements, exact edits and checks:
`C:/dev/cs-deploy/tools/fog-issues/steps-5c-plan.md`. After 5b. One item, one commit, one check each; order 5c1, 5c3, 5c4, then 5c2 only if Victor wants it.

- **5c1. The fog shades the floor's sun.** What stands in or under the fog takes the sun through it: the lit world's and
  the grass's direct sun is multiplied by the fog's transmittance toward the sun at that point (last frame's drawn cells,
  DrawA: the fog over the point times its density, along the sun's slant). The hook is CS's world shadow
  (`ShadowSampling::GetWorldShadow`, where Terrain and Cloud Shadows multiply in), behind a `GROUND_FOG` define for the
  Lighting and Grass shaders. Outdoors only: indoors there is no sun term to shade (the world shadow is 1 there), and a
  local light's term per pixel would cost per light. A look lever: `FOG_SUN_SHADING`.
- **5c2. Ambient graded by depth (optional, last; Victor's call).** Outdoors the march's sky term blends the ambient facing
  up (the sky's colour) toward the ambient facing down (the ground's) as the fog over a sample shades it (the sky's own
  self-shade), at a level (0.98) that keeps 4w's brightness. Indoors unchanged: the interiors' down-facing ambient is about
  0, so a constant level cannot hold both halls measured within 5%. Measured: brightness within 0.1%, per-pixel change at
  most 2.4-3.6% (p99), the march 0.11-0.13 ms slower outdoors.
- **5c3. Torches occluded by geometry.** Lights with a shadow map are already shadowed per cell (4l). For the nearest
  lights without one, a short ray over the beds from each cell's light point toward the light: a closed cell, a floor or
  rock over the ray, or a ceiling under it takes the light, softened.
- **5c4. Thicker fog at wall feet and corners.** Cold air pools there: the flow treats a cell beside a wall as lower by
  a share of Ground Thickness times how sheltered it is (walls round it within 5 cells, 1 in an inner corner, 0 on any
  top). The fog only moves (conserved); rock, water and tops never gain.

### 5d. Placement fixes from the evening captures (added 2026-11-26)

From the replays of the evening captures (`C:/dev/cs-deploy/tools/fog-issues/captures-1126-evening.md`). Victor approved
five fixes; three more the replays found wait for his go. Plan, measurements, exact edits and checks:
`C:/dev/cs-deploy/tools/fog-issues/steps-5d-plan.md`. After 5c. One item, one commit, one check each.

- **5d1. A ceiling only counts over the whole cluster.** Under a road mesh the land and the road chain into one cluster:
  the land's ceiling (the road) held the road's fog under the road, and the land 25 u under it pulled the draw floor 12 u
  down (the Riverwood road holes). In the bed, a texel's lower floor in the same cluster as its own upper one is hidden
  and counts for nothing; a ceiling counts only over its cluster's top (+ 12 u); the clamp is by the share of the floors
  capped, at their mean ceiling (Bed.w: floor(ceiling) + share / 2), so no single texel caps a cell.
- **5d2. Stairs as a ramp.** Indoors, the floors within 48 u of a navmesh layer sloping over 7.5 deg take its height (and a
  tread the next one buries gets it too): a stair is one sloped floor, not a pool on each tread. The march's draw-down
  under the floor is a stair's rise, 22 u (was 24). Cache 21.
- **5d3. Water planes are water.** Placed water's models (`water\`, activators too) and fake creeks (`fxcreekflat`) are
  read whatever their shader: their up-facing faces are ground of the water kind, and water buries what lies under it.
  Cache 22.
- **5d4. Galleries keep fog only when they connect to a fogged floor.** Indoors, the floors joined where neighbours lie
  within a level form parts; a part whose every floor stands more than 30 u over the lowest navmesh within 128 u, and that
  stays inside the build's window, is dropped (an upper floor leaves the floor under it, a single one becomes an
  obstacle). Cache 23.
- **5d5. No hard steps where the fog starts or stops.** A texel whose floors all failed (a ledge cut by the 30 u rule, a
  wall's top) is an obstacle at its height, as a rock: the draw fills it and its surfaces draw the edge. TOP 3 fills a
  cell with no floor at all beside fog with no fog (it votes no fog in the march) and fades the drawn depth over two cells
  toward it (smoothstep). Cache 24.
- **5d6. Debug: Show Drawn Fog Cells.** Over the fog, every surface coloured by the cell the draw reads there (DrawA).

Waiting for Victor's go (each its own commit, on 5d6): **5d7** stairs excluded from the ground instead of the ramp (his
pick after seeing 5d2); **5d8** fog pours over a drop as over a weir, its head its own depth and not the drop, easing off
as the level below fills (the room over the spiral shaft drained into it); **5d9** the per-light readout of why local light misses the fog (no commit; its fix is
planned from it); **5d10** a pool piled against a low edge spills over it.

### 5e. Optimization round: the same fog for less (added 2026-11-27)

From the optimization study (`C:/dev/cs-deploy/tools/fog-issues/optimization-study.md`, items 1 to 4). Plan, proofs and
checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5e-plan.md`. One item, one commit, one check each; no look change intended.

- **5e1. The march reads the sun's cascade data where it uses it.** fxc lifted the cascade matrices and the shadow map's
  size out of both march loops and held them in registers in every scene: indexed by what it cannot fold, they stay in the
  tap's branch. FogHalf equal bit for bit, the march 0.09 to 0.13 ms faster.
- **5e2. The composite a thread per 2 x 2 pixels.** The four share their 3 x 3 half-resolution texels; the haze over the
  fog once per block. A quarter of the threads; the fog's light moves by under 0.3%.
- **5e3. TOP 0 from the cells' own fog tops.** TOP 4 also writes each cell's highest fog top where it holds fog (from what
  the march reads); TOP 0 takes the max of those in place of the beds' and columns' (kept in the grid's edge band), so it
  runs after TOP 4.
- **5e4. The mover splat a cell a thread.** 64 groups a mover, one 8 x 8 sub-tile of its footprint each, no loop.

### 5f. Performance round: toward 1 ms (added 2026-11-27)

From the budget study (`C:/dev/cs-deploy/tools/fog-issues/budget-1ms-study.md`, options A to E, G, H). Plan, proofs and
checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5f-plan.md`. Each look trade is a setting, so Victor can A/B it; Full,
with the cheaper noise off, draws as before.

- **5f1. The gap test.** CellTop also holds the cells' lowest upper floor (less half a level) and their lower levels'
  highest fog top: a sample between the two is in clear air between floors, stopped at one read. Exact.
- **5f2. Sim over two frames** (setting, on). At 57 fps and over, the stir and the flow step on alternate frames, each over
  both frames' time; the beds, the movers' splat and the contact map every frame.
- **5f3. Cells over two frames** (setting, on). TOP 3 draws every other row of cells a frame; the whole grid on a cut or
  when the per-cell light switches.
- **5f4. Cheaper noise** (setting, off: a look decision). Both noise octaves in one texture, two fetches a sample.
- **5f5. March resolution** (setting: Full, Checkerboard, Quarter; Full by default). The reduced modes march half or a
  quarter of the half-resolution rays a frame with more steps each, and the temporal pass rebuilds the rest from them by
  distance before its usual clamp and blend.
- Option A (Landscape Depth gone) studied, not built: only item 20, a LOD height map, or a Distant Fog off setting removes
  it (steps-5f-plan section 4).

### 5g. Cold start: fog at once on arrival, grown from the ground (added 2026-11-27)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5g-plan.md`; source: tools/fog-issues/cold-start-study.md, items 1-7.

- **5g1. Seed new ground with the settled field.** The ground's youth (per slot and land cell) goes into the FogCB; a cell
  whose ground is new is held at least at `Settled()` for 1 s.
- **5g2. Fog grows out of new ground.** Thickness x `Grown()` (smoothstep of youth, bilinear across tile centres) in the
  draw's column, the past-grid fog and TOP 3's settled; thin fog fades in over 0.5-2 u instead of switching on at 0.5.
- **5g3. Statics nearest first**, and the cached set read from the folder listing at EnterWorldspace.
- **5g4. At most 8 build jobs waiting** (inputs copied just before they are needed).
- **5g5. Four build workers** (half the cores, at most 4), below-normal priority.
- **5g6. 16 tile uploads a frame** in the 3 s after a load (4 after).
- **5g7. Compressed cache** (lossless, 13x), stale-version folders removed, the cache kept under 256 MiB (least recently
  used first); `CACHE_VERSION` 25.
- Open (not in this round): fog forms on cold tiles before their statics are read; the land map is not cleared on load.

### 5h. Fog Quality presets (added 2026-11-27)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5h-plan.md`.

- **5h1. March Resolution "Native".** A ray every pixel with twice the steps; the temporal pass and the composite at full
  resolution (`MARCH_NATIVE`). For screenshots and comparisons: several times the march's cost.
- **5h2. Fog Quality dropdown** (Ground Fog > Quality): Low (Quarter, cheaper noise, both splits), Performance
  (Checkerboard, cheaper noise, both splits), Balanced (Full, both splits: the defaults), High (Full, nothing split: the
  look before 5f), Reference (Native, nothing split); Samples 24 in all. Not stored: the dropdown shows the preset the
  settings match, else Custom.

### 5i. Ground build: ~5x faster tiles, statics off the main thread (added 2026-11-27)

source: tools/fog-issues/ground-build-study.md (the study calls these steps 5h1-5h7; here 5i1-5i7, contents unchanged).

- **5i1 (study 5h1). Value-safe floats in GroundBuild.cpp** (`float_control(precise)`, `fp_contract(off)`): tiles no
  longer depend on codegen, so GroundBuildTest equals the game. Interior navmesh-edge texels may differ from today's tiles.
- **5i2 (5h2). Span rasterizer, flat stacks:** each row's span from the edges with the old per-texel test; one stack
  array. Same tiles, ~2.5x faster.
- **5i3 (5h3). Outdoor tiles built over the tile ±1 texel** (the margin feeds only indoor passes); cache version + 1.
- **5i4 (5h4, optional). SSE2 rows in Cover**, same operations; committed only if faster in 3 timing rounds.
- **5i5 (5h5). Jobs take shared bucket chunks:** no triangle copies on the main thread; the worker drops outdoor
  triangles that cannot reach a built texel.
- **5i6 (5h6). Statics classified and bucketed on a read thread:** the main thread copies each shape's raw data.
- **5i7 (5h7). Settled tiles from their provisional build** when the inputs hash the same (flag 16 off), no rebuild.

Not in 5i: the study's option 8 (sort tie order: a look decision) and 9 (interiors: needs real interior jobs).
Open (study section 6): no in-game numbers for the statics read and job copy (emulated); real interiors never dumped;
5i1's interior look impact for Victor to check; Tamriel content proven only by generated jobs, the stress test and the
9 Tamriel jobs round (9,-52); DevFast timings are /Od, not representative.

### 5j. Fogginess and receptivity: weather, hour, season, wind; hollows, valleys, still water (added 2026-11-27)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5j-plan.md`; source: `tools/fog-issues/next-round-investigation.md`
items A1, B, C1, C2 and Victor's decisions of 2026-11-27.

- **5j1. Wind from the live sky** (`Sky::windSpeed`, `Sky::windAngle`: blended across weather changes) with Tree Wind's
  travelling gust fronts and rare pulse (our own copy, same clock and frequencies), per cell in FogFluxCS.
- **5j2. Fogginess F** (CPU, `Fogginess.h`): the hour's (half through the night, 1 just after dawn, exactly 0 from about
  10:00 to sunset in clear weather), the weather's (its record's kind and fog max, the live wind and fog distance, rain,
  EHF's density over its own where a scene sets it; thresholds from the load order's weathers), the season's (winter,
  autumn, spring, summer) and the wind's; eased over Ease In. Indoors 1.
- **5j3. Receptivity R in Bed.y and the shares.** FogBedCS: R = the most of a hollow (tiles' tops at 64/192 u) over
  R_BASE; the live source forms toward Ground Thickness x FogShare(F, R) and evaporates over Pool Depth x its share, so fog
  leaves as F falls, receptive places last; seeding (scroll, 5g youth) and the draw's settled depth use the same shares.
- **5j4. The land's receptivity** (per land map texel, packed over its flags): valleys, hilltops (less), forest (trees per
  cell) and snow, the snow's share by the season (winter most; the beds rebuilt when the season changes); past the grid
  the fog takes the land's share (LightFar.z).
- **5j5. Still water** (C1): stillness from Unified Water's flowmap (Tamriel) for water whose type flows (the restored
  flow flag), lakes still; still water forms half Ground Thickness, the weather's fog over it where thicker, never both;
  drawn over water. Outdoors only: indoors water stays fogless until the dynamic interior kinds (Victor, 2026-11-27).
- **5j6. The wind direction check's TEMP readout removed** (after Victor's check; its sign fixed if he found it wrong).

Out of this round, with room left: C3 swamps and C4 fog meshes (more max-combined R terms: FogBedCS Receptivity, or the
land's in GroundBuild::LandReceptivity); F shelter wind (exposure in Targets bits 24-31, thinning over the per-cell
target); dynamic interior kinds (an F per room and R per mesh kind: UpdateFogginess's indoor branch, Receptivity);
PBR water's velocity (FogInputsCS, by world position over FogBedCS's stillness).

### 5k. Open stairs, spells by element, creature legs, the wind's lee, loads (added 2026-11-27)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5k-plan.md`; source: `tools/fog-issues/test-5i-analysis.md` and
Victor's decisions of 2026-11-27 at its end.

- **5k1a. Open stairs hold no fog** (GroundBuild): indoors, a stair's ramp texel with a face down within 32 u under the
  ramp and nothing within HEADROOM under the lowest such face is open; its floor drops as a gallery's (5d4), grown a texel
  along the stair. Solid stairs, flat galleries and floors are untouched. CACHE_VERSION 27.
- **5k1b. Under-floor fog only on rays going down** (GF FogAt): INDOOR_BELOW's reach for a ray that can see a tread's top.
- **5k2. Spells by element** (AirSources): from the costliest effect's resist, else MagicDamage* keywords; fire, shock,
  frost respond by SPELL_RESPONSE (cut and shove measured in SolverTest 20), explosions by the spell projectile that
  carried them; drains touch no fog; other flying spells push as arrows, as wide as their collision radius.
- **5k3. Creature legs by the skeleton's shape** (low end nodes, clustered): each leg's lowest end pushes 1/5 of the
  body's radius (at least 18 u) with its own smoothed motion; no body push; a TEMP node log once per race.
- **5k4. The wind's lee** (item F.1 + F.3): per cell the exposure (FogTargetsCS, Targets bits 24-31) from the steepest
  rise upwind; the wind's tilt times it; rebaked when the wind turns by 10 deg.
- **5k5. Loads:** empty jobs skip the build walk; settled empty interior tiles are cached; the TEMP load line counts only
  the seconds our update ran, and reused and empty builds.
- **5k6. TEMP once-a-second readout** of the ground's and movers' main-thread cost and the ground's work.
- **5k7. Composite:** a pixel no texel matches, nearer than its nearest texel's fog, takes none (grass blades on Low).
- **Open questions, the plan's defaults** (Victor said "implement it" without answering them): no outdoor open-stair
  rule; non-elemental streams have no effect; fire blasts accepted at 1.31x; the strong lee thresholds; closed-riser
  hanging stairs count as open.

### 5l. Slope stripes, streams by one width, rain and wind that thin it gradually, the lake's far fog, the sun's drying (added 2026-11-28)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5l-plan.md`; source: `tools/fog-issues/test-5k-analysis.md`,
Victor's requests of 2026-11-28 (`requests-1128.md`) and his decisions of the same day (in the plan).

- **5l1. No stripes on slopes** (FogBedCS): the draw floor is the cluster's height at the cell's centre (bilinear weights
  of its texels); a 12 u cell over 8 u texels put the plain mean 2 u off centre, alternating cell by cell.
- **5l2. Every stream one width** (AirSources): beams, cones and flames 24 u wide, no longer than their projectile's
  range; a beam's 3D spans its bolt, which made Sparks the widest stream. TEMP line once per spell.
- **5l3. Rain dents once a tick** (FogInputsCS), not on every step of it.
- **5l4. The wind thins it where it blows** (FogInputsCS, CPU fogginess): the fogginess is the calm's; the wind's share
  is taken against the forming at a rate by the gusts and the exposure.
- **5l5. The lake's far fog** (GF DistantFog): level water over its bed takes the distant fog as the landscape does.
- **5l6. Fog follows the timescale** behind a debug toggle (off by default).
- **5l7. Horse legs push 0.6 of a body part**; the TEMP weather-direction text is gone.
- **5l8. The least wind drift 15 -> 30 u/s**; TEMP once-a-second wind and fogginess line.
- **5l9. Rain thins the fogginess less** (RAIN_THIN 0.5 -> 0.25).
- **5l10. Density follows the fogginess** outdoors (0.4 of Density at 0 to all of it at 1).
- **5l11. The far fog fades in over 40% of the reach** with two drifting noise layers of its own.
- **5l12. Free rims are less dense**: full density from half of Ground Thickness, except against walls (pooled fog).
- **5l13. The sun dries the fog it shines on** (GF TOP 3 writes the sun on the ground under the grid, view-independent; the
  sim reads it): in full sun it settles at half the shade's.

### 5m. Simplification: no draw without fog, work done once, dead parts gone (added 2026-11-28)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5m-plan.md`; source: the simplification review
(`tools/fog-issues/simplification-review.md`) and Victor's decisions of 2026-11-28 in its section 7.

- **5m1. Each base form classified once** (GroundTiles): its model class and "is a fire" cached by base form, cleared on
  Clear; the reference scan, Capture and the tree count share it.
- **5m2. No vorticity confinement in the depth sim** (FogInputsCS, FogDepthCS, FogSolver): the Velocity texture and the
  confinement and hollowGain fields go (nobody set them; HOLLOW_GAIN is a shader constant).
- **5m3. Bed and Targets only when something changed** (FogSolver, FogTargetsCS): skipped when the ground, the grid and the
  wind did not change; a wind turn rebakes the targets only (TargetsAll), not the beds.
- **5m4. No draw without fog** (Tier A): once the fogginess in use (the override counts) has stayed under 3% for the
  field's drain time (SolverTest 27), nothing is drawn and t104/t107 are unbound; it draws again over 4%. The sim and the
  ground keep running. Tier B (the sim stops too) comes after a session of Tier A.
- **5m5. The four Interior sliders are gone**: interiors take the outdoor settings, GroundFogPlaces.json's kinds on top.
- **5m6. "Sim and Cells Over Two Frames"**: one setting for the two (equal in every preset).
- **5m7. The gallery pass keeps the open bit** (GroundBuild): a promoted floor takes its own open bit; CACHE_VERSION 28.
- **5m8. Triangle without lean, terrain, flat** (never read; a rock's up face is Ground): 40 bytes, no padding; FGJ3 jobs.
- **5m9. TEMP logs and dead parts**: the 4z1 mover log, the 5k3 leg dump; Plane = Surface; LandscapeCache's unread fields,
  one quadrant helper; Release reuses ClearShaderCache. The 5k6, 5l2, 5l8 and 5g8 lines stay for now.
- **5m10. The mesh change log is handed over** (TakeChanges): one reader.
- **5m11. Movers, small**: no sort of the actors, the blade's padding scales, the stir wakes for what the splat reaches.

### 5n. Streams by element, the blast's shockwave, slopes a little faster, rain holes to 30 m, the morning at 6:00, the sun's drying from 7:00, the distant fog from the grid's edge (added 2026-11-28)

Plan and checks: `C:/dev/cs-deploy/tools/fog-issues/steps-5n-plan.md`; source: Victor's 5l test (`requests-5l-test.md`),
its analysis (`test-5l-analysis.md`) and his decisions of 2026-11-28 at its end.

- **5n1. Concentration streams** (AirSources, SolverCommon STREAM_RESPONSE): r 26 (pre-5l2 Flames'), 175 u along the aim
  (not the 3D's extent: Frostbite's is a 32 u puff, Sparks' 523 u), every element shoving as fire (frost parts the fog it
  hardly clears), shock 0.74x fire's clearing; a fire stream widens 25% a second of casting, to twice.
- **5n2. Bolts** (fire-and-forget beams: Lightning Bolt, Chain Lightning): their 3D's length, r 26, shock's stream
  response, held 0.3 s fading so a beam of a frame or two still clears.
- **5n3. The blast's shockwave** (SolverCommon ShockRing): a ring of 12-32 pushers from a quarter of the radius to 1.5
  radii, pushing outward, over 0.4-1.2 s by the radius (0.6 s for a Fireball); moves the fog, destroys none.
- **5n4. Gravity 150 -> 200**: calm fog runs down a 20 degree slope at 24 u/s, not 18.
- **5n5. Rain holes to 30 m** (GroundFogCS RainHoles), fading out over the last quarter: no seam.
- **5n6. The morning fog peaks at the night's end + 1 h** (6:00 in vanilla's climate), rising from 3:00, gone by 9:30.
- **5n7. The sun dries from the night's end + 2 h to + 4 h** (7:00 to 9:00), at twice the strength (SUN_DRY 2); the TEMP
  5l8 line shows sunDay.
- **5n8. The distant fog takes over at the sim grid's edge** (DistantFog, FogColumn, TOP 0, the landscape depth's near
  skip): over land and water alike, no settled fog past the grid any more; LOD_DENSITY 0.35 and LOD_LIGHT 0.8 (clearer and
  dimmer), for Victor to tune.

### 4m. Wisps fade out within the fog's reach (added 2026-11-24, march review)

**Why:** wisps fade out from the fog's top to twice its top, which with full billow and lift is 3.6 times the depth; the
march gives no fog over `FLUFF_REACH` (2.8) times the depth, where such a wisp still has 42% of its density: a flat
ceiling over churned deep fog.

**Do:** the wisps fade out to the lower of twice the top and the depth times `FLUFF_REACH`.

**Accept:** over a wake in deep fog the wisps thin out with no flat cut; still fog unchanged but for the deepest pools'
highest wisps (at Pool Depth and the noise's top they reached 2.9 depths).

**Outcome (2026-11-24, 4e50d473b):** built. Replay of both captures (still fog): 32 and 443 of 921,600 texels change, the
transmittance by 0.007 and 0.024 at most; the march's time as before. Not seen over a wake: no capture has churn.

### 4n. Rain holes whole (added 2026-11-24, march review bug 4)

**Why:** a hole is up to 2.8 ripple radii wide (2.8 grid squares at Wetness Effects' default radius), but `RainHoles`
searched only the 3 x 3 squares round the sample: the larger holes were cut off square, a square and a half from their
drop.

**Do:** search as far as the largest hole reaches, if the cost allows; else cap the holes at what the search covers.
The cost per fog sample in rain measured in a replay with the rain forced on, before choosing.

**Accept:** round holes at every size (Victor's check in rain); the cost per sample in rain reported.

**Outcome (2026-11-24, 6b5662c67): the cap, not the search.** The search as far as the widest hole (7 x 7 squares, each
skipped where out of reach or too old) was built and measured in a replay with the rain forced on, every square dropping
(the worst case): the march 0.80 to 2.01 ms and 1.41 to 3.24 ms, against 0.62 and 1.14 ms dry; the 3 x 3 search costs
0.17 and 0.26 ms over dry. So each hole is capped at what the 3 x 3 covers round its own drop: 1 to 1.5 squares (4 to 6
units) by the drop's place in its square, where it reached 2.8 (11 units). The holes are round and **smaller than
tuned**: in that replay the rain took 37% of the fog where it took 60%. If they read too faint again, the cheap way to
wide round holes is a drop map: one small pass a frame in rain writes each square's live drops, and a second gathers
them into a hole field the march reads with one sample (not built). Dry weather: equal bit for bit, the same cost.

### 4o. The once-a-ray lights' point weighted by the fog in front (added 2026-11-24, march review bug 1)

**Why:** the pick's lights (4j, Nearest and All without Light Limit Fix; removed in 4r) are looked up once a ray at the fog's
scatter-weighted middle. The ray's far half marches back to front, so its samples were weighted by the fog behind them
and not by the near half's: in dense fog the point lay too far along the ray.

**Do:** each half sums its point by the fog in front of each sample within the half (back to front: the sum so far times
the step's transmittance, plus the step's); the far half's sum then counts by what the near half lets through.

**Accept:** a torch's glow in dense fog sits where the fog facing the camera is, not behind it; thin fog as before.

**Outcome (2026-11-24, 7f68ba2f5):** built. Replay of both captures (8 picked lights): the transmittance equal bit for
bit; the in-scattered light changed in 23% of the texels, by 0.04 and 0.07 at most, 1.6% and 3.4% brighter on average;
no change in cost.

### 4p. History: bilinear, by the fog's own distance, right under dynamic resolution (added 2026-11-24, march review)

**Why:** three faults in the temporal pass (4a/4b). It took last frame's fog at the nearest texel, so under a slow
camera the history moved in whole half-resolution texels (a likely cause of the pixelated trail). It found last frame's
place by the surface behind the fog: right for fog seen against its own ground, wrong for fog seen across a pool against
a far wall, whose history slid with the wall. And it took the history's texel from the whole target's size, wrong when
dynamic resolution renders into part of it.

**Do:**

- Last frame's fog sampled bilinearly at the reprojected place; the distance test keeps the nearest texel. The fog gets
  slightly softer: expected.
- The march writes, beside the surface's distance, the fog's own: its scatter-weighted middle along the ray (the sum 4o
  corrects), the surface's where the ray crosses no fog. The temporal pass reprojects that point; the test for another
  surface still compares the surface's distance.
- The history's place scaled by last frame's dynamic resolution ratio and kept inside the part rendered.

**Accept:** no blocky crawl in the fog under a slow camera; fog over a pool against a far wall holds while strafing; no
change at depth edges (Victor's checks, moving and still).

**Outcome (2026-11-24; 3627a52b6, fffce0dc0, 6e653e00f):**

- Dynamic resolution: the place goes through `GetPreviousDynamicResolutionAdjustedScreenPosition`. With it off (the
  captures) the pass's outputs are equal byte for byte; with it on, not tested.
- Bilinear: in a replay, one frame over a history built the old way, the step in transmittance from one fog texel to
  the next falls by a third (0.046 to 0.031, 0.027 to 0.017); the pass 0.046 to 0.048 ms.
- The fog's distance: only the march's output grew, R32F to R32G32F (the history needs the surface's distance alone, so
  its two copies stay R32F: 3.7 MB more at 2560 x 1440). Half floats were not enough: the distant fog's reach is the
  drawn landscape's extent and can pass their 65504. The captures have no second channel, so the reprojection ran in a
  replay only as a stand-in (the fog's distance through the one channel, the surface's worked out again): no fog texel
  changed by more than 0.001 in the still frame, 0.4% by over 0.05 in the moving one. Not seen in game.
- **One history for all views (left as it is):** when the fog is drawn for a second view in a frame (`PickFogLights`
  notes it happens; not in the captures), both views share the half-resolution targets and the history, so each
  reprojects the other's, and a second view of another size re-creates them every draw. A fix needs a set per view (the
  half-resolution targets, both histories, `historyIndex`, `historyValid`, `lastEye`) keyed by the render target the
  draw goes to and its size. Not small, and which target the second view uses is not known here: not built.

### 4q. Clean-ups from the march review (added 2026-11-24)

- The ray end's global (`rayEnd`) no longer shares its name with `FogOverRay`'s local.
- The comments stranded on one declaration are back on their own.
- `HollowGain` and `FarPoolDepth` leave the draw's constants (no entry read them), and with them the `MakeLayer()` call
  that filled one.

### 5. Ambient drift from a texture (sim optimisation 6)

**Problem:** `FogInputsCS`' `AmbientDrift` evaluates about 64 hash-noise lookups per cell per level per frame.

**Do:** compute the drift (curl of the two eddy scales) into a small texture (for example 128² over the grid) every few
frames, or derive it from the existing noise textures. Inputs reads it bilinearly.

**Accept:** the same drifting look (Victor's check), and the Inputs pass time measured before and after.

### 6. Skip lower levels where there are none (sim optimisation 7)

**Problem:** the lower level (D195) is dispatched over the whole grid, though most columns have no second level.

**Do:**

- **Quick part:** early-out at the very top of each pass for closed lower beds. `FogDepthCS` currently computes inflow
  before discarding.
- **Full part:** the bed pass marks 8×8 groups that contain any lower bed and builds an indirect dispatch list for
  level 1 in the Inputs, Flux and Depth passes.

**Accept:** `SolverTest` still passes (all 12 cases), and the per-pass times are measured before and after.

**Outcome (2026-11-12):** the quick part only (the depth pass exits at once for closed beds; Inputs and Flux already did):
Fog Depth 0.087 to 0.055 ms at Riverwood. The indirect level-1 dispatch is not done: deviation, revisit in the performance
pass if the numbers ask for it.

### 6a. The bed only where the ground changed; flow targets baked (added 2026-11-24, review B1)

**Why:** FogBedCS rebuilt every cell's two beds from the ground tiles every step, and FogFluxCS and FogDepthCS called
`Target` for every face every step (about 36 bed reads a cell and level), though all of it is static until the ground
changes.

**Do:**

- GroundTiles stamps each upload into its slot's spare field (`SlotTile::pad`, a serial that only grows) and counts its
  land map's uploads. The solver compares the slots with last step's: FogCB's `SlotTiles.w` is 1 for a slot that changed
  since (an upload, a reassignment), and `BedAll` is set after a reset or when the cell size, the tile window, the land
  map, its centre cell or its presence changed.
- FogBedCS recomputes a cell only when it is new to the grid (outside last step's window), a ground tile under it is
  flagged, or `BedAll`. The bed and DrawFloor textures are toroidal by world cell, so the others keep their values.
- A new pass after it, FogTargetsCS, bakes the eight face targets (two levels by four directions, each none, 0 or 1, two
  bits apiece) into a 16-bit texture, for changed cells, their neighbours (a target depends on both) and the grid's edge
  cells (their neighbour went out of the grid). Not into the bed's fourth channel: a pass cannot read the beds round a
  cell from the texture it writes (no typed float4 UAV loads in cs_5_0). FogFluxCS and FogDepthCS read the baked targets.
- A tile uploaded this frame gives its new bed and targets the same step.

**Accept:** bit-identical sim (the same depths in every `SolverTest` case); a new case: after a scroll and after a tile
change, the incremental beds, DrawFloor and targets equal a full recompute. Fog Bed's time near zero standing still.

### 7. Cache bones per actor (CPU optimisation 8)

**Problem:** `AirSources` looks bones up by name (`GetObjectByName`) every frame for every nearby actor. The creature-leg
cache was removed over a dangling-pointer worry.

**Do:**

- Per actor, keep the 3D root and the found bones as `NiPointer`s. That keeps them alive, so nothing dangles.
- Invalidate when `Get3D()` returns a different root, or the actor unloads.
- Look up by name only on a miss.

**Accept:** movers unchanged in game, and `AirSources::Update` time measured in the battle scene before and after.

### 8. Measure and trim the landscape depth pass (CPU optimisation 9)

The second landscape draw is ours alone: `LandscapeDepth`, used only by the distant fog, and only while the fog is on.

**Do:**

1. **Measure:** GPU timestamps around our extra draws, and CPU time in the hook, at the battle save and in an open
   valley view.
2. **Trim:**
    - draw only distant LOD landscape passes (the LOD-landscape technique), since near landscape is covered by the tiles
      and `LandMap`;
    - skip the pass entirely when Distant Fog Reach is 0, or in interiors.
3. **Check** with Terrain Blending on and off, since our hook chains after its.

**Accept:** the distant fog unchanged (far shore lit, no fog on water, trees or cliffs), and the measured cost before and
after reported.

**Outcome (2026-11-12):** timed for the first time (a profiler pass round each extra draw): about 0.5 ms GPU at Riverwood,
after skipping landscape passes wholly within 80% of the near fog's reach, and the pass is off indoors. Not yet checked with
Terrain Blending on and off. The fog draw read about 0.23 ms higher in the same session, unexplained (per-draw timer, the
trim, or session noise): settle in the performance pass with a same-session A/B.

### 9. Interiors and dungeons (review missing 3)

**Goal:** fog in the dungeon kinds `fog-v2.md` section 4 lists: caves, Nordic ruins and barrows, Dwemer ruins, ice caves
and mines.

**Do:**

- **Ground:**
    - interiors have no landscape, so mesh tiles alone, read from the interior cell's statics with the same
      classification;
    - key the tile cache by the interior cell's form ID instead of the worldspace;
    - no `LandMap` and no distant fog in interiors.
- **Where it forms:**
    - only in dungeons, decided by the location's keywords plus a curated list (verify the keywords in game, for example
      `LocTypeDraugrCrypt`, `LocTypeDwarvenAutomatons`, `LocTypeMine`, `LocTypeAnimalDen`, `LocTypeDungeon`);
    - per-kind amounts (thicker in barrows and caves, thin in Dwemer ruins) as data, not code.
- **Lighting:** no sun or sky in interiors. Local lights carry it (torches, braziers), plus the cell's ambient light.
  (Since 2026-11-24, item 9h: the sun where Interior Sun lets it in.)
- **Look:** a per-kind tint and density, with the dungeon list in JSON next to the weather rules from item 11.
- **Deviation (Victor, 2026-11-19): indoors, one plane of fog on the navmesh.** Mesh-only ground took boulder, pillar and
  altar tops for floor, missed floors under balconies (no underside found) and turned step edges into rock. Where the cell
  has a navmesh, each column's ground is its **lowest** navmesh floor (widened up to 48 units into the gaps the navmesh
  leaves at walls and props, snapped to a mesh floor within reach); one level, no lower level indoors. Upper galleries and
  walkways get no fog; stairs can't take it from floors. Cells without a navmesh keep the mesh tiles.

**Accept:**

- Fog in one barrow (Bleak Falls Barrow), one cave and one mine, lying on floors and pooling in low rooms.
- None in houses or shops.
- Tiles cached and instant on re-entry.
- Cost measured in a lit barrow corridor.

### 9a. Carried detail: the clumps ride the stir (added 2026-11-23, from the literature round)

**Why:** the Godot "Ocarina of Time-style" fog video and Stam / Selle et al.: detail carried along the flow (semi-Lagrangian
with a MacCormack correction) winds into streaks and spirals, with no grid showing. Ours only moves depth between
cells; the clumps scroll in place.

**Do:**

- An offset field (2 per sim cell, 8 units at Fog Detail Medium, 256 a side round the player, toroidal) holding, per
  point, how far the fog there has been carried: the draw samples its noise at position + offset.
- Each step, advected by the stir velocity (9b) with MacCormack: forward and back traces, half the error added back,
  clamped to the corners of the backtraced cell (Selle et al.'s limiter). It eases back to zero over a few seconds, and is
  capped in length.
- No new settings.

**Accept:** a swing or a run leaves the clumps visibly wound into curls that settle within seconds; still fog looks as it
did; no grid in the trail's clumps; cost measured.

### 9b. Stir: a small incompressible swirl field (added 2026-11-23)

**Why:** a push that can't pile up turns into swirls (Stam 1999, Harris GPU Gems 38); vorticity confinement keeps them
(Fedkiw et al. 2001). The depth sim stays compressible on purpose (fog pools and thins); this field only stirs.

**Do:** 128² velocity cells (the sim's cell size) round the player, level 0. Per step: self-advect (semi-Lagrangian),
take the movers' pushes from the force texture, confinement, damping; divergence and 20 Jacobi pressure iterations
(warm-started), then subtract the gradient. Rock and closed cells are solid. It drives 9a only.

**Accept:** a sword swing leaves a turning curl; walking leaves a pair of eddies behind; cost measured (estimate 0.1 ms).

### 9c. Ambient drift kept off walls (added 2026-11-23)

**Why:** Bridson et al. 2007: take the curl of a potential ramped to zero near solids, and the flow runs along walls
instead of into them; a modulation field varies its strength by area.

**Do:** FogDriftCS writes the potential (two noise scales, centred), times a ramp by the distance to the nearest rock or
closed cell (96 units), times a slow large-scale strength noise (0.4 to 1.3); FogInputsCS takes its curl.

**Accept:** the drift no longer pushes fog into walls and rocks; its strength varies from area to area; same speed in the
open as before.

### 9d. The stir sleeps (added 2026-11-24, review B2)

**Why:** the stir (9b) and the carry (9a) ran 23 dispatches a frame even with nothing moving near the player.

**Do:** the solver keeps the seconds since a pusher last reached the stir's window (its segment, widened by FogSplatCS's
2.5 radii). Past 20 s (the swirl has decayed by e^-12, the carry to under a quarter of a unit) it zeroes the swirl,
pressure and carry textures once and skips Swirl, Pressure, Project and Carry; the next pusher in the window wakes it the
same step. The draw keeps reading the (zeroed) carry texture. No new settings.

**Accept:** `SolverTest` case 8 (a swing carries, settles, the stir sleeps and a swing wakes it); in game, no pop when it
falls asleep; the four passes gone from the profiler while nothing moves nearby.

### 9e. The drift updated every few steps (added 2026-11-24, review B3)

**Why:** FogDriftCS rebuilt its 128² stream function every step, with up to 81 wall lookups a texel for 9c's ramp,
though its eddies change over 15 to 120 s. What keeps fog out of walls is not the ramp: closed beds take and keep no fog
(FogInputsCS), `Target` never flows into a closed level and FogFluxCS lets nothing into rock from ground no higher than
its top, whatever pushes it (drift included). The ramp only steers the drift along walls.

**Do:** the drift pass runs every 4th step, and at once when its window scrolls (new texels would hold the far side's
drift) or after a reset. FogInputsCS reads the last one in between.

**Accept:** the same drift in game; fog never enters rock or walls (unchanged rules, `SolverTest` cases 3, 4 and 6); Fog
Drift's time down to about a quarter, standing still.

### 9f. Contact Radius fixed at 18 m (added 2026-11-24, review A5)

**Why:** the setting was clamped to 15–20 m, a range nobody needs to tune; Victor: 18 m at all times.

**Do:** `CONTACT_RADIUS` (18 m) in place of the setting; the slider, its saved value and its translation keys go. No
`.ini` version bump without Victor's go (the settings structure changed: an old saved `ContactRadius` is ignored).

**Accept:** builds; legs cut the fog within 18 m as before; the Quality section no longer shows the slider.

### 9g. Water and falls leftovers removed (added 2026-11-24, review A4)

**Why:** this branch is fog only (Victor: the water and falls code can go); some of their helpers were still built and
run every frame.

**Do:** delete `HiddenObjects` (no users) and `GpuSpans` (it timed the engine's water and the falls; the profiler
already times every fog pass), `Field`'s unused grid constants, `StepParams`' `velocityDecay` and `jacobiIterations`,
`WaterSurfaces`' unused `SampleHeight` overloads, water source tags, plane heights, flow scales and sloped counts, and the
comments that still spoke of falls, shallow water and the depth map. Kept: `WaterSurfaces` (the ground's WATER flag)
and `LandscapeCache` (the ground where no tile is built).

**Accept:** builds; `SolverTest` passes; no change in game.

### 9h. Interior Sun lights the indoor fog (added 2026-11-24, review C3)

**Why:** indoors the fog's sun was zeroed and its shadows off, so in a cell where Interior Sun lets sunlight in (roof
holes, broken ceilings) the fog stayed dark while the floor under it was sunlit. Victor had planned this.

**Do:** the sun's colour is kept wherever `SharedData::HasDirectionalShadows` (outdoors, or indoors with Interior Sun
active: the game renders the sun's shadow cascades there and Volumetric Shadows copies them); the shadow map and the
cascades (4d) are bound indoors under the same condition (`InteriorSun::IsActiveInteriorSun`). Sky visibility and
Volumetric Lighting stay off indoors. As on the surfaces indoors, past the shadow distance the sun is unshadowed.

**Accept:** in an Interior Sun cell, a shaft through a roof hole lights the fog under it and the rest stays dark; in other
interiors, the fog as before.

### 9i. Movers: real speeds, a cap by proximity, cached corpses, hooks that listen only in fog (added 2026-11-24)

**Why (review of `AirSources::Update`, Victor's decisions 2026-11-24):**

- Speeds were distances over the sim's capped step, so under 30 fps every push was too strong.
- Cuts (fires, spells, blasts, shouts) cleared a share of the fog per step: more often at a higher frame rate.
- One cap of 256 was filled by actors first; fires, projectiles, blasts and shouts were dropped in a busy scene.
- Every nearby corpse's whole scene graph was walked each frame, with string work per node.
- Explosions and shouts were recorded even with no fog stepping, and replayed in one frame when it stepped again.

**Do:**

- Speeds from the frame's real time. The sim's step stays capped at 1/30 s (under 30 fps the fog runs slow; accepted).
- A cut is the share cleared in a step at 45 steps a second (`CUT_RATE`, FogInputsCS), whatever the frame rate.
- Everything is gathered, then the nearest to the player are kept, whatever they are. The cap is a setting, **Movers**:
  64, 128 or 256. The settings UI shows how many were found and kept, and the main-thread time (to measure the cap).
- A dead body's bones are found once per body (fingers left out, 48 at most) and read each step, so a body that is
  dragged or hit is followed with no wake logic. A dead humanoid's legs are no longer cut twice.
- The hooks record only while the fog steps (a one-second window each step renews); after a gap the lists start empty.
  Both lists are capped at 64.

**Accept:**

- At 30 and at 60 fps a run through fog parts it alike, and a fire's clearing is the same size.
- A battle with many actors and corpses: fires near the player still clear the fog; the UI's counts show the cap at work.
- Leaving a house with no fog after casting spells and shouting there: nothing bursts in the fog outside.
- Cost at 64, 128 and 256 read from the UI (main thread) and the profiler's Fog Splat and Fog Contact (GPU).

### 9j. Tuning sliders and a draw status (added 2026-11-24)

**Why:** Victor saw little clumping with the Perlin-Worley noise ("mostly a consistent layer"), and the noise scroll
(six times the fog's speed) likely drowns the stir's curls (review A1). With Linear Lighting off the fog did not render,
with nothing in the log.

**Do:**

- Two sliders in the settings, not saved: **Noise Scroll** (0 to 8, now 1, was fixed at 6) and **Clump Contrast**
  (stretches the noise round its middle, 1 = as before), to tune in game.
- A status line: whether the fog was drawn, why not when it was not, how many times a frame, into which render target.

**Accept:** Victor's values for both sliders become the constants; the status line names the reason in Vanilla mode.

### 9k. Cell size fixed at 12 units (added 2026-11-24)

**Why:** the Simulation Detail slider chose 12, 16 or 24 units a cell on the same 512² grid. Victor tuned every look at
12; the default was 16, a look nobody had checked; at 24 feet are drawn 1.5 times too wide, a wake is one cell across,
slopes over about 45 degrees count as ledges and the drift's small eddies alias. The sim costs the same at each.

**Do:** the slider and its setting go; `CELL_SIZE` is 12. The simulated fog reaches about 43 m (full strength to about
40 m), as it always has for Victor; past it the settled fog, then the distant layer.

**Accept:** nothing changes at the old setting 0; old saved settings load (the stale key is ignored).

**Reach, for later (Victor, 2026-11-24):** more reach comes from nested grids, not from a larger one: coarser grids
round the fine one, each handing over to the next instead of to the settled fog. Candidates: a second 512² grid at 24 or
48 units; or three 256² grids as LOD 0, 1 and 2 (12, 24 and 48 units: ±22, ±44 and ±88 m, a quarter fewer cells than
today's one grid), the fine grid possibly shrunk to 256² for cost. Bounds: the game keeps full-detail ground for 5 × 5
cells, so only 8192 units (117 m) are guaranteed every way round the player, which is also the ground tiles' window;
a 512² grid at 48 units (±176 m) would outrun it, a 256² grid at 64 units (or 512² at 32) meets it exactly. Only the
finest level needs the stir and the contact cuts. A single 1024² grid at 12 units was weighed and dropped (about four
times the grid's passes and memory, with cells finer than the screen resolves far out).

### 9l. Settings menu: what is in force, debug apart (added 2026-11-25, Victor)

**Why:** the Quality header mixes real settings (reach, samples, movers) with tuning sliders, debug views, a reset
button and four dev status lines; Show Ground Map is saved, so a debug view survives a restart. CS has a standard Debug
section (`Util::DebugSection`, enforced by `check-debug-sections.py`) the menu does not use. Every saved setting except
`DebugView` is effective (menu review 2026-11-25), so this is a regroup, not a cut. Stays in the Fluid Field group
(Victor: no Atmosphere group exists).

**Do:**

- Sections: Enabled (with the shader error line); **Outdoors** (Density, Ground Thickness, Pool Depth, Ease In);
  **Interiors** (as now; tooltips reuse the outdoor ones); **Actors** (Stirring, Movers); **Quality**, always visible
  (Distant Fog Reach with its "reaches N m" line under it, Samples).
- **Debug** (`HasDebugSection`/`DrawDebugSection`): the ground, draw and movers status lines (the draw line stays
  there only); Show Ground Map; Show Navmesh; Reset Field (`Util::Button`); "Tuning (not saved)": Noise Scroll and Clump
  Contrast until Victor picks their values (9j).
- Show Ground Map unsaved: `DebugView` leaves the settings (an old key is ignored, dropped at the next save). `.ini` bump.
- Bounce controls and status: gone with 4w item G, which lands first. No shader or constant-buffer change.

**Accept:** DLL build; `extract-i18n --check`, `check-debug-sections.py`, `check-hardcoded-ui-strings.py --check` pass.
In game: the sections above, Debug collapsed with every status line and debug control in it, every control still moves
the fog as before, a restart with Show Ground Map on comes back in the normal view.

### 9m. Procedural Aurora lights the fog (added 2026-11-25, Victor; after the 4w look batch)

**Why:** on aurora nights the fog takes only the weather's ambient (`AmbientSH`, DALC only, State.cpp:1663-1678), so it
stays grey under green curtains. The aurora's per-frame data (colour, brightness, storm, visibility) is already in
FeatureData b6, which the fog binds. Real aurora light is faint (~0.001-0.03 lux vs ~0.2 for a full moon): a visible tint
is an art choice.

**Do:** in `FogOverRay`, add `AuroraLight()` to `skyLight`: the middle colour (working space) x Brightness x
lerp(0.75, 1, storm) x visibility (`Atmosphere.x`) x `AURORA_LIGHT`, times the albedo's luma, outside the saturation wash.
It rides the sky's shading and reaches `DistantFog`; 0 indoors, by day, feature off. No C++. Sketch:
`C:/Users/victa/AppData/Local/Temp/claude/c237366b8a8ea80b/3ac60598-f9e6-46dd-89e8-1509f88b8249/scratchpad/aurora/patched.hlsl`.
`AURORA_LIGHT` from a capture at `fw 10e1f2` (community ID, unverified), 23:00, open ground: aurora/ambient luma ~0.2 quiet,
~0.8 storm. Later, only if wanted: a one-group aurora sky-SH pass for animation and direction.

**Accept:** fxc on every variant, only the march changes; fog under aurora takes its hue without whitening; day,
interior, feature-off and `fw 81a` nights match the build before; draw time within noise.

### 10. Physics clutter as movers (review missing 4)

**Goal:** objects knocked or thrown (clutter, baskets, bodies in ragdoll already done) push and cut the fog.

**Do:**

- Every few frames, collect references with dynamic Havok bodies inside the sim grid, moving faster than a threshold,
  capped by distance × speed in the existing ranked mover list.
- Each becomes a pusher, and a contact capsule within Contact Radius, from its bounds and linear velocity.
- Prefer events where possible (hits, grab and release) to start tracking, rather than a full reference scan every
  frame.

**Accept:**

- Throwing or knocking clutter through the fog parts it.
- At rest it doesn't cut (like the stuck-arrow rule).
- The CPU cost of the scan is measured in the battle scene.

### 11. Placement and timing (review missing 1; fog-v2 section 4, carried into fog-v3)

**Goal:** fog that belongs to the place, the weather and the hour, not one amount everywhere.

**Do:**

- **Fogginess (0–1) per frame, scaling Ground Thickness and Pool Depth:**
    - weather: its own fog distances first (works with any weather mod), then rules by weather name, then per-weather
      overrides in JSON;
    - time of day: thickest just after dawn (about 06:30), present at night. Away from foggy weather, it's mostly gone
      from dry ground by midday. **In a foggy weather the time of day only thins it a little and never clears it** (no
      morning burn-off; Victor, 2026-11-12). The weather sets the floor; the hour only trims above it;
    - wind and season thin it;
    - **still water at dawn:** a thinner layer over still water (about half Ground Thickness), peaking at dawn and fading
      through the morning, on top of whatever the weather gives.
- **Rain:** keep today's rain dents as they are. No further rain work (Victor, 2026-11-12).
- **Sources, combined by max (never summed), on the bed's fog-may-form share:**
    - **still and slow water:** let fog form and be drawn over lakes and ponds, using `WaterSurfaces`' flow scale (flowmap
      types are rivers). Fast rivers keep evaporating, so rapids stay clear;
    - **cold hollows:** the existing hollowness term, weighted by night and calm;
    - **dense forest:** tree references per tile, counted where `GroundMeshes` already classifies trees;
    - **swamps:** a curated region and worldspace list in JSON (Hjaalmarch, Solstheim's marshes), plus auto-detection
      (shallow water mixed with marsh and mud land textures);
    - **dungeons:** from item 9.
- **Never abrupt:**
    - targets ease over Ease In;
    - a weather change blends over its transition, with fog forming on slopes and draining so low spots fill first;
    - **valleys first, made explicit:** while fog is arriving (a weather change into fog, or dusk), weight the sources by
      hollowness, so valley floors and hollows visibly fill before slopes and open flats catch up;
    - fast travel, loading and teleports seed the settled field, as now.

**Accept:**

- Over one in-game day at Riverwood in clear weather (timescale raised for the test): dawn fog in hollows and a thin
  layer over the river's still stretches, gone from the flats by noon, back at dusk.
- The same day in a foggy weather: only slightly thinner at noon, never cleared.
- A foggy weather fills low spots first.
- Lake Ilinalta gets fog over the water, the river rapids don't.

---

## Improvements (after items 1–11)

Victor's picks from the review's "ways to make it more interesting", 2026-11-12. Same rules as above: explain before
changing, warn before deviating, measure every item, commit each on its own. Items 16 and 17 need fog over still water,
which item 11 brings, so they come last.

### 12. Landing from a jump stamps a ring

**Goal:** an actor landing in the fog throws it outward in a ring, which then flows back. Victor: "THANK YOU, that has
been driving me crazy".

**Do:**

- **Detect landings** for the player and NPCs in the grid: falling to grounded, from the character controller's airborne
  state (verify the CommonLib call), with vertical speed going from falling to about zero as the fallback. Record impact
  speed and position.
- **The stamp:** a short radial push outward (a few frames), scaled by impact speed and actor scale. Fog piles in a ring
  and the centre clears for a moment, then the flow fills it back in. A churn kick at the ring lifts it into wisps.
- **Close range:** the landing feet also cut through the contact map, as they do now.

**Accept:**

- Jumping into fog leaves a visible ring that refills over a second or two.
- A taller fall gives a bigger ring.
- NPCs landing (jumping down ledges) do it too.

### 13. Running kicks wisps up sideways and behind only

**Goal:** a running actor kicks the fog up beside and behind them, never ahead.

**Do:**

- **Today:** churn (which drives the draw's lift and wisps) is just the flow's speed.
- **Add a kick:** a decaying per-cell kick, splatted for actors above a running speed only where
  `dot(outward, heading) < 0.3`, so beside and behind them. It fades over about 1 s.
- **Storage:** a fourth Force channel, or a small per-level kick texture. The column's churn becomes
  `max(flow speed, kick)`.
- **The bow wave ahead** stays a push only, not a lift.

**Accept:** running through fog leaves lifted wisps trailing behind and to the sides, nothing kicked up ahead, and
walking doesn't kick.

### 14. Frost spells only push

**Today:** fire, frost and shock projectiles thin the fog a little under their path ("heat").
**Change:** frost only pushes the fog out of the way, with no thinning. Fire and shock stay as they are.
**Accept:** an Ice Spike or Frostbite through fog parts it but leaves its amount unchanged once it flows back.

### 15. Dragon wings on take-off and landing

**Goal:** a dragon taking off or landing blasts the fog outward with its downdraft.

**Do:**

- **Detect:** dragons by race or keyword (`ActorTypeDragon`), and their take-off and landing from their flight state
  (verify the CommonLib accessor), or from vertical speed near the ground.
- **The downdraft:**
    - a wide radial push centred under the body (several hundred units), lasting about 1–2 s;
    - a cut under the body;
    - a churn kick at the rim, so the fog billows up there.
    - Optionally, weaker pulses while hovering low.
- Goes through the ranked mover list like every other mover.

**Accept:** at a dragon fight (a dragon spawned near Whiterun or Riverwood, with `tgm`), take-off and landing visibly
blow a clearing that refills. Cost measured during the fight.

### 16. Swimming churns both the fog and the water

**Needs:** fog over still water (item 11), and **Shallow Water switched back on** in staging for this test (Victor's OK
first, since it's off for crash isolation).

**Do:**

- **Swimmers and waders** push and churn the fog over the water they're in. The movers already exist; make sure they
  act on water cells' fog.
- **Water drives the fog:**
    - when Shallow Water is active, the fog's Inputs pass reads its flow texture, sampled by world position, since its grid
      differs from the fog's;
    - fog over water is dragged by the water's velocity (a share of it), and churned where the water is turbulent (shear),
      so a swimmer's wake stirs both.
- **Optional:** without Shallow Water, the fog works as before, so the binding is optional.

**Accept:**

- Swimming across a still pool at dawn churns the mist above and leaves a wake in both.
- With Shallow Water off, nothing breaks.

### 17. Fire on water makes steam

**Goal:** fire meeting water throws up rising steam.

**Do:**

- **Detect:**
    - fire projectiles, explosions and beams (fire damage, for example by `MagicDamageFire` or the effect's resist value)
      hitting or passing low over water, checked against `WaterSurfaces`' height at the point;
    - burning objects standing in water.
- **The steam:**
    - a short-lived fog source on those water cells (a new add-fog splat channel);
    - strong churn and lift, so it rises in wisps;
    - a slightly brighter, whiter look;
    - it evaporates quickly unless the weather is foggy.
- Flames held over water make a continuous plume.

**Accept:** a Fireball into a lake makes a burst of steam that rises and fades, and Flames over water steam
continuously. Cost measured.

### Decided against, or later

- **Morning burn-off:** no. In foggy weather the hour only thins it a little; see item 11.
- **Rain:** today's dents are enough. No further work.
- **Lightning flashes lighting the fog:** not needed. (Corrected 2026-11-24: the fog's local lights did **not** pick up
  Light Limit Fix's lights; they came from the scene's active lists only. Item 4j adds LLF's particle lights. Lightning,
  which LLF adds from Physical Sky in photometric units, is left out of the pick; item 4l's per-cell path takes it.)
- **Waterfalls feeding mist into pools:** later, once waterfalls are back in scope.
- **Later pass (seen 2026-11-25 in captures 102234, build deb9a86fd; Victor):** dithering speckle at fog opacity edges
  that the history does not resolve (frame 37425, mid-distance); hard-edged holes in the fog's opacity (39062, lower
  right); fog hanging down ledge edges in vertical sheets (39062, upper left); a hard dark cut-out along a ledge and a
  straight slanted fog edge (38188, left). Crops: `C:/dev/cs-deploy/tools/rdc/captures` + the 4t analysis notes.
- **Under a bridge, still (2026-11-25, Victor, build 16d28dd55):** under a covered passage (arched stone bridge with a
  wooden walkway over it, Riverwood) the floor under the deck has no fog: a dark fogless strip at the arch's foot with
  fog on both sides. Player at (21530, -45478, -118), clear 12:30. Shot: `C:/dev/cs-deploy/tools/fog-issues/under-bridge_2026-11-25.png`.

---

## EHF integration (after items 1–17)

From a review of Exponential Height Fog (EHF) on 2026-11-12, approved by Victor the same day: **coexist and coordinate,
don't merge.**

**Why:**

- EHF is the atmosphere: two exponential layers at **fixed world heights**, applied inside every material shader as each
  surface draws, plus an optional volumetric froxel fog with near and far grids.
- Ours is a fog layer measured **above the terrain**, composited once after the world.
- They're complementary. "Seamless" means agreeing on draw order, light, the distant hand-over and weather.

**Plan change:** fog-v2 section 5's "back off when Exponential Height Fog's volumetric fog or GroundFog is on" is replaced:
**coordinate with EHF (items 18–23); back off only for GroundFog (Nexus 198571), which stacks the same kind of fog.**
Record this in `fog-v3.md` as an agreed change (Victor, 2026-11-12).

**Ruled out for now:** putting our fog into EHF's froxel volume. Its 16-pixel near tiles and 64-pixel far tiles can't
hold a 20–40-unit layer: the top, the wisps and the contact cuts would be lost, and its frame-to-frame reuse would smear
wakes. Putting only the distant layer in is a possible later experiment, not part of this plan.

**Every item works with EHF off:** our fog behaves exactly as now. Test each item with EHF off, with EHF on, and with EHF's
volumetric fog on.

### 18. Our fog under the haze (rewritten 2026-11-19)

**Problem:** the haze is applied to the scene before our composite runs, so ours is laid over it as if nothing stood in
front: distant ground fog pops out crisp and bright against hazy hills. Since upstream's Physical Sky (#3157, merged
2026-11-19) the haze has two homes:

- **Physical Sky on, "Use Shared Atmosphere and Fog Volume" on:** Atmosphere and Fog's shared froxel volume
  (`ViewAtmosphere`) holds the air and EHF's fog, integrated front to back (`Luminance`, `Transmittance`; bound at
  t125–t127), and applies it in its own composite after water (`ViewMedium::CompositeViewMedium`).
- **Otherwise:** EHF's own analytic layers and its volumetric froxels, baked into each surface as it draws.

**Do:**

- At each pixel, read the haze's integrated light and transmittance at the distance where our fog's light comes from
  (`d`, the scatter-weighted distance already used for local lights): from the shared volume when it's on, from EHF
  (`GetExponentialHeightFog` / `SampleVolumetricFog` or their internals) otherwise.
- **Compose so the haze in front of our fog stays in front:**
  `result = L_haze(0..d) + T_haze(0..d) · (L_ours + T_ours · behind)`, where `behind` is the scene beyond our fog with
  the haze from `d` on (item 18b says how it's recovered).
- Same for the distant layer, at its surface distance.
- No change to Atmosphere and Fog's, Physical Sky's or EHF's code: we only read their bound results.

**Accept:**

- With the haze on, distant ground fog sits inside it: dimmer and softer with distance, no bright band against hazy hills.
- Near fog unchanged; haze off: identical to before.
- Tested three ways: Physical Sky with the shared volume, EHF without Physical Sky, both off. Cost measured.

### 18b. Our fog cuts through the haze (added 2026-11-19)

**Goal (Victor, 2026-11-19):** our fog and the haze never fill the same space. Where a ray passes through our fog, our
fog replaces the haze there.

**Do (in our composite, with item 18):**

- For each pixel, the ray's stretch inside our fog runs from `a` (enters) to `b` (leaves); the march already knows both.
- The scene as it reaches us is `scene = L(0..b) + T(0..b) · X`, where `X` is everything past `b` (the haze from `b` to
  the surface, and the surface), as seen from `b`. With the haze's integrated light `L` and transmittance `T` read at `b`:
  `X = (scene − L(0..b)) / T(0..b)`.
- Drop the haze between `a` and `b` and put our fog there: `result = L(0..a) + T(0..a) · (L_ours + T_ours · X)`.
  (Item 18 alone is the same with `a = b = d`.)
- **Guards:** divide only where `T(0..b)` is above a floor (thick haze can be only partly removed); clamp the result to
  the uncut value's range.
- **Not reachable:** transparent surfaces (particles, the water surface) bake the haze in their own shaders; they keep it.

**Accept:**

- In fog at dawn with the haze on: the haze doesn't double up inside our layer (no extra brightening or greying where both
  were), and our fog's top meets the haze without a seam.
- No artefacts at fog edges or where the haze is thick. Cost measured.

### 19. Shared light with EHF

**Problem:** where ours fades into EHF the two are lit differently, so the hand-over shows as a shift in colour and
brightness:

- EHF uses sky IBL × tint, plus the vanilla fog colour's share, plus its own sun lobe;
- ours uses its own albedo, forward and backward sun lobes, desaturated Skylighting colour, and with Screen Space GI
  the floor's and walls' bounce (4s).

**Do:**

- **With EHF on,** our sky term is built from EHF's inscattering inputs: sky IBL, or Dynamic Cubemaps in interiors; the
  inscattering tint; the vanilla fog colour amount; and its directional multiplier and anisotropy as the sun lobe's base.
- **Kept on top near the player:** our own detail (sun shadows, sky visibility, self-shadow, local lights, the bounce).
- **With distance,** our colour blends fully onto EHF's own fog colour, so far ground fog is the same medium as the haze.

**Accept:**

- No colour or brightness step where our fog meets EHF, at noon, at dusk and at night.
- Victor's judgement on the near look, which should still read as our fog's lighting.

**Note (Victor's question, 2026-11-19):** with Physical Sky's shared volume on, our fog could take its light from the
volume's light pass (sun, moons, sky and, with EHF's volumetric fog, local lights with their shadows) instead of our own
pick; the grid is too coarse to place the fog but fine for light, which varies smoothly. Our own lighting stays as the
fallback. Explore after 18/18b/20.

### 20. The shared volume takes over the distant layer (rewritten 2026-11-19)

**Goal (Victor, 2026-11-19):** past the near ray march, our "LOD" fog is drawn by the shared atmosphere volume, lit and
applied with the haze. Replaces "hand the distant layer over by EHF's opacity" and reverses the 2026-11-12 "ruled out for
now" for the distant layer only.

**Do:**

- **With Physical Sky and the shared volume on:**
    - Our settled distant thickness (`FarDepth × forming × Banks`, today's `DistantFog` input) as a small world-space
      map round the player, which Atmosphere and Fog's light pass (`LightScattering.cs.hlsl`) adds as a medium per froxel
      past a hand-over distance (about the near grid's end, 60–114 m), with our fog's extinction and albedo.
    - Our march stops at the hand-over distance with a short cross-fade, so the two never overlap.
    - **This changes upstream code** (one input and its binding in `ViewAtmosphere`). Keep it as small and isolated as
      possible, and offer it upstream as an "extra medium" hook so merges stop conflicting.
- **Without the shared volume:** our distant layer as today, fading out as EHF's opacity rises (the old item 20). The
  Distant Fog Reach slider goes as decided on 2026-11-12.

**Accept:**

- Wide valley view (the battle save across the lake), shared volume on: no visible seam at the hand-over and no visible
  end to the ground fog; far fog lit like the haze.
- Draw time lower than today's distant layer, measured.
- Shared volume off: looks as today (or per old item 20 with EHF on).

### 21. Composite before effects

**Problem:** our composite runs after `Main_RenderWorld` returns. As far as the hook order shows, that's after particles
and effects (fire, spell particles), which write no depth, so our fog is laid over flames as if they stood at the opaque
surface behind them. EHF fogs each particle at its own depth.

**Do:**

1. **Confirm** with one RenderDoc capture where effects draw relative to our composite.
2. **If they come before it:** find a hook point after water but before the alpha effects pass, and composite there. Fire
   and spell particles then draw over our fog, and EHF keeps fogging them per pixel. Fog over water (item 11) still works,
   because water is already drawn.
3. **If no clean hook exists:** keep today's point and record why.

**Accept:**

- A campfire and a Flames spell in fog show bright flames over the fog, not fogged flames.
- Fog over still water is still visible.
- No change elsewhere.

### 22. One weather signal for both

**Problem:** item 11's fogginess and EHF react to weather separately, so in a transition one can thicken while the other
lags.

**Do:**

- Register Ground Fog's per-weather amount (and, if useful, Ground Thickness and Pool Depth scale) as CS weather variables,
  the way EHF's settings are (`RegisterWeatherVariables` / the weather variable registry; verify the API in this tree).
- Both features then follow the same weather blend, and the CS editor tunes them side by side.
- Item 11's "the weather's own fog distances first" becomes the default for that variable. Name rules and JSON overrides
  sit on top as item 11 describes.

**Accept:**

- A weather change into fog thickens both together, and back out thins both together.
- The amount is editable per weather in the CS editor.

### 23. Coexistence rules and guidance

**Do:**

- **No back-off for EHF.** Keep a back-off (fade to nothing) only when the GroundFog mod is detected (its DLL loaded).
- **A short guidance note** in Ground Fog's settings and in the docs: use EHF as the atmosphere (its layers well above the
  ground, no low ground layer) with Ground Fog for the ground.
- **A UI hint,** text only and never changing EHF's settings, when EHF's second layer looks like a ground layer (a high
  density with a steep falloff close to the terrain's height round the player).

**Accept:**

- With GroundFog installed, ours steps aside.
- With EHF set up as a ground layer, the hint shows.
- EHF's settings are never touched by Ground Fog.
