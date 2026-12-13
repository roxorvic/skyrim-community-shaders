#ifndef FLUIDFIELD_SWITCHES_HLSLI
#define FLUIDFIELD_SWITCHES_HLSLI

// Compile-time switches shared by more than one Fluid Field shader file (0 restores the behaviour before the feature)

// Bed kind 3 (BedCapture): a sample inside a solid at the water's level is a wall, never part of a water cell's bed; a
// down-facing face over the water's level is a roof, with the land's bed under it. Read by BedCapture, WaterCommon and
// WaterParticles
#ifndef SWE_BED_INSIDE
#	define SWE_BED_INSIDE 1
#endif

// R9 (BedCapture): a sample is tested for inside-a-solid at the waterline and at the waterline + 64: solid at both is a wall
// (kind 3), solid only at the waterline gives the solid's real top as the bed, solid at neither (docks, bridges, lips) is
// ignored and the bed is the surface below the waterline (0: one clip at vanilla + ClipMargin, landscape above it is ground)
#ifndef SWE_BED_TWO_PLANE
#	define SWE_BED_TWO_PLANE 1
#endif

// R4: a kind 3 cell (SWE_BED_INSIDE) is a wall at any level: its bed reads 1e6, as outside the data box, so the water never
// stands on it and its faces stay closed (0: its bed is the clip, and a level over the clip floods it). Read by WaterCommon
#ifndef SWE_INSIDE_WALL
#	define SWE_INSIDE_WALL 1
#endif

// WaterOutputCS writes coverage -1 on cells dry over a bed at or over the water's level (vanilla's; with SWE_ONE_SHORE the
// level the cell carries); the water shader (SimFilm) then keeps the pixel's own film there. Writer and reader both read
// this one define
#ifndef SWE_OBSTACLE_FILM
#	define SWE_OBSTACLE_FILM 1
#endif

// R5: one shoreline. The display draws the solver's water as it is: every sim-wet cell shows its own surface, dry cells
// carry their wet neighbours' level flat into the bank, and a vanilla plane ends only past a falls' crest (WaterOutputCS
// marks the cells, coverage PAST_CREST) or beyond its displacement's reach, never by its level against the sim's (0: the
// display follows vanilla's wet mask and cuts planes the sim stands 50-80 units off). Read by WaterOutputCS, WaterSurface
// and PBRWaterSimShading
#ifndef SWE_ONE_SHORE
#	define SWE_ONE_SHORE 1
#endif
#if SWE_ONE_SHORE
// Surface coverage of a cell whose water has left its pool over a falls' crest (the falls' sheet is the water there)
static const float PAST_CREST = -2.0;
#endif

// With SWE_ONE_SHORE: a dry cell with no sim water within CARRY_REACH has no level (coverage NO_LEVEL): the water shader ends
// the plane there and skips its height (0: it is eased to the lowest vanilla level nearby or well under its bed). Read by
// WaterOutputCS and WaterSurface
#ifndef SWE_NO_LEVEL
#	define SWE_NO_LEVEL 1
#endif
#if !SWE_ONE_SHORE
#	undef SWE_NO_LEVEL
#	define SWE_NO_LEVEL 0
#endif
#if SWE_NO_LEVEL
static const float NO_LEVEL = -4.0;
// Stored height of a NO_LEVEL cell: far under any ground, so a plain bilinear read sinks there instead of standing up
static const float NO_LEVEL_HEIGHT = -30000.0;
bool HasLevel(float a_coverage) { return a_coverage > 0.5 * (PAST_CREST + NO_LEVEL); }
#endif

// With SWE_NO_LEVEL: NO_LEVEL only where the water map has a body (the sim ended its own water); a cell without one (sea
// planes left out of the map, too-steep tilted planes) is coverage NOT_SIMS, whose water is left to PBR Water alone
// (FluidShare 0 there). Read by WaterOutputCS and WaterSurface
#ifndef SWE_NOT_SIMS
#	define SWE_NOT_SIMS 1
#endif
#if !SWE_NO_LEVEL
#	undef SWE_NOT_SIMS
#	define SWE_NOT_SIMS 0
#endif
// (a macro, not a static: a shared static changes unrelated shaders' bytecode)
#define NOT_SIMS -8.0

// With SWE_NOT_SIMS: a no-level cell with no map body of its own whose ground stands SEA_STRIP_DEPTH under the vanilla level nearby is
// NOT_SIMS too, not NO_LEVEL: the sea beside a river's mouth was a strip the sim's plane discarded and the ocean's grid left out
// (0: NOT_SIMS only where the map has no water within its lattice reach). Read by WaterOutputCS
#ifndef SWE_SEA_STRIP
#	define SWE_SEA_STRIP 1
#endif
#if !SWE_NOT_SIMS
#	undef SWE_SEA_STRIP
#	define SWE_SEA_STRIP 0
#endif
#define SEA_STRIP_DEPTH 16.0

// The sim's plane end (past a falls' crest, beyond FluidHeightLimit, with SWE_NO_LEVEL where it has no water) is a discard in
// both water passes, beside PBR Water's AboveWaterline, so the stencil's depth never hides the water behind a plane the
// colour pass leaves empty (0: SimFilm cuts the film in the colour pass only). Read by PBRWaterSim, PBRWaterSimShading and Water.hlsl
#ifndef SWE_PLANE_END_DISCARD
#	define SWE_PLANE_END_DISCARD 1
#endif

// Each cell's outgoing mass fluxes are limited to its content (0: unlimited upwind fluxes, A/B). Read by WaterCommon's
// MassFlux, which the height and velocity-advection passes share
#ifndef SWE_OUTFLOW_LIMIT
#	define SWE_OUTFLOW_LIMIT 1
#endif

// B7.1: the velocity's advection in flux form (Stelling & Duinmeijer 2003) over the same mass fluxes the height pass uses,
// which reads the velocity from before the advection (0: the earlier upwind-difference form, with its neighbour clamp)
#ifndef SWE_MOMENTUM_FLUX
#	define SWE_MOMENTUM_FLUX 1
#endif

// With SWE_MOMENTUM_FLUX: hold the advected velocity between its neighbours, as the earlier form always does
#ifndef SWE_ADV_CLAMP
#	define SWE_ADV_CLAMP 0
#endif

// B7.2: hydrostatic reconstruction wetting (Audusse et al. 2004) on the velocity's faces: a face opens where either cell's
// depth over the higher of the two beds is positive, and a face onto a dry cell takes its pull from the reconstructed
// depths. Also the advection's wet test (flux form only), on its predicted depth (0: the wet-threshold rules)
#ifndef SWE_HR_WETTING
#	define SWE_HR_WETTING 1
#endif

// B7.3: Forces eases a one-cell overshoot toward its neighbour's mean level (Chentanez & Muller 2010, 2.2). The flux-form
// advection does not overshoot, and with it on the ease decides no harness result (0: off)
#ifndef SWE_OVERSHOOT_EASE
#	define SWE_OVERSHOOT_EASE 0
#endif

// B8: eddy viscosity (Smagorinsky + Elder) in the velocity's advection, and the cell turbulence estimate (WaterCommon's
// CellTurbulence) that the forces and foam passes read. 0: no mixing term
#ifndef SWE_EDDY_VISCOSITY
#	define SWE_EDDY_VISCOSITY 1
#endif

// A wall (kind 3 cell, outside the data box) is a no-flux cell: it holds no water and no face beside it carries any, so
// the mass is exact (0: a 1e6 bed, whose films creep wall to wall and into the wall). Read by WaterForcesCS and WaterVelocityCS
#ifndef SWE_WALL_FLUX
#	define SWE_WALL_FLUX 1
#endif

// A1: a cell holds water only where its ground is under its body's level + FLOW_CEILING, else it is a wall (the
// SWE_WALL_FLUX path); no face joins cells whose body levels differ by more than FALL_LEVEL_MATCH; the falls act on flowable,
// level-matched cells. Forces reads the bed from the bed bake (WaterBedBakeCS). Read by WaterForcesCS and WaterVelocityCS
#ifndef SWE_FLOWABLE
#	define SWE_FLOWABLE 1
#endif
#if !SWE_WALL_FLUX
#	undef SWE_FLOWABLE
#	define SWE_FLOWABLE 0
#endif

// A2/A4: each brink cell drains what stands over its body's level into one integer counter per falls; a landing pours the
// sub-step before's counter over fixed weights (sum 1); no impact noise in the sim; a body with inflow and no brink or sponge
// in it loses that inflow evenly (0: weir brinks, Q landings, impact noise). Needs SWE_FLOWABLE. ShallowWaterSolver::FALL_EXACT
// mirrors it and passes it to the solver's shaders, which fail to compile if the two disagree. Read by WaterFallSumsCS and WaterForcesCS
#if defined(SWE_FALL_EXACT) && SWE_FALL_EXACT && !SWE_FLOWABLE
#	error SWE_FALL_EXACT needs SWE_FLOWABLE: set ShallowWaterSolver::FALL_EXACT to false with it
#endif
#ifndef SWE_FALL_EXACT
#	define SWE_FALL_EXACT 1
#endif
#if !SWE_FLOWABLE
#	undef SWE_FALL_EXACT
#	define SWE_FALL_EXACT 0
#endif

// A falls group's brinks drain into one counter (FallChains); a group with landings on the other level puts their share of
// each brink cell's drain into that level's bank, which its landings take and pour at the next sub-step it runs (no
// readback). Counter units are depth over a near cell (FallUnit), so a far level gets the same headroom. The far level
// leaves the falls cells the near level covers to it (FallCover). Needs SWE_FALL_EXACT (0: an end whose partner is on the
// other level is a spring or an outflow). ShallowWaterSolver::FALL_BANK mirrors it the same way as SWE_FALL_EXACT
#if defined(SWE_FALL_BANK) && SWE_FALL_BANK && !SWE_FALL_EXACT
#	error SWE_FALL_BANK needs SWE_FALL_EXACT: set ShallowWaterSolver::FALL_BANK to false with it
#endif
#ifndef SWE_FALL_BANK
#	define SWE_FALL_BANK 1
#endif
#if !SWE_FALL_EXACT
#	undef SWE_FALL_BANK
#	define SWE_FALL_BANK 0
#endif

// Rim outlet: the bed bake cuts the cells past a brink's crest line within its half-width out of its body (vanilla's plane
// overhangs the lip, and water stood on the falls' face there); the body cells beside them are that brink's rim (one brink
// per cell, the nearest), the only cells it drains. Needs SWE_FALL_EXACT (0: a brink drains a disc of three half-widths, the
// first in the list owning a cell). 2: the rim is, per column along the falls' direction within CUT_REACH either side of the
// crest, the last body cell with only cut or other cells ahead of it: within the half-width always, out along the lip
// where the column holds a cut cell. ShallowWaterSolver::BRINK_RIM mirrors it the same way. Read by WaterBedBakeCS and WaterForcesCS
#if defined(SWE_BRINK_RIM) && SWE_BRINK_RIM && !SWE_FALL_EXACT
#	error SWE_BRINK_RIM needs SWE_FALL_EXACT: set ShallowWaterSolver::BRINK_RIM to false with it
#endif
#ifndef SWE_BRINK_RIM
#	define SWE_BRINK_RIM 2
#endif
#if !SWE_FALL_EXACT
#	undef SWE_BRINK_RIM
#	define SWE_BRINK_RIM 0
#endif

// Landings pour only on vanilla-wet cells (bed under the body's level), their weights renormalised over those cells, so the
// counter's volume is poured exactly; a landing with no wet cell in its foot pours over all of it (no volume lost). Needs
// SWE_FALL_EXACT. ShallowWaterSolver::LANDING_WET mirrors it the same way. Read by WaterFallSumsCS and WaterForcesCS
#if defined(SWE_LANDING_WET) && SWE_LANDING_WET && !SWE_FALL_EXACT
#	error SWE_LANDING_WET needs SWE_FALL_EXACT: set ShallowWaterSolver::LANDING_WET to false with it
#endif
#ifndef SWE_LANDING_WET
#	define SWE_LANDING_WET 1
#endif
#if !SWE_FALL_EXACT
#	undef SWE_LANDING_WET
#	define SWE_LANDING_WET 0
#endif

// A landing whose footprint straddles the far level's cover (FallCover) belongs to both levels: the near level pours its share
// on the cells inside the cover, the far level the rest on the cells outside, the shares by footprint area, so no part is
// poured by nobody (0: the landing belongs to the near level only when its whole foot is inside, else to the far level, whose
// pour leaves the part inside the cover out). A spring's discharge is scaled by its share. Needs SWE_FALL_BANK.
// ShallowWaterSolver::LANDING_SPLIT mirrors it the same way. Read by WaterForcesCS
#if defined(SWE_LANDING_SPLIT) && SWE_LANDING_SPLIT && !SWE_FALL_BANK
#	error SWE_LANDING_SPLIT needs SWE_FALL_BANK: set ShallowWaterSolver::LANDING_SPLIT to false with it
#endif
#ifndef SWE_LANDING_SPLIT
#	define SWE_LANDING_SPLIT 1
#endif
#if !SWE_FALL_BANK
#	undef SWE_LANDING_SPLIT
#	define SWE_LANDING_SPLIT 0
#endif

// A landing pours over its sheet's own footprint (1 radius² of its half-width across, FALL_FOOT deep) instead of 3 radii
// across, so the pour is as wide as the falls (0: FOOT_COVER = 9 radii², 3x the sheet's width). Needs SWE_FALL_EXACT.
// ShallowWaterSolver::LANDING_WIDTH mirrors it the same way. Read by WaterFalls.hlsli
#if defined(SWE_LANDING_WIDTH) && SWE_LANDING_WIDTH && !SWE_FALL_EXACT
#	error SWE_LANDING_WIDTH needs SWE_FALL_EXACT: set ShallowWaterSolver::LANDING_WIDTH to false with it
#endif
#ifndef SWE_LANDING_WIDTH
#	define SWE_LANDING_WIDTH 1
#endif
#if !SWE_FALL_EXACT
#	undef SWE_LANDING_WIDTH
#	define SWE_LANDING_WIDTH 0
#endif

// A landing's pour weights ripple outward from its plunge in rings that travel with the sim's time (LANDING_WAVE_*): the pour
// footprint moves, its weights still sum to 1 (FallSums adds the very integers Forces divides by, each sub-step), so the
// volume is poured exactly and the pool's surface gets waves from the real inflow. Needs SWE_FALL_EXACT.
// ShallowWaterSolver::LANDING_WAVES mirrors it the same way (the tally is then redone every sub-step). Read by WaterFalls.hlsli
#if defined(SWE_LANDING_WAVES) && SWE_LANDING_WAVES && !SWE_FALL_EXACT
#	error SWE_LANDING_WAVES needs SWE_FALL_EXACT: set ShallowWaterSolver::LANDING_WAVES to false with it
#endif
#ifndef SWE_LANDING_WAVES
#	define SWE_LANDING_WAVES 1
#endif
#if !SWE_FALL_EXACT
#	undef SWE_LANDING_WAVES
#	define SWE_LANDING_WAVES 0
#endif

// Developer-mode body level watch: WaterFallSumsCS also counts, per falls entry, the vanilla-wet cells of its body in a histogram
// of their surface over vanilla's level (LEVEL_BINS bins LEVEL_BIN wide, bin LEVEL_ZERO starting at 0), for the falls log and
// warning (FluidFieldShallowWater::ReadFallCounters). Dev mode only (FallWatch). Needs SWE_FALL_BANK. ShallowWaterSolver::LEVEL_WATCH
// mirrors it the same way. The histograms follow FallSums' 4 uints per entry (MAX_FALL_CURRENTS 96 entries)
#if defined(SWE_LEVEL_WATCH) && SWE_LEVEL_WATCH && !SWE_FALL_BANK
#	error SWE_LEVEL_WATCH needs SWE_FALL_BANK: set ShallowWaterSolver::LEVEL_WATCH to false with it
#endif
#ifndef SWE_LEVEL_WATCH
#	define SWE_LEVEL_WATCH 1
#endif
#if !SWE_FALL_BANK
#	undef SWE_LEVEL_WATCH
#	define SWE_LEVEL_WATCH 0
#endif
#define LEVEL_BINS 16
#define LEVEL_BIN 16.0
#define LEVEL_ZERO 4
#define LEVEL_HIST (4 * 96)

// Virtual sill: a brink's rim columns (the body cells behind its rim, BrinkRim RIM_BAND) stand on a notch at its level -
// NOTCH_DEPTH h_c, deep enough that the water reaches the rim slowly, and its rim drains what stands over its level -
// NOTCH_PIN h_c (the approach's loss into the rim, measured in the harness: 0.10-0.14 h_c), so a lip passes its flow with
// the pool at vanilla's level and the notch's depth never changes the water held (the depth is kept). h_c is the brink's
// FallCurrent.Strength, from the flow its group drained (FluidFieldShallowWater::ReadFallCounters). Needs SWE_BRINK_RIM 2
// (0: the lip's own bed holds the pool up).
// ShallowWaterSolver::RIM_NOTCH mirrors it the same way. Read by WaterBedBakeCS, WaterFallSumsCS and WaterForcesCS
#if defined(SWE_RIM_NOTCH) && SWE_RIM_NOTCH && SWE_BRINK_RIM != 2
#	error SWE_RIM_NOTCH needs SWE_BRINK_RIM 2: set ShallowWaterSolver::RIM_NOTCH to false with it
#endif
#ifndef SWE_RIM_NOTCH
#	define SWE_RIM_NOTCH 1
#endif
#if SWE_BRINK_RIM != 2
#	undef SWE_RIM_NOTCH
#	define SWE_RIM_NOTCH 0
#endif
// (macros, not statics: a shared static changes unrelated shaders' bytecode)
#define RIM_BAND 0x8000u
#define NOTCH_DEPTH 4.0
#define NOTCH_PIN 0.125

// A brink's notch is a virtual bed: when it moves (its brink's h_c changed) the cell keeps its water's surface (SWE_BED_KEEP's rule, at
// any change, not past BED_CHANGE_THRESHOLD), so the pool above the lip does not rise or fall with the notch; the real water
// above the lip's own bed is unchanged (0: the notch keeps the depth, its surface moving with the bed). Needs SWE_RIM_NOTCH and
// SWE_BED_KEEP (WaterForcesCS). Read by WaterForcesCS
#ifndef SWE_NOTCH_KEEP
#	define SWE_NOTCH_KEEP 1
#endif
#if !SWE_RIM_NOTCH
#	undef SWE_NOTCH_KEEP
#	define SWE_NOTCH_KEEP 0
#endif

// D1: davo's surf/swash waterline (ShoreSurf ComposeSurf) fades inside the simulation on every water type, not only rivers
// (the lake seam). 0: rivers only
#ifndef SWE_SURF_SIM_FADE
#	define SWE_SURF_SIM_FADE 1
#endif

// D3: the refraction colour of PBR water comes only from the texels of the bilinear footprint that pass the "behind the
// water" depth test (no helmet outline). 0: one depth texel tests a bilinear colour fetch
#ifndef SWE_REFRACT_DEPTH_WEIGHTS
#	define SWE_REFRACT_DEPTH_WEIGHTS 1
#endif

// PBR water's refraction marches along the refracted ray and lands only where the ray point is visible (no cutouts round
// rocks); D3's texels are tested against that point's depth. 0: guess-and-halve, landing anywhere behind the surface
#ifndef SWE_REFRACT_MARCH
#	define SWE_REFRACT_MARCH 1
#endif

// PBR water hands its ripples and detail normals over to the sim only by the near level's share (the far level's cells are
// metres across: over them his ripples and detail stay), and in the sim's area a river's running texture moves with the
// sim's current, not the vanilla flowmap. 0: by the whole area's share (mirror-flat far water), the flowmap's texture
#ifndef SWE_NEAR_HANDOVER
#	define SWE_NEAR_HANDOVER 1
#endif

// PBR water fades the sim's cell slope and the particles' slope out where the pixel's footprint spans more than one to two
// cells / detail texels, adding what fades to the slope variance (no shimmer far off). 0: full slopes at every distance
#ifndef SWE_SLOPE_FOOTPRINT
#	define SWE_SLOPE_FOOTPRINT 1
#endif

// A particle sheet stands only as high as the water beside it can run up (WaterParticleDetailCS), and PBR water takes one
// on the sim surface it rises from (SheetShare), not by a level window round the plane. 0: sheets wherever particles are
// wet, taken within LEVEL_MATCH of the plane
#ifndef SWE_SHEET_REACH
#	define SWE_SHEET_REACH 1
#endif

// Falls churn, look only: WaterOutputCS adds boils, lumps and rings to the near level's surface and foam on each landing's
// footprint (never its depth or velocity); PBRWaterSimShading keeps detail normals and roughens where the foam covers. 0: off
#ifndef SWE_CHURN
#	define SWE_CHURN 1
#endif

// WaterSurface's ObstacleDryShare counts a cell as dry only at coverage -1 (an indicator), so a wet neighbour no longer cancels a dry
// one in the bilinear mix (0: the signed coverages summed). Needs SWE_NO_LEVEL. Read by WaterSurface
#ifndef SWE_DRY_INDICATOR
#	define SWE_DRY_INDICATOR 1
#endif
#if !SWE_NO_LEVEL
#	undef SWE_DRY_INDICATOR
#	define SWE_DRY_INDICATOR 0
#endif

#endif
