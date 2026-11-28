// Fluid Field ground fog (D194): a slab of fog on the ground round the player. Its floor is the ground tiles' (8 units),
// its depth the fog solver's column (FogDepthCS); D195: two of them where a column has two levels (under an overhang, at a
// ledge's foot), each sample on the level under it. Within the contact map, fog is cut where something stands in it.
// Fluff: 3D noise carried by the fog's flow and rising slowly breaks the top into clumps; deeper fog billows more, churned
// fog lifts, and a few wisps stray over the top; past the simulated grid, the loaded landscape with the settled depth. Each
// half-resolution pixel marches its view ray to the nearest of its four pixels' surfaces, lit by the sun and ambient
// light, into FogHalf (in-scattered light, transmittance) and FogHalfDistance (its surface's distance and the fog's own, 4p);
// the TEMPORAL entry blends that with last frame's and the COMPOSITE entry lays the result over the scene
// at full resolution, over the finished world; 4z3: where Atmosphere and Fog composites the haze, right after it and
// before the effects, and 4z4 under its haze.

#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "FluidField/LandMap.hlsli"

cbuffer GroundFogCB : register(b0)
{
	int2 GridMin;         // The fog grid: world cell of logical texel (0, 0)
	uint Resolution;      // Its cells per side, a power of two
	float CellSize;       // World units per cell
	float Density;        // Extinction per world unit in the fog
	uint StepCount;       // Samples along each ray
	float MaxDistance;    // Rays stop here, world units
	float MaxDepth;       // Deepest the fog gets (Pool Depth): the band rays are clipped to
	float3 Albedo;        // Colour of the fog's scattering, times its brightness
	float FarDepth;       // Settled depth past the grid where fog may form (Ground Thickness)
	int4 SlotTiles[256];  // Ground tiles: per resident slot, xy the tile there, z 1 once valid
	int2 TileMin;
	int2 LandCell;      // The land map's centre cell (LandMap.hlsli)
	float VLMix;        // Volumetric Lighting's own colour's share over the sun's (4e)
	float ContactCell;  // Contact map: world units a texel, world texel of texel (0, 0), texels a side
	int2 ContactMin;
	uint ContactResolution;
	float FarDistance;  // The composite's reach for the sky, world units
	float2 VLPhase;     // Volumetric Lighting's phase: scattering (anisotropy), contribution
	uint HasLod;        // The landscape depth is in (the distant fog)
	float VLIntensity;
	uint HasSunShadow;     // Volumetric Shadows' shared shadow map is in: sun shadows in the fog
	uint HasSky;           // Skylighting's probes are in: sky light in the fog
	uint LocalLights;      // 1: CellLight holds this frame's light: Light Limit Fix's lights (4l), SSGI's bounce (4s)
	uint HasSceneShadow;   // The game's sun shadow cascades are in (t23): actors' shadows near the camera (4d)
	uint HasVL;            // Volumetric Lighting is on: the fog's sun takes its colour, phase and strength
	uint HasHistory;       // Last frame's fog is valid to blend with (TEMPORAL)
	float3 VLColour;       // Volumetric Lighting's own colour
	uint LightCount;       // The cell lights this frame (TOP 3)
	float NoiseFlow;       // The fog's motion carries the noise this many times as fast (a tuning slider)
	float NoiseContrast;   // Stretches the noise round its middle: clearer clumps and gaps (a tuning slider)
	uint Bounce;           // 4s: Screen Space GI's buffers are bound for this draw (TOP 3)
	float GIStrength;      // SSGI's GI strength, in its radiance and indirect light
	float2 GIFrame;        // SSGI's frame, full-resolution pixels (dynamic resolution)
	uint GIResMip;         // SSGI's resolution as a mip of its depth chain: 0 full, 1 half, 2 quarter
	uint HasBlueNoise;     // 4x6: BlueNoiseTexture is bound (Screen Space GI is loaded)
	float4 SlotYouth[64];  // 5g: per resident slot, how new its tile is (GroundYouth.hlsli)
	float4 LandYouth[7];   // 5g: per land map cell, 5 x 5 round LandCell row by row (25 used)
	uint AnyYoung;         // 5g: any youth between 0 and 1
	float Fogginess;       // 5j: how foggy it is, 0 none to 1 (FogShare.hlsli)
	float WeatherFog;      // 5j: the weather's own share of it
	float SnowShare;       // 5j: snow's receptivity this season (Fogginess::SnowShare)
};
#include "FluidField/FogShare.hlsli"

// 4z4: in the composite t19 and t22 hold Exponential Height Fog's volumes (the haze); the cells' textures go unused there
#if defined(COMPOSITE)
#	define CELL_SLOT(r)
#else
#	define CELL_SLOT(r) : register(r)
#endif
Texture2D<float> DepthTexture : register(t0);
Texture2D<float4> GroundTiles : register(t1);  // x top height, y flags, z lower height, w flags
Texture2DArray<float4> Column : register(t2);  // Per level: x depth, yz velocity, w churn; toroidal
Texture2D<float> GroundMax : register(t3);     // Per resident tile, its highest top per TOP_TEXEL (GroundTiles::GetMaxSRV)
Texture2DArray<float4> Bed : register(t4);     // Per level: x height, z kind (2 closed), w ceiling + its share / 2 (5d1)
Texture2D<uint> ContactLow : register(t5);     // Lowest and highest point of what stands over each texel (FogContactCS)
Texture2D<uint> ContactHigh : register(t6);
Texture3D<float> Noise : register(t7);               // Tiling Worley fbm from 8 cells a side: detail, the erosion octave (4k)
Texture3D<float> ClumpNoise : register(t10);         // Tiling Perlin-Worley from 4 cells: clumps
Texture2D<float> BankNoise : register(t11);          // 2D, 8 cells and 32: banks, near and far
Texture2D<float2> LandMap : register(t12);           // The loaded landscape: x height, y flags (fog may form, water), 32 units a texel
Texture2D<float> FogTop : register(t15);             // The fog's highest top per TOP_TEXEL round the player, toroidal, max mips (TOP passes)
Texture2D<float> LandscapeDepth : register(t13);     // The depth of the landscape alone (LandscapeDepth), as DepthTexture
Texture2DArray<float4> DrawA CELL_SLOT(t19);         // Per cell and level, toroidal as Column (TOP 3): x mean floor, y depth, zw velocity
Texture2DArray<float4> DrawB : register(t21);        // Likewise: x churn, y share that carries fog, z settled depth, w light (PackLight)
Texture2D<float4> LightFar : register(t20);          // Sun and sky visibility per TOP_TEXEL past the grid, toroidal as FogTop; 5j: z the land's fog share
Texture2DArray<float2> DrawFloor CELL_SLOT(t22);     // The solver's per-level mean floor and carrying share (FogBedCS), for TOP 3
Texture2D<float4> CellTop : register(t30);           // 2b: the highest fog top a sample blending the cells from a texel on can find; 5a4: y the height under which a lower level applies; 5f1: z, w the gap (TOP 4)
Texture2DArray<float3> CellLight : register(t28);    // 4l: per cell and level, as DrawA: Light Limit Fix's lights and SSGI's bounce (4s) (TOP 3)
Texture2D<float2> Carry : register(t26);             // How far the stir carried the fog (FogCarryCS, 9a), round the grid's middle
Texture2D<float2> BlueNoiseTexture : register(t35);  // 4x6: SSGI's spatiotemporal blue noise: 128 x 128, 64 frames stacked down
Texture2D<float4> FogHistory : register(t24);        // 4a: last frame's fog (the temporal pass blends it; 4y2: the march reads where it was partial)
Texture2DArray<float> SunShadowMap : register(t23);  // The game's sun shadow cascades, actors in them (Skylighting captures them)
SamplerState LinearSampler : register(s0);
SamplerState WrapSampler : register(s1);
SamplerComparisonState ShadowSampler : register(s2);

// The lighting CS already has: the sun's shadow (Volumetric Shadows, t18 and t98), the sky's visibility (Skylighting, t14);
// in TOP 3, Terrain Shadows (t60) and Cloud Shadows (t25) where they are loaded (4i); and its colour helpers, which match
// Linear Lighting
#include "Common/ColorManagement.hlsli"
#define SKYLIGHTING_PROBE_REGISTER t14
#include "Skylighting/Skylighting.hlsli"
#define VOLUMETRIC_SHADOWS
#include "Common/ShadowSampling.hlsli"
#if defined(COMPOSITE)
// 4z4: the haze (Exponential Height Fog, the shared volume, the clouds) read as Atmosphere and Fog's composite reads it
#	define PS_SKY_SAMPLERS
#	define MEDIUM_COMPOSITE
#	define SampColorSampler LinearSampler
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#	if defined(EXP_HEIGHT_FOG)
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif
#	include "Common/ViewMedium.hlsli"
#endif
#if !defined(COMPOSITE) && !defined(TOP) && !defined(TEMPORAL)
RWTexture2D<float4> FogHalf : register(u0);
RWTexture2D<float2> FogHalfDistance : register(u1);  // x the surface's distance, y the fog's own (the surface's where there is none)
#elif defined(COMPOSITE)
Texture2D<float4> FogHalfIn : register(t8);
Texture2D<float> FogHalfDistanceIn : register(t9);
Texture2D<float2> FogHalfDistanceNow : register(t39);  // 4z4: this frame's distances, y the fog's own; bound only after the haze composite
RWTexture2D<float4> MainRW : register(u0);
#endif

/** The march reads CellLight only where TOP 3 wrote it this frame (FluidFieldGroundFog::Draw's perCell). */
bool ReadsCellLight()
{
	return LocalLights != 0;
}

/** Henyey-Greenstein lobes: forward toward the sun, a weaker backward one away from it (silver edges), and the backward
 * one's share. */
static const float PHASE_FORWARD = 0.5;
static const float PHASE_BACKWARD = -0.25;
static const float PHASE_BACK_SHARE = 0.3;
/** Light at the bottom of the layer (darker, cooler) and at its top, as a share of the sky light: light scatters in from above. */
static const float3 BOTTOM_LIGHT = float3(0.6, 0.6, 0.615);
static const float3 TOP_LIGHT = float3(1.2, 1.2, 1.2);
/** The share of the ambient's colour kept, and the sun's share scattered in from every direction (not by the phase, not
 * shadowed). 4t: indoors the ambient's level over the fixed albedo (barrow fog was 0.19x the ground, captures 102234). */
static const float2 SKY_SATURATION = float2(0.6, 0.3);  // Indoors, outdoors (4w4: lit fog outdoors read blue)
static const float SUN_MULTIPLE = 0.06;
static const float SKY_LEVEL = 2.5;
/** 4l: Light Limit Fix's lights per cell: their strength in the fog, over LLF's own attenuation (untuned). */
static const float CELL_LIGHT_STRENGTH = 0.5;
/** 4s: Screen Space GI's bounce (untuned). The floor fills half the sphere round fog over it, and the sky term's scale
 * is pi times the sphere's mean radiance; the indirect light's mean is already the fog's. The floor albedo assumed when
 * its share of the game's ambient comes off, and the floor's relief the depth test allows, world units. */
static const float BOUNCE_FLOOR = 0.5 * Math::PI;
static const float BOUNCE_WALL = 1.0;
static const float BOUNCE_RELIEF = 8.0;
/** 4w1: the bounce's strength, Victor's pick in game with 4s3's slider. */
static const float BOUNCE_STRENGTH = 2.0;
/** 4v: indoors, the sky term per cell times how open the fog is round it: directions, the two radii (world units; one
 * barrow's floor-to-wall quartiles were 36, 76 and 125) and its strength, a power (4w5: mid-room 0.95 to 0.9, by walls
 * 0.5 to 0.25; frames 37425, 38188). */
static const uint OPEN_DIRECTIONS = 16;
static const float2 OPEN_RADII = float2(48.0, 96.0);
static const float OPEN_STRENGTH = 2.0;
/** Sun's share of the fog's light: low ground fog is mostly sky-lit; more with Volumetric Lighting on, per its intensity (4e). */
static const float SUN_SHARE = 0.17;
static const float VL_SUN_SHARE = 0.2;
/** Share of the sky light a sun shadow also takes from the fog, so shadows (actors', trees') read in it (4d). */
static const float SHADOW_SKY = 0.2;
/** Within this of the camera, world units (12.5 m), samples read the sun's shadow map themselves (4d). */
static const float NEAR_SHADOW = 875.0;
/** Most a near sample's shadow taps spread, world units: wider, its five taps split into five copies of an edge. */
static const float SHADOW_SPREAD = 32.0;
/** Depth bias for the game's shadow cascades (Exponential Height Fog's default). */
static const float SCENE_SHADOW_BIAS = 0.002;
/** Density at the fog's bottom and at its top, against its mean: thick near the ground, thin and see-through above. */
static const float BOTTOM_DENSITY = 1.5;
static const float TOP_DENSITY = 0.45;
/** Share of the fog's depth over which its top softens into clear air. */
static const float TOP_SOFTNESS = 0.8;
/** How strongly fog above a point shades it from the sky. */
static const float SELF_SHADING = 1.65;
/** 4t: the share of that shade multiple scattering keeps however deep the fog: local lights, the ambient indoors (4w6:
 * lower, so the stream's fog keeps its contrast). */
static const float2 SKY_SHADE_FLOOR = float2(0.45, 0.1);
/** 4z2: local lights shade the fog Beer-Lambert from the column's top, in place of SKY_SHADE_FLOOR.x and the bottom/top
 * light: twice the sun's self-shadow (a lit top, a dim depth), a multiple-scattering floor, and the level that keeps 4w's
 * lit-fog mean (frame 133354: 1 / (0.1 x 1.901 + 0.9 x 0.541)). A look lever: Victor's pick in game. */
static const float LOCAL_SELF_SHADING = 2.2;
static const float LOCAL_SHADE_FLOOR = 0.1;
static const float LOCAL_LEVEL = 1.48;
/** The sun's self-shadow: the fog between a point and the sun, along the sun's slant (its height in the sky, at least this). */
static const float SUN_SELF_SHADING = 1.1;
static const float LOWEST_SUN = 0.35;
/** First step length from each end of a ray, world units: finer than the layer is thick. */
static const float FIRST_STEP = 4.0;
/** A ray takes a step per this much of its band, world units, up to StepCount (2a: short rays cost less). 5f5: the
 * reduced marches take 1.5 (checkerboard) or 2 (quarter) times the steps. 5h: Native (MARCH_NATIVE), a ray a pixel, twice
 * the steps; the march, its temporal pass and the composite on full-size textures. */
#if MARCH_SPLIT == 2
static const float STEP_SPAN = 11.0;
#	define MARCH_STEPS(n) ((n) * 3u / 2u)
#elif MARCH_SPLIT == 4 || defined(MARCH_NATIVE)
static const float STEP_SPAN = 8.0;
#	define MARCH_STEPS(n) ((n) * 2u)
#else
static const float STEP_SPAN = 16.0;
#	define MARCH_STEPS(n) (n)
#endif
/** Ground texels more than this apart in height are two levels (a ledge's top and its foot): never blended. */
static const float LEVEL_STEP = 24.0;
/** Cells along the grid's edge over which the simulated fog hands over to the settled fog past it. */
static const float EDGE_BAND = 24.0;
/** World units one noise texture tile spans across, and up (clumps flatter than wide). */
static const float NOISE_SPAN = 320.0;
static const float NOISE_SPAN_UP = 160.0;
/** Seconds between restarts of each of the noise's two flow phases, fastest flow carrying it, and its rise. */
static const float FLOW_PERIOD = 2.0;
static const float MAX_FLOW = 250.0;
static const float RISE = 12.0;
/** The noise's mean, and the shift over which it decorrelates (its correlation falls as exp(-shift / this), measured). */
static const float NOISE_MEAN = 0.474;
static const float NOISE_DECORRELATION = 25.0;
/** The flow's share at the bottom of the layer and at its top (4g: wind shear, the ground drags on the fog). */
static const float2 SHEAR = float2(0.5, 1.5);
/** How much the top rises and falls with the noise in fog Pool Depth deep (puff by depth). */
static const float BILLOW = 0.45;
/** 4w3: the noise range the top spans (its p10 to p90, round its mean): clumps rise and dip, not an even lid. */
static const float2 TOP_NOISE = float2(0.3, 0.65);
/** 4x5: how much a billow over the column shades the fog under it, per unit of its height against the column's (offline:
 * its mean density is 0.06 of the column's; 0.15 keeps pool fog within 6% of 4w's light, billow undersides 10-14% darker). */
static const float BILLOW_SHADE = 0.15;
/** How much the top rises at full churn (LIFT_SPEED). */
static const float LIFT = 0.35;  // A little: stirred fog rises to about waist height next to the mover, not over it
static const float LIFT_SPEED = 60.0;
/** Share of the fog's height over which it breaks into clumps, and how deep the clumps' gaps go. */
static const float CLUMPING = 0.7;
/** Wisps: how far over the top they stray (times the depth), and their density relative to the fog's (4x3: 0.75 keeps
 * their mean density where they leave the top under the softer onset; offline, real noise). */
static const float WISP_REACH = 0.6;
static const float WISP_DENSITY = 0.75;
/** World units one bank noise tile spans; how much the banks thin and thicken the fog; their drift, world units a second. */
static const float BANK_SPAN = 8000.0;
static const float2 BANK_RANGE = float2(0.45, 1.3);
static const float BANK_DRIFT = 8.0;
/** Most a ray's end corrects its ground map by, and how far round it the correction reaches, world units. */
static const float GROUND_FIX = 16.0;
static const float GROUND_FIX_REACH = 200.0;
/** The distant fog: the longest slant path through it, in thicknesses; its density as a share of the near fog's (the near
 * fog's soft top averages about half); how far off the LOD ground a surface may lie and still be it, world units (more
 * far away, where the map's 128-unit texels average the hills). */
static const float LOD_PATH = 4.0;
static const float LOD_DENSITY = 0.5;
/** 5l11: the distant fog's own detail: two noise layers this wide drifting across each other (world units a second, the
 * banks' way and across it), so it neither lies flat nor stands still; how thin and thick they make it. */
static const float LOD_DETAIL_SPAN = 1500.0;
static const float2 LOD_DETAIL_DRIFT = float2(24.0, 14.0);
static const float2 LOD_DETAIL_RANGE = float2(0.55, 1.35);
/** The fluff's furthest reach over the deepest fog: the band rays are clipped to. */
static const float FLUFF_REACH = 1.0 + BILLOW + LIFT + WISP_REACH;
/** 5l12: the depth, as a share of Ground Thickness, from which a free rim is at its full density (thinner under it); against
 * a wall or rock (cellWall over 1 / WALL_RIM) the fog keeps 5g's 2 u fade (Victor: fog meeting a wall is pooled there). */
static const float EDGE_DEPTH = 0.5;
static const float WALL_RIM = 4.0;
/** Share of MaxDistance over which the fog fades out at the end of the rays (5l11: and the distant fog in, wider: it switched). */
static const float DISTANCE_FADE = 0.4;
static const float TILE_TEXEL = 8.0;
static const int TILE_SLOTS = 16;
static const uint TILE_MAY_FORM = 1, TILE_ROCK = 2, TILE_STEEP = 4, TILE_WATER = 8;
/** The lower level's flags carry the gap up to the overhang's underside: flags + gap * GAP_SCALE (GroundTiles). */
static const float GAP_SCALE = 32.0;
/** Fog under an overhang stays this far under its underside, fading over it. */
static const float CEILING_MARGIN = 6.0;
/** 5d5: toward a cell with no floor at all the drawn depth fades to nothing over this many cells, rounded (with that cell
 * filled with no fog, the fog's edge there is a slope about two cells wide, not a wall). */
static const float EDGE_FADE = 2.0;
static const float NO_GROUND = -1.0e6;
#include "FluidField/GroundYouth.hlsli"
/** World units over which a contact cut fades at its top and bottom. */
static const float CONTACT_SOFTNESS = 4.0;

/** Growth factor r for which `count` steps starting at 1 cover `ratio` (1 + r + ... + r^(count-1) = ratio). */
float StepGrowth(float ratio, uint count)
{
	if (ratio <= float(count))
		return 1.0;
	// Bisection between 1 and a bound past the root (Newton from near 1 can settle on the trivial root r = 1)
	float lo = 1.0;
	float hi = 2.0 * pow(abs(ratio), 1.0 / float(count - 1));
	[unroll] for (int k = 0; k < 20; k++)
	{
		const float r = 0.5 * (lo + hi);
		if (pow(abs(r), count) - ratio * (r - 1.0) - 1.0 > 0.0)
			hi = r;
		else
			lo = r;
	}
	return hi;
}

float HenyeyGreenstein(float cosTheta, float g)
{
	const float g2 = g * g;
	return (1.0 - g2) / (4.0 * Math::PI * pow(max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4), 1.5));
}

/** The middle tier where no tile is resident: the loaded landscape, bilinear, its share fog may form on and its share water. */
float LandGround(float2 xy, out float forming, out float water)
{
	return LandHeight(LandMap, LandCell, xy, forming, water);
}

/** A ground texel (top height, flags, lower height, flags), or NO_GROUND where its tile is not resident yet. */
float4 Texel(int2 texel)
{
	const int2 tile = texel >> 7;
	const int4 slot = SlotTiles[(tile.y & (TILE_SLOTS - 1)) * TILE_SLOTS + (tile.x & (TILE_SLOTS - 1))];
	if (any(tile < TileMin) || any(tile >= TileMin + TILE_SLOTS) || slot.z == 0 || any(slot.xy != tile))
		return float4(NO_GROUND, 0.0, NO_GROUND, 0.0);
	return GroundTiles.Load(int3(texel & (TILE_SLOTS * 128 - 1), 0));
}

/** Of a texel's levels, the one under height z: its floor under an overhang when z is below the top's (D195). */
float2 LevelUnder(float4 g, float z)
{
	return g.z > NO_GROUND && z < g.x - 0.5 * LEVEL_STEP ? g.zw : g.xy;
}

/** Of a texel's levels, the one whose height is nearest a reference. */
float2 LevelNearest(float4 g, float reference)
{
	return g.z > NO_GROUND && abs(g.z - reference) < abs(g.x - reference) ? g.zw : g.xy;
}

/**
 * Ground under a position at height z: the level under it of the nearest texel, bilinear over the four nearest texels'
 * levels nearest that (those a level away left out: no slope hung across a ledge). forming: their share fog may form on;
 * carries: their share neither rock nor steep (an 8-unit map cannot follow a rock's face: fog drawn on it flickers in
 * and out of the mesh); ceiling: the overhang's underside over the floor under it (very high in the open). The loaded
 * landscape where no tile is resident.
 */
float Ground(float3 position, out float forming, out float carries, out float ceiling)
{
	const float2 t = position.xy / TILE_TEXEL - 0.5;
	const int2 base = int2(floor(t));
	const float2 f = t - float2(base);
	const float4 nearestTexel = Texel(int2(round(t)));
	const float reference = LevelUnder(nearestTexel, position.z).x;
	const bool underOverhang = nearestTexel.z > NO_GROUND && reference == nearestTexel.z;
	ceiling = underOverhang ? nearestTexel.z + floor(nearestTexel.w / GAP_SCALE) : 1e30;
	float height = 0.0, weights = 0.0, form = 0.0, carry = 0.0;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		const float2 g = LevelNearest(Texel(base + offset), reference);
		const float w = (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y) * (abs(g.x - reference) < LEVEL_STEP ? 1.0 : 0.0);
		height += g.x * w;
		form += ((uint(g.y) & TILE_MAY_FORM) ? 1.0 : 0.0) * w;
		carry += ((uint(g.y) & (TILE_ROCK | TILE_STEEP | (SharedData::InInterior ? TILE_WATER : 0u))) ? 0.0 : 1.0) * w;  // 5j: over water outdoors
		weights += w;
	}
	const bool resident = nearestTexel.x > NO_GROUND;
	float landForming = 0.0, landWater = 0.0;
	const float land = resident ? NO_GROUND : LandGround(position.xy, landForming, landWater);
	forming = resident ? form / max(weights, 1e-4) : landForming;
	carries = resident ? carry / max(weights, 1e-4) : landForming + landWater;
	return !resident ? land : weights > 1e-4 ? height / weights :
	                                           reference;
}

/** The fog top map (TOP passes): texels of TOP_TEXEL, TOP_TEXELS a side round the land map's centre cell, TOP_MIPS max mips. */
static const float TOP_TEXEL = 64.0;
/** 5l13: the sun's height (its direction's z) from which it dries the fog fully; lower, less (dawn and dusk). */
static const float SUN_DRY_HEIGHT = 0.4;
static const int TOP_TEXELS = 512;
static const uint TOP_MIPS = 7;
static const float TOP_NONE = -1.0e30;
/** Probes along a ray for its band's top. */
static const uint TOP_PROBES = 8;

/** World texel of the top map's window's south-west corner. */
int2 TopMin()
{
	const int perCell = int(LAND_CELL / TOP_TEXEL);
	// Indoors there is no landscape cell (item 9: LandCell is a far-off sentinel): round the camera's
	const int2 centre = SharedData::InInterior ? int2(floor(FrameBuffer::CameraPosAdjust.xy / LAND_CELL)) : LandCell;
	return centre * perCell + perCell / 2 - TOP_TEXELS / 2;
}

/** The fog's highest top over the mip texel holding xy. */
float FogTopAt(float2 xy, uint level)
{
	const int2 texel = int2(floor(xy / TOP_TEXEL)) >> level;
	return FogTop.Load(int3(texel & ((TOP_TEXELS >> level) - 1), level));
}

float Banks(float2 xy);

/** Sun and sky visibility in one float (DrawB.w): 8 bits each, exact in a float's mantissa. */
float PackLight(float2 light)
{
	const float2 q = round(saturate(light) * 255.0);
	return q.x * 256.0 + q.y;
}

float2 UnpackLight(float packed)
{
	const float sun = floor(packed / 256.0);
	return float2(sun, packed - sun * 256.0) / 255.0;
}

/**
 * The fog over ground of the given height (x depth, yz velocity, w churn): the column (bilinear) of each nearest cell's
 * level whose floor is that ground's (D195; cells a level away left out), handing over to the settled depth at the grid's
 * edge. o_light: its sun and sky visibility (TOP 3's), likewise.
 */
float4 FogColumn(float2 xy, float ground, float forming, out float2 o_light, out float3 o_local)
{
	const float2 c = xy / CellSize - 0.5;
	const float2 logical = c - float2(GridMin);
	const float fromEdge = min(min(logical.x, logical.y), min(float(Resolution) - 1.0 - logical.x, float(Resolution) - 1.0 - logical.y));
	const float3 farLight = LightFar.SampleLevel(WrapSampler, xy / (TOP_TEXEL * TOP_TEXELS), 0).xyz;
	const float settled = FarDepth * forming * farLight.z * Banks(xy) * (AnyYoung != 0 ? Grown(xy) : 1.0);  // 5g: grown out of new ground
	o_light = farLight.xy;
	o_local = 0.0;
	if (fromEdge < 0.0)
		return float4(settled, 0.0, 0.0, 0.0);
	const int2 base = int2(floor(c));
	const float2 f = c - float2(base);
	const uint mask = Resolution - 1;
	float4 column = 0.0;
	float2 light = 0.0;
	float3 local = 0.0;
	float weights = 0.0;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		const uint2 texel = uint2(base + offset) & mask;
		const float4 top = Bed[uint3(texel, 0)], lower = Bed[uint3(texel, 1)];
		// A cell's bed is the highest floor under it, so it may stand up to a level over this ground
		const uint level = lower.z != 2.0 && abs(lower.x - ground) < abs(top.x - ground) ? 1 : 0;
		const float floorHeight = level == 1 ? lower.x : top.x;
		const float w = (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y) * (floorHeight - ground < LEVEL_STEP && ground - floorHeight < LEVEL_STEP ? 1.0 : 0.0);
		column += Column[uint3(texel, level)] * w;
		light += UnpackLight(DrawB[uint3(texel, level)].w) * w;
		[branch] if (ReadsCellLight())
			local += CellLight[uint3(texel, level)] * w;
		weights += w;
	}
	const float4 simulated = weights > 1e-4 ? column / weights : 0.0;
	const float edge = saturate(fromEdge / EDGE_BAND);
	o_light = lerp(farLight, weights > 1e-4 ? light / weights : farLight, edge);
	// No local light in the settled fog past the grid
	o_local = weights > 1e-4 ? local / weights * edge : 0.0;
	return float4(lerp(settled, simulated.x, edge), simulated.yzw * edge);
}

/** The stir's window (FogCommon.hlsli SWIRL_CELLS): cells a side, and the band at its edge the carry fades out over. */
static const float SWIRL_CELLS = 128.0;
static const float CARRY_FADE = 8.0;

/** How far the stir has carried the fog here (9a): its noise is sampled that far back, so the clumps wind into curls. */
float2 CarriedOffset(float2 xy)
{
	const float2 fromMiddle = abs(xy / CellSize - (float2(GridMin) + 0.5 * Resolution));
	const float fade = saturate((0.5 * SWIRL_CELLS - 4.0 - max(fromMiddle.x, fromMiddle.y)) / CARRY_FADE);
	return fade > 0.0 ? Carry.SampleLevel(WrapSampler, xy / (CellSize * SWIRL_CELLS), 0) * fade : 0.0;
}

/** Noise 0 to 1 at a position, carried by the fog's flow (faster up in the layer: a_up, 0 bottom to 1 top): two phases
 * half a period apart, cross-faded so no restart shows, at the same contrast through the fade. */
/** 4y3: how fast the velocity changes per unit length over the cell's four texels (indoors; 0 where unknown), set by CellFog. */
static float flowGradient = 0.0;
float FlowNoise(float3 position, float2 velocity, float a_up)
{
	const float speed = length(velocity);
	const float2 flow = velocity * NoiseFlow * min(1.0, MAX_FLOW / max(speed * NoiseFlow, 1e-3)) * FLOW_PERIOD * lerp(SHEAR.x, SHEAR.y, a_up) * min(1.0, 0.5 / max(flowGradient * NoiseFlow * FLOW_PERIOD * SHEAR.y, 1e-6));
	const float time = SharedData::Timer / FLOW_PERIOD;
	const float phaseA = frac(time), phaseB = frac(time + 0.5);
	const float3 span = float3(NOISE_SPAN, NOISE_SPAN, NOISE_SPAN_UP);
	const float3 p = (position - float3(0.0, 0.0, SharedData::Timer * RISE)) / span;
	const float3 a = p - float3(flow * phaseA, 0.0) / span;
	const float3 b = p - float3(flow * phaseB, 0.0) / span;
#if defined(NOISE_ONE_FETCH)
	// 5f4: both octaves baked in the texture at t10 (the detail at twice the clumps' scale): a fetch a phase
	const float noiseA = ClumpNoise.SampleLevel(WrapSampler, a, 0);
	const float noiseB = ClumpNoise.SampleLevel(WrapSampler, b, 0);
#else
	// Clumps at the noise's span, detail at a fifth of it
	const float noiseA = ClumpNoise.SampleLevel(WrapSampler, a, 0) * 0.6 + Noise.SampleLevel(WrapSampler, a * 2.3 + 0.13, 0) * 0.4;
	const float noiseB = ClumpNoise.SampleLevel(WrapSampler, b, 0) * 0.6 + Noise.SampleLevel(WrapSampler, b * 2.3 + 0.13, 0) * 0.4;
#endif
	// The blend divided by its own spread (the phases are the pattern half a flow apart): the same contrast through the fade,
	// or every clump and wisp flattens at once twice a period
	const float w = abs(phaseA * 2.0 - 1.0);
	const float rho = exp(-0.5 * length(flow) / NOISE_DECORRELATION);
	return NOISE_MEAN + (lerp(noiseA, noiseB, w) - NOISE_MEAN) * rsqrt(w * w + (1.0 - w) * (1.0 - w) + 2.0 * w * (1.0 - w) * rho);
}

/** Banks: where the fog lies thicker or thinner over hundreds of metres, drifting slowly. */
float Banks(float2 xy)
{
	return lerp(BANK_RANGE.x, BANK_RANGE.y, BankNoise.SampleLevel(WrapSampler, (xy + SharedData::Timer * BANK_DRIFT) / BANK_SPAN, 0));
}

/** How much of the fog at a position is left by what stands in it (the contact map): 0 inside, 1 clear of it. 4x4: bilinear
 * over the four nearest texels, so a leg cuts a round hole that moves smoothly (R32_UINT has no Gather: four Loads, and the
 * lows only next to a contact; texels past the map load 0, no cut). */
float Uncut(float3 position)
{
	const float2 t = position.xy / ContactCell - 0.5 - float2(ContactMin);
	const int2 base = int2(floor(t));
	if (any(base < -1) || any(base >= int(ContactResolution)))
		return 1.0;
	const uint4 high = uint4(ContactHigh[base], ContactHigh[base + int2(1, 0)], ContactHigh[base + int2(0, 1)], ContactHigh[base + int2(1, 1)]);
	[branch] if (all(high == 0)) return 1.0;
	const uint4 low = uint4(ContactLow[base], ContactLow[base + int2(1, 0)], ContactLow[base + int2(0, 1)], ContactLow[base + int2(1, 1)]);
	const float4 bottom = float4(low) / 16.0 - 131072.0, top = float4(high) / 16.0 - 131072.0;
	const float4 cut = low <= high ? smoothstep(-CONTACT_SOFTNESS, 0.0, position.z - bottom) * (1.0 - smoothstep(0.0, CONTACT_SOFTNESS, position.z - top)) : 0.0;
	const float2 f = t - float2(base);
	return 1.0 - dot(cut, float4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y));
}

/** The surface a ray ends on, and how far its ground map is off there (the landscape is drawn as triangles, sampled
 * bilinearly): samples near the end take the surface's height (GROUND_FIX). */
static float3 rayEndPoint = 0.0;
static float groundError = 0.0;

/** Inside the grid the fog reaches down to the geometry, but at most this far under its layer's bottom, fading out: treads
 * under the stairs' ramp keep it, a drop's face does not get a curtain of it. 5d2: a stair's rise (indoors the floor is
 * the navmesh's ramp there; BFB01's risers, measured: mostly 18 to 24 u). */
static const float INDOOR_BELOW = 22.0;
/** 5k1: only a ray going down can see a tread's top, so only it takes fog under the layer's bottom (climbing, it would be
 * the air under the treads, seen from below). Set per ray by FogOverRay. */
static bool rayDown = true;

/** A mean floor this low: the level has none there. */
static const float NO_FLOOR = -1.0e6;
/** 5f1: the gap test's bounds kept this far inside, so float rounding never lets it stop a sample CellFog would not. */
static const float GAP_MARGIN = 1.0;

/**
 * 2b: the highest fog top a sample can find where it blends the cells at a_blend and one on (CellFog's 2 x 2), on
 * either level: FogAt gives no fog over the blended floor plus the blended depth times FLUFF_REACH, and a blend never
 * rises over its highest part (5a4: inside the grid no ground fix lifts it). y: under it one of the cells' lower level
 * can be the floor under a sample (its upper floor stands over the sample, or it has none). 5f1, the gap: under z no
 * upper floor votes (the lowest less half a level), so only lower levels can, and over w no lower level's fog reaches.
 */
float4 CellTopOf(uint2 a_blend)
{
	float4 top = float4(-1.0e30, -1.0e30, 1.0e30, -1.0e30);
	[unroll] for (uint k = 0; k < 8; k++)
	{
		const float4 a = DrawA[uint3((a_blend + uint2(k & 1, (k >> 1) & 1)) & (Resolution - 1), k >> 2)];
		if (a.x > NO_FLOOR) {
			top.x = max(top.x, a.x + a.y * FLUFF_REACH);
			if (k < 4)
				top.z = min(top.z, a.x - 0.5 * LEVEL_STEP - GAP_MARGIN);
			else
				top.w = max(top.w, a.x + a.y * FLUFF_REACH + GAP_MARGIN);
		}
	}
	[unroll] for (uint n = 0; n < 4; n++)
	{
		const uint2 texel = (a_blend + uint2(n & 1, n >> 1)) & (Resolution - 1);
		const float upperFloor = DrawA[uint3(texel, 0)].x;
		if (DrawA[uint3(texel, 1)].x > NO_FLOOR)
			top.y = max(top.y, upperFloor > NO_FLOOR ? upperFloor - 0.5 * LEVEL_STEP : 1.0e30);
	}
	return top;
}

/** 5e3: a cell's highest fog top on either level where it holds fog (FogAt draws none at a depth of 0.5 or less), for
 * TOP 0. Fog a sample finds blending cells lies under one of their tops plus LEVEL_STEP (CellFog keeps the floors
 * within a level of the highest). */
float CellFogTopOf(uint2 a_texel)
{
	float top = TOP_NONE;
	[unroll] for (uint level = 0; level < 2; level++)
	{
		const float4 a = DrawA[uint3(a_texel, level)];
		if (a.x > NO_FLOOR && a.y > 0.5)
			top = max(top, a.x + a.y * FLUFF_REACH);
	}
	return top;
}

/** 5a4: past the grid's edge band, where the march reads the cells. */
bool InsideGrid(float2 xy)
{
	const float2 logical = xy / CellSize - 0.5 - float2(GridMin);
	return min(min(logical.x, logical.y), min(float(Resolution) - 1.0 - logical.x, float(Resolution) - 1.0 - logical.y)) >= EDGE_BAND;
}

#if defined(CELL_TOP_CHECK)
/** 2b's proof, for a replay: the bound worked out in place, nothing dropped, and the samples with fog over it counted
 * into the output's red (0 everywhere, or the bound is wrong). */
static bool overCellTop = false;
static float fogOverCellTop = 0.0;
#endif

/** 5l12: the share of the 2 x 2 cells round the last CellFog sample with no floor at or under it (a wall, a rock: they
 * have no vote), 0 in the open and past the grid's interior. */
static float cellWall = 0.0;

/**
 * Inside the grid (past its edge band): the fog at a position from the cells (item 4), each cell's floor under it, and
 * their floors, fog and light bilinear (5a4). Returns the column as FogColumn; false in o_inside past the interior (the
 * exact path is used there).
 */
float4 CellFog(float3 position, out bool o_inside, out float o_ground, out float o_carries, out float o_ceiling, out float2 o_light, out float3 o_local, out float o_settled)
{
	o_settled = 0.0;
	flowGradient = 0.0;
	cellWall = 0.0;
	o_local = 0.0;
	o_ground = NO_GROUND;
	o_carries = 0.0;
	o_ceiling = 1e30;
	o_light = 1.0;
	const float2 c = position.xy / CellSize - 0.5;
	o_inside = InsideGrid(position.xy);
#if defined(CELL_TOP_CHECK)
	overCellTop = false;
#endif
	if (!o_inside)
		return 0.0;
	// 2b: over the cells' highest top there is no fog, and nothing else is read
	const uint2 blend = uint2(int2(floor(c))) & (Resolution - 1);
#if defined(CELL_TOP_CHECK)
	overCellTop = position.z > CellTopOf(blend).x;
#else
	// 5f1: nor in the gap between a lower level's fog and the floors over it
	const float4 cellTop = CellTop[blend];
	if (position.z > cellTop.x || (position.z < cellTop.z && position.z > cellTop.w))
		return 0.0;
#endif
	// 5a4: one rule indoors and out. Each of the 2 x 2 cells answers from its floor under the sample: its upper level, or
	// its lower one under an overhang or a gallery (only under CellTop.y, so mostly four reads). A cell with no floor at or
	// under the sample (a wall, a rock) has no vote; one whose floor lies more than a level under the highest that votes (a
	// drop) votes no fog, so the fog thins toward a brink. Mean floors blend, so the layer climbs stairs; it is drawn down
	// to the geometry (FogAt), so no floor bounds it from below
	const int2 base = int2(floor(c));
	const float2 f = c - float2(base);
	const uint mask = Resolution - 1;
	const bool underUpper = position.z < CellTop[blend].y;
	const float slack = 0.5 * LEVEL_STEP;
	float4 as[4];
	uint3 texels[4];
	float shares[4];
	float highest = -1e30, reach = -1e30;
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const int2 offset = int2(k & 1, k >> 1);
		texels[k] = uint3(uint2(base + offset) & mask, 0);
		as[k] = DrawA[texels[k]];
		[branch] if (underUpper && !(as[k].x > NO_FLOOR && as[k].x <= position.z + slack))
		{
			texels[k].z = 1;
			as[k] = DrawA[texels[k]];
		}
		const bool votes = as[k].x > NO_FLOOR && as[k].x <= position.z + slack;
		shares[k] = votes ? (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y) : 0.0;
		highest = votes ? max(highest, as[k].x) : highest;
		reach = votes ? max(reach, as[k].x + as[k].y * FLUFF_REACH) : reach;
	}
	// No fog can reach this height: nothing more is read
	if (position.z > reach)
		return 0.0;
	if (SharedData::InInterior)
		flowGradient = 0.5 * (length(as[1].zw - as[0].zw + as[3].zw - as[2].zw) + length(as[2].zw - as[0].zw + as[3].zw - as[1].zw)) / CellSize;
	float total = 0.0, floorSum = 0.0;
	float4 column = 0.0, extra = 0.0;
	float3 local = 0.0;
	[unroll] for (uint k2 = 0; k2 < 4; k2++)
	{
		const float w = shares[k2];
		[branch] if (w > 0.0)
		{
			const float4 b = DrawB[texels[k2]];
			const float kept = as[k2].x >= highest - LEVEL_STEP ? 1.0 : 0.0;
			floorSum += lerp(highest, as[k2].x, kept) * w;
			column += float4(as[k2].y, as[k2].zw, b.x) * (w * kept);
			extra += float4(b.y, b.z * kept, UnpackLight(b.w)) * w;
			[branch] if (ReadsCellLight())
				local += CellLight[texels[k2]] * w;
			total += w;
		}
	}
	o_ground = floorSum / total;
	o_carries = extra.x / total;
	o_settled = extra.y / total;
	o_light = extra.zw / total;
	o_local = local / total;
	cellWall = 1.0 - total;
	return column / total;
}

/** Within this of the camera, world units (5n5: 30 m, fading out from RAIN_FADE of it; at 15 m, cut off, it showed a seam),
 * rain drops dent the fog (4f): this share of the ripples' drops, each this many times a ripple's size (at their size,
 * every drop, the dents were too many and too faint). */
static const float RAIN_REACH = 2100.0;
static const float RAIN_FADE = 0.75;
static const float RAIN_SHARE = 0.4;
/** A hole's size against a ripple's (its spread, from small to large), and how long it lasts, seconds (Wetness Effects'
 * ripples last 0.5 s: holes that short closed too fast). Fog's own, not Wetness Effects' settings. */
static const float2 RAIN_HOLE_SIZE = float2(1.0, 2.8);
static const float RAIN_HOLE_LIFE = 1.2;

/**
 * 4f: how much fog rain leaves at a position: a small hole over each live drop of Wetness Effects' rain, where and when
 * its ripples show (the same hash as its GetRainDrops: 4-unit squares, each with its own timer), growing with the ring
 * and closing as it fades. ground: the surface under it (the hash takes its height, as the ripples take theirs).
 */
float RainHoles(float3 position, float ground)
{
	const float rain = SharedData::wetnessEffectsSettings.Raining;
	const float away = distance(position, FrameBuffer::CameraPosAdjust.xyz);
	if (rain <= 0.0 || !SharedData::wetnessEffectsSettings.EnableRipples || away > RAIN_REACH)
		return 1.0;
	static const float UINT_TO_FLOAT = 1.0 / 4294967295.0;
	float2 gridUV = position.xy * SharedData::wetnessEffectsSettings.RaindropGridSizeRcp;
	const int2 grid = int2(floor(gridUV));
	gridUV -= float2(grid);
	float left = 1.0;
	[unroll] for (int i = -1; i <= 1; i++)
	{
		[unroll] for (int j = -1; j <= 1; j++)
		{
			const int2 gridCurr = grid + int2(i, j);
			const float tOffset = float(Random::iqint3(asuint(gridCurr))) * UINT_TO_FLOAT;
			const float now = SharedData::wetnessEffectsSettings.Time * SharedData::wetnessEffectsSettings.RaindropIntervalRcp + tOffset + ground * 0.001;
			// This interval's drop and the last one's: a hole outlives the interval its drop fell in
			[unroll] for (uint back = 0; back < 2; back++)
			{
				const uint timestep = uint(now) - back;
				const float age = (now - float(uint(now))) + float(back);  // Intervals since the drop fell
				const uint3 hash = Random::pcg3d(uint3(asuint(gridCurr), timestep));
				const float3 floatHash = float3(hash) * UINT_TO_FLOAT;
				const float holeT = age / max(RAIN_HOLE_LIFE * SharedData::wetnessEffectsSettings.RaindropIntervalRcp, 1e-3);  // age in intervals, life in seconds
				// No early outs: as branches in here they slowed the whole march, in dry weather too (measured)
				const bool live = floatHash.z < SharedData::wetnessEffectsSettings.RaindropChance && float((hash.x ^ hash.y) & 0xFFFF) / 65535.0 < RAIN_SHARE && holeT < 1.0;
				const float size = lerp(RAIN_HOLE_SIZE.x, RAIN_HOLE_SIZE.y, float(Random::iqint3(hash.yz)) * UINT_TO_FLOAT);
				// 4n: no wider than the 3 x 3 squares searched reach round its drop: a wider hole was cut off square there
				// (searching as far as the widest reaches, 7 x 7, cost 5 to 7 times as much per sample in rain)
				const float covered = 1.0 + min(min(floatHash.x, 1.0 - floatHash.x), min(floatHash.y, 1.0 - floatHash.y));
				const float radius = min(size * SharedData::wetnessEffectsSettings.RippleRadius * lerp(0.35, 1.0, saturate(holeT * 4.0)), covered);
				const float d = length(float2(i, j) + floatHash.xy - gridUV);
				left = live ? min(left, lerp(smoothstep(radius * 0.5, radius, d), 1.0, holeT * holeT)) : left;
			}
		}
	}
	return lerp(1.0, left, saturate(rain * 2.0) * (1.0 - smoothstep(RAIN_FADE * RAIN_REACH, RAIN_REACH, away)));
}

/** Fog extinction per world unit at a position, the depth of fog over it (its self-shadow), how high in the layer it lies
 * (0 bottom, 1 top), and its sun and sky visibility. */
float FogAt(float3 position, out float shading, out float upInLayer, out float2 o_light, out float3 o_local)
{
	shading = 1.0;
	upInLayer = 0.0;
	o_light = 1.0;
	o_local = 0.0;
	bool inside = false;
	float ground = NO_GROUND, carries = 0.0, ceiling = 1e30;
	float settled = 0.0;
	float4 column = CellFog(position, inside, ground, carries, ceiling, o_light, o_local, settled);
	if (!inside) {
		float forming = 0.0;
		ground = Ground(position, forming, carries, ceiling);
		settled = FarDepth * forming * LightFar.SampleLevel(WrapSampler, position.xy / (TOP_TEXEL * TOP_TEXELS), 0).z * (AnyYoung != 0 ? Grown(position.xy) : 1.0);
		const float height = position.z - ground - groundError * exp(-distance(position.xy, rayEndPoint.xy) / GROUND_FIX_REACH);
		if (ground <= NO_GROUND || height < 0.0 || height > MaxDepth * FLUFF_REACH)
			return 0.0;
		column = FogColumn(position.xy, ground, forming, o_light, o_local);
	}
	if (ground <= NO_GROUND)
		return 0.0;
	// Inside the grid the fog reaches down to the geometry (the rays stop there): under its layer's bottom counts as its
	// bottom (5a4: outdoors too)
	if (!inside)
		ground += groundError * exp(-distance(position.xy, rayEndPoint.xy) / GROUND_FIX_REACH);
	const float height = inside ? max(position.z - ground, 0.0) : position.z - ground;
	if (height < 0.0 || height > MaxDepth * FLUFF_REACH)
		return 0.0;
	const float below = inside ? (rayDown ? saturate(1.0 - (ground - position.z) / INDOOR_BELOW) : step(ground, position.z)) : 1.0;
	if (below <= 0.0)
		return 0.0;
	const float depth = column.x;
	if (depth <= 0.5 || height > depth * FLUFF_REACH)
		return 0.0;
	// The top: billowing more where the fog is deep, lifted where it churns
	const float noise = saturate((FlowNoise(position + float3(CarriedOffset(position.xy), 0.0), column.yz, saturate(height / depth)) - 0.5) * NoiseContrast + 0.5);
	const float puff = saturate(depth / MaxDepth);
	// Under an overhang, never into its underside
	const float billowTop = depth * (1.0 + BILLOW * puff * (smoothstep(TOP_NOISE.x, TOP_NOISE.y, noise) * 2.0 - 1.0));
	const float top = min(billowTop + depth * LIFT * saturate(column.w / LIFT_SPEED), ceiling - CEILING_MARGIN - ground);
	if (top <= 0.5)
		return 0.0;
	// Dense at the bottom, breaking into clumps toward the top; a few wisps stray over it
	const float up = saturate(height / max(top, 1.0));
	upInLayer = saturate(height / max(max(top, settled), 1.0));
	// 4x5: soft clump edges, over the same noise range
	const float clumps = lerp(1.0, smoothstep(0.6 / 2.2, 1.6 / 2.2, noise), CLUMPING * up);
	const float body = (1.0 - smoothstep(top * (1.0 - TOP_SOFTNESS), top, height)) * clumps * lerp(BOTTOM_DENSITY, TOP_DENSITY, smoothstep(0.0, 1.0, up));
	// 4m: the wisps fade out over the top's own height again, but are gone by the height the fog is cut at (FLUFF_REACH).
	// Written as a span, not as smoothstep's upper edge: that form made the whole march 7% slower (measured)
	const float wispSpan = min(top * WISP_REACH, depth * FLUFF_REACH - top);
	// 4x3: a squared onset (no kink at their edges) and a fade that thins at once over the top
	const float onset = saturate((noise - 0.62) * 3.3);
	const float fade = 1.0 - saturate((height - top) / wispSpan);
	const float wisps = WISP_DENSITY * (puff + saturate(column.w / LIFT_SPEED)) * onset * onset * fade * fade;
	// The fog's own depth over it, not the lifted top (lifted wisps and clumps are thin: counted whole, wakes went dark);
	// 4c: at least the undisturbed fog's (the settled depth), so a wake or stir is shaded as the fog round it, not lit up
	// 4x5: and the billow over the column, not the lift (stirred fog stays as lit, 4c)
	shading = max(max(min(depth, top), settled) - height, 0.0) + BILLOW_SHADE * max(min(billowTop, top) - max(height, depth), 0.0);
	const float fog = max(body, wisps) * carries;
	if (fog <= 0.0)
		return 0.0;
	// 5g: thin fog fades in over its first units (the early-outs at 0.5 stay, for the cost); 5l12: over EDGE_DEPTH of the open
	// layer's, so a pool's or a blob's free rim is less dense than its middle; not against a wall
	const float rim = lerp(smoothstep(0.5, max(EDGE_DEPTH * FarDepth, 2.0), depth), smoothstep(0.5, 2.0, depth), saturate(cellWall * WALL_RIM));
	return Density * fog * below * Uncut(position) * Banks(position.xy) * RainHoles(position, ground) * rim;
}

/** The sun reaching a point: Volumetric Shadows' shadow map, times the terrain's and the clouds' shadows (4i); 1 for
 * each that is not in. Camera-relative position. */
float SunVisibility(float3 positionCR)
{
	float detailed;
	const float shadow = HasSunShadow != 0 ? VolumetricShadows::GetVSMShadow2D(positionCR, detailed) : 1.0;
	return shadow * ShadowSampling::GetWorldShadow(positionCR, FrameBuffer::CameraPosAdjust.xyz);
}

/**
 * The sun reaching a camera-relative point by the game's own shadow cascades (actors in them, unlike Volumetric Shadows'
 * map), as Exponential Height Fog samples them; 1 past them.
 */
float SceneSunVisibility(float3 positionCR, float a_spread)
{
	// 5e1: indexed by what fxc cannot fold (always 0), so its loads stay in this branch: lifted, they were held through
	// both march loops in every scene (13% of the march)
	const DirectionalShadowLightData data = DirectionalShadowLights[positionCR.x < -1.0e30 ? 1 : 0];
	const float shadowDepth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(positionCR));
	if (shadowDepth >= data.EndSplitDistances.y)
		return 1.0;
	const uint cascade = shadowDepth > data.EndSplitDistances.x ? 1 : 0;
	const float3 positionLS = mul(data.ShadowProj[cascade], float4(positionCR + FrameBuffer::CameraPosAdjust.xyz, 1.0)).xyz;
	if (any(positionLS.xy < 0.0) || any(positionLS.xy > 1.0))
		return 1.0;
	uint width, height, slices;
	SunShadowMap.GetDimensions(positionCR.x < -1.0e30 ? 1 : 0, width, height, slices, slices);
	// The taps spread over a_spread world units (the march's step there), at least a texel: a sparse march's samples each
	// stand for their whole step, so a shadow's edge fades across it instead of striping (seen moving: TAA can't hide it)
	const float3 across = mul(data.ShadowProj[cascade], float4(positionCR + FrameBuffer::CameraPosAdjust.xyz + float3(a_spread, a_spread, 0.0), 1.0)).xyz;
	const float2 texel = max(1.0 / float2(max(width, 1u), max(height, 1u)), abs(across.xy - positionLS.xy) * 0.5);
	const float compare = positionLS.z - SCENE_SHADOW_BIAS;
	float shadow = 4.0 * SunShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy, cascade), compare);
	[unroll] for (uint k = 0; k < 4; k++)
	{
		const float2 offset = float2(k < 2 ? (k == 0 ? 1.0 : -1.0) : 0.0, k >= 2 ? (k == 2 ? 1.0 : -1.0) : 0.0) * texel;
		shadow += SunShadowMap.SampleCmpLevelZero(ShadowSampler, float3(positionLS.xy + offset, cascade), compare);
	}
	return shadow / 8.0;
}

/** The open sky a point sees (Skylighting's probes), 1 where they are not in. Camera-relative position. */
float SkyVisibility(float3 positionCR)
{
	if (HasSky == 0)
		return 1.0;
	return Skylighting::MixDiffuse(Skylighting::EvaluateVisibility(Skylighting::SampleNoBias(positionCR), Skylighting::GetFadeOutFactor(positionCR)));
}

/**
 * Marches the ray between two distances with count steps growing by a_growth from a_firstStep at the start (the far
 * end when a_fromEnd); a_sun and a_sky are the light per unit visibility (the phase and the albedo in), shaded per sample. Returns
 * in-scattered light (rgb) and transmittance (a); o_where: where along the stretch its fog scatters toward the eye, each
 * sample counted by the fog in front of it within the stretch (xyz the positions times their weights, w the weights).
 */
float4 MarchHalf(float3 camera, float3 direction, float from, float to, uint count, float a_firstStep, float a_growth, bool a_fromEnd, float jitter, float3 a_sun, float3 a_sky, out float4 o_where)
{
	o_where = 0.0;
	const float span = to - from;
	if (span <= 0.0)
		return float4(0.0, 0.0, 0.0, 1.0);
	float transmittance = 1.0;
	float3 inscattering = 0.0;
	float travelled = 0.0;
	float stepLength = a_firstStep;
	[loop] for (uint i = 0; i < count && travelled < span; i++)
	{
		// The last step always reaches the end, whatever the growth
		const float segment = i + 1 == count ? span - travelled : min(stepLength, span - travelled);
		const float along = travelled + segment * jitter;
		travelled += segment;
		stepLength *= a_growth;
		const float distance = a_fromEnd ? to - along : from + along;
		const float3 position = camera + direction * distance;
		float shading, upInLayer;
		float2 visibility;
		float3 local;
		const float extinction = FogAt(position, shading, upInLayer, visibility, local) * (1.0 - smoothstep(MaxDistance * (1.0 - DISTANCE_FADE), MaxDistance, distance));
		if (extinction <= 0.0)
			continue;
#if defined(CELL_TOP_CHECK)
		fogOverCellTop += overCellTop ? 1.0 : 0.0;
#endif
		const float stepTransmittance = exp(-extinction * segment);
		const float3 positionCR = position - FrameBuffer::CameraPosAdjust.xyz;
		// 4d: near the camera the shadow map itself, so actors' shadows show (the per-cell light is 16 units)
		const float near = 1.0 - smoothstep(NEAR_SHADOW * 0.8, NEAR_SHADOW, distance);
		if (near > 0.0 && HasSceneShadow != 0)
			visibility.x = lerp(visibility.x, min(visibility.x, SceneSunVisibility(positionCR, min(segment, SHADOW_SPREAD))), near);
		// Self-shadow: the sky dimmed by the fog straight above, the sun by the fog toward it along its slant
		const float above = Density * shading;
		const float sunShade = exp(-SUN_SELF_SHADING * above / max(SharedData::DirLightDirection.z, LOWEST_SUN));
		const float shade = exp(-SELF_SHADING * above);
		const float localShade = LOCAL_LEVEL * lerp(LOCAL_SHADE_FLOOR, 1.0, exp(-LOCAL_SELF_SHADING * above));
		// 4t: outdoors unlit fog already sits ~2.7x over the ground (frame 84688): its ambient gets no floor there
		const float skyShade = SharedData::InInterior ? lerp(SKY_SHADE_FLOOR.y, 1.0, shade) : shade;
		// 4l: Light Limit Fix's lights per cell and 4s's bounce, shaded from the column's top (4z2; 0 unless ReadsCellLight)
		const float3 light = a_sun * visibility.x * sunShade + a_sky * visibility.y * skyShade * lerp(1.0 - SHADOW_SKY, 1.0, visibility.x) * lerp(BOTTOM_LIGHT, TOP_LIGHT, upInLayer) + Albedo * local * localShade;
		const float3 scattered = (1.0 - stepTransmittance) * light;
		const float4 here = float4(positionCR, 1.0) * (1.0 - stepTransmittance);
		// Marching back to front, each step sits in front of everything marched so far
		inscattering = a_fromEnd ? inscattering * stepTransmittance + scattered : inscattering + transmittance * scattered;
		o_where = a_fromEnd ? o_where * stepTransmittance + here : o_where + transmittance * here;
		transmittance *= stepTransmittance;
	}
	return float4(inscattering, transmittance);
}

/** This pixel's landscape distance (LandscapeDepth), set before FogOverRay. */
static float landscapeDistance = 1e30;
/** How flat the landscape is at this pixel, 1 flat to 0 steeper than about 50 degrees (no ground fog on a cliff). */
static float landscapeFlat = 1.0;
/** 5l5: how level the scene's own surface is at this pixel, 1 level (water) to 0 tilted over about 10 degrees. */
static float sceneLevel = 0.0;

/**
 * The distant fog past the loaded landscape: a layer of Ground Thickness (in banks) on the surface the pixel shows, where
 * that surface lies on the LOD terrain (not water, not treetops or rock tops). One lookup, no march. Fades in as the near
 * fog fades out.
 */
float4 DistantFog(float depth, float3 direction, float surfaceDistance, float3 light)
{
	if (depth >= 1.0 || HasLod == 0)
		return float4(0.0, 0.0, 0.0, 1.0);
	const float distance = surfaceDistance;
	const float weight = smoothstep(MaxDistance * (1.0 - DISTANCE_FADE), MaxDistance, distance) * (1.0 - smoothstep(FarDistance * 0.85, FarDistance, distance));
	if (weight <= 0.0)
		return float4(0.0, 0.0, 0.0, 1.0);
	const float3 surface = FrameBuffer::CameraPosAdjust.xyz + direction * distance;
	// Landscape where the scene's depth is the landscape's own: trees and rocks stand in front, water lies over its bed
	const float tolerance = max(16.0, distance * 0.005);
	// 5l5: or level water over its bed (the near fog's water layer ends at MaxDistance: a lake's fog stopped at a line)
	const float water = smoothstep(tolerance, 2.0 * tolerance, landscapeDistance - distance) * sceneLevel;
	const float onGround = max((1.0 - smoothstep(tolerance, 2.0 * tolerance, abs(distance - landscapeDistance))) * landscapeFlat, water);
	const float2 detailAt = surface.xy / LOD_DETAIL_SPAN;
	const float detail = BankNoise.SampleLevel(WrapSampler, detailAt + SharedData::Timer * LOD_DETAIL_DRIFT / LOD_DETAIL_SPAN, 0) *
	                     BankNoise.SampleLevel(WrapSampler, detailAt.yx * 0.77 + SharedData::Timer * float2(-LOD_DETAIL_DRIFT.y, LOD_DETAIL_DRIFT.x) / LOD_DETAIL_SPAN, 0);
	const float thickness = FarDepth * FogShare(R_BASE) * Banks(surface.xy) * lerp(LOD_DETAIL_RANGE.x, LOD_DETAIL_RANGE.y, saturate(detail * 2.0));
	const float path = min(thickness / max(abs(direction.z), 0.02), LOD_PATH * thickness);
	const float transmittance = exp(-LOD_DENSITY * Density * path * weight * onGround);
	return float4((1.0 - transmittance) * light, transmittance);
}

/** The fog over one view ray to a surface (camera-relative), or to MaxDistance where depth is the sky. o_fogDistance: how
 * far along the ray its fog scatters toward the eye, by weight (4p); 0 where the ray crosses none. */
float4 FogOverRay(float depth, float2 uv, float2 pixel, out float o_fogDistance)
{
	o_fogDistance = 0.0;
	float4 positionCS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1));
	const float3 surface = positionCS.xyz / positionCS.w;
	const float surfaceDistance = length(surface);
	const float3 direction = surface / max(surfaceDistance, 1e-3);
	const float rayLength = min(depth >= 1.0 ? MaxDistance : surfaceDistance, MaxDistance);
	// 4x6: blue noise in space and time (the history resolves it with less speckle at opacity edges), IGN without it
	const float jitter = HasBlueNoise != 0 ? BlueNoiseTexture.Load(int3((uint2(pixel) & 127) + uint2(0, (SharedData::FrameCount & 63) * 128), 0)).x : Random::InterleavedGradientNoise(pixel, SharedData::FrameCount);

	// Light: the sun scattered toward the eye (forward and backward lobes), and the sky's average, through CS's colour helpers
	const float cosTheta = dot(direction, SharedData::DirLightDirection.xyz);
	float phase = lerp(HenyeyGreenstein(cosTheta, PHASE_FORWARD), HenyeyGreenstein(cosTheta, PHASE_BACKWARD), PHASE_BACK_SHARE) * 4.0 * Math::PI;
	// Indoors only with Interior Sun (9h): the cell's directional light is no sun otherwise
	float3 sunColour = Color::DirectionalLight(SharedData::DirLightColor.xyz) * (SharedData::HasDirectionalShadows ? 1.0 : 0.0);
	float sunShare = SUN_SHARE;
	if (HasVL != 0) {
		// 4e: as Volumetric Lighting scatters the sun (its phase, ISVolumetricLightingGenerateCS's; its colour; its strength)
		const float g = VLPhase.x;
		const float vlPhase = (1.0 - g * g) / max(1.0 + cosTheta * g, 1e-3);
		phase = lerp(phase, vlPhase, VLPhase.y);
		sunColour = lerp(sunColour, Color::DirectionalLight(VLColour) * Color::RGBToLuminance(sunColour) / max(Color::RGBToLuminance(Color::DirectionalLight(VLColour)), 1e-3), VLMix);
		sunShare += VL_SUN_SHARE * VLIntensity;
	}
	const float3 sunLight = Albedo * sunColour * phase * sunShare;
	const float3 sky = Color::Ambient(max(float3(SharedData::AmbientSHR.x, SharedData::AmbientSHG.x, SharedData::AmbientSHB.x), 0.0) * 0.886);
	// 4t: the ambient over the albedo's luma, so a place's tint does not cancel the ambient's hue
	const float3 skyLight = Albedo * sunColour * SUN_MULTIPLE + (SharedData::InInterior ? SKY_LEVEL : 1.0) * Color::RGBToLuminance(Albedo) * lerp(Color::RGBToLuminance(sky).xxx, sky, SharedData::InInterior ? SKY_SATURATION.x : SKY_SATURATION.y);
	const float3 light = sunLight + skyLight;

	// The LOD fog behind the simulated fog
	const float4 none = DistantFog(depth, direction, surfaceDistance, light);

	// Clip the ray to the band under the fog's highest top along it: probes on the mip whose texels span their spacing
	const float3 camera = FrameBuffer::CameraPosAdjust.xyz;
	const float3 endPoint = camera + direction * rayLength;
	// The landscape just over or under the ground map (its triangles against the map's texels): the map is that far off
	// there. Only on the landscape: on a log or rock near the ground it flipped texel by texel along their edges (combs).
	// 5a4: only for rays ending past the grid's interior (inside it the fog is drawn down to the geometry)
	rayEndPoint = endPoint;
	rayDown = direction.z < 0.0;
	groundError = 0.0;
	[branch] if (!InsideGrid(endPoint.xy))
	{
		float formingB, carriesB, ceilingB;
		const float endGround = Ground(endPoint + float3(0.0, 0.0, 1.0), formingB, carriesB, ceilingB);
		const bool onLandscape = HasLod == 0 || abs(surfaceDistance - landscapeDistance) < max(16.0, surfaceDistance * 0.005);
		groundError = depth < 1.0 && onLandscape && abs(endPoint.z - endGround) < GROUND_FIX ? endPoint.z - endGround : 0.0;
	}
	const float probeSpan = rayLength * length(direction.xy) / TOP_PROBES;
	const uint level = min(uint(ceil(log2(max(probeSpan / TOP_TEXEL, 1.0)))), TOP_MIPS - 1);
	float bandTop = TOP_NONE;
	[loop] for (uint p = 0; p <= TOP_PROBES; p++)
		bandTop = max(bandTop, FogTopAt(camera.xy + direction.xy * (rayLength * p / TOP_PROBES), level));
	if (rayLength <= 0.0 || bandTop <= TOP_NONE || min(camera.z, endPoint.z) > bandTop)
		return none;
	float rayStart = 0.0;
	float rayEnd = rayLength;
	if (camera.z > bandTop)
		rayStart = (camera.z - bandTop) / max(-direction.z, 1e-4);
	if (endPoint.z > bandTop)
		rayEnd = (bandTop - camera.z) / max(direction.z, 1e-4);
	rayStart = clamp(rayStart, 0.0, rayLength);
	rayEnd = clamp(rayEnd, 0.0, rayLength);
	if (rayEnd <= rayStart)
		return none;
	const float span = rayEnd - rayStart;

	// Both ends can be in the fog (camera and hit ground), so each half marches from its own end with fine first steps
	const float middle = rayStart + 0.5 * span;
	// At least 2 a half: StepGrowth needs 2
	// 4y2: twice the steps where last frame's fog was partial (its top and edges): there one sample a clump speckles
	const float lastClear = HasHistory != 0 ? FogHistory[uint2(pixel)].a : 1.0;
	const uint stepCap = MARCH_STEPS(max(StepCount / 2, 2u)) * (lastClear > 0.1 && lastClear < 0.95 ? 2u : 1u);
	const uint count = clamp(uint(ceil(0.5 * span / STEP_SPAN)), 2u, stepCap);
	// Both halves are as long and take as many steps: one growth for both (20 bisection steps)
	const float firstStep = min(FIRST_STEP, (middle - rayStart) / count);
	const float growth = StepGrowth((middle - rayStart) / firstStep, count);
	float4 whereNear, whereFar;
	const float4 nearHalf = MarchHalf(camera, direction, rayStart, middle, count, firstStep, growth, false, jitter, sunLight, skyLight, whereNear);
	const float4 farHalf = MarchHalf(camera, direction, middle, rayEnd, count, firstStep, growth, true, jitter, sunLight, skyLight, whereFar);
	float4 near = float4(nearHalf.rgb + nearHalf.a * farHalf.rgb, nearHalf.a * farHalf.a);
	// 4o: the far half's fog shows through the near half's
	const float4 where = whereNear + nearHalf.a * whereFar;
	o_fogDistance = where.w > 1e-4 ? length(where.xyz / where.w) : 0.0;
	return float4(near.rgb + near.a * none.rgb, near.a * none.a);
}

/** Distance from the camera to a pixel's surface (FarDistance for the sky), as the composite reads it. */
float SurfaceDistance(float depth, float2 uv)
{
	float4 positionCS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1));
	return depth >= 1.0 ? FarDistance : min(length(positionCS.xyz / positionCS.w), FarDistance);
}

#if MARCH_SPLIT == 4
/** 5f5: the quarter of the half-resolution texels marched this frame, in turn: its offset in each 2 x 2. */
uint2 QuarterOffset()
{
	const uint k = SharedData::FrameCount & 3;
	return uint2(k == 1 || k == 2 ? 1 : 0, k == 1 || k == 3 ? 1 : 0);
}
#endif

#if defined(TOP)
// The fog top map, for the rays' bounds. TOP 0: each texel's highest fog top: the simulated fog over its cells' beds, and
// where the settled fog may lie (in the grid's edge band and past it), the highest ground plus the settled fog's deepest;
// over that, the most the ground map and the ray's end may shift it. TOP 1: dilated a texel (the march's bilinear reach
// into the neighbours). TOP 2: one max mip from the one before, a texel of it wider on every side (2d). TOP 3: the light (sun and sky visibility) once per cell
// and level at the fog's mid-height, and past the grid once per TOP_TEXEL at the settled fog's; the march reads it. 4l:
// with Light Limit Fix on All, its lights per cell and level too; 4s: and Screen Space GI's bounce. TOP 4 (2b): the cells' highest fog top, from TOP 3's.
#	if TOP < 3
RWTexture2D<float> TopOut : register(u0);
Texture2D<float> TopIn : register(t16);  // TOP 0: CellFogTopOf per cell (5e3, TOP 4); else the map before
#	endif

#	if TOP == 0
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint(TOP_TEXELS)))
		return;
	const int2 topMin = TopMin();
	const int2 world = topMin + ((int2(id.xy) - topMin) & (TOP_TEXELS - 1));
	const float2 lo = float2(world) * TOP_TEXEL, hi = lo + TOP_TEXEL;
	const float2 off = max(max(lo - FrameBuffer::CameraPosAdjust.xy, FrameBuffer::CameraPosAdjust.xy - hi), 0.0);
	if (length(off) > MaxDistance) {
		TopOut[id.xy] = TOP_NONE;
		return;
	}
	float top = TOP_NONE;
	const int2 cell0 = int2(floor(lo / CellSize)), cell1 = int2(floor((hi - 0.01) / CellSize));
	// Wholly inside the edge band (FogColumn's fromEdge), only the simulated fog lies here
	const int edge = int(EDGE_BAND) + 1;
	const bool band = any(cell0 < GridMin + edge) || any(cell1 > GridMin + int(Resolution) - 1 - edge);
	[loop] for (int y = max(cell0.y, GridMin.y); y <= min(cell1.y, GridMin.y + int(Resolution) - 1); y++)
	{
		[loop] for (int x = max(cell0.x, GridMin.x); x <= min(cell1.x, GridMin.x + int(Resolution) - 1); x++)
		{
			const uint2 texel = uint2(int2(x, y)) & (Resolution - 1);
			// 5e3: the cells' own fog tops, from what the march reads; the beds' too where the exact path reads them
			top = max(top, TopIn[texel]);
			[branch] if (band)
			{
				[unroll] for (uint level = 0; level < 2; level++)
				{
					const float4 bed = Bed[uint3(texel, level)];
					const float depth = Column[uint3(texel, level)].x;
					if (bed.z != 2.0 && depth > 0.5)
						top = max(top, bed.x + depth * FLUFF_REACH);
				}
			}
		}
	}
	if (band) {
		// A texel lies in one ground tile
		float ground = TOP_NONE;
		const int2 tile = world >> 4;
		const int4 slot = SlotTiles[(tile.y & (TILE_SLOTS - 1)) * TILE_SLOTS + (tile.x & (TILE_SLOTS - 1))];
		const bool missing = any(tile < TileMin) || any(tile >= TileMin + TILE_SLOTS) || slot.z == 0 || any(slot.xy != tile);
		if (!missing)
			ground = GroundMax.Load(int3(world & (TILE_SLOTS * 16 - 1), 0));
		if (missing && all(abs(int2(floor(lo / LAND_CELL)) - LandCell) <= LAND_REACH)) {
			const int2 l0 = int2(floor(lo / LAND_TEXEL)), l1 = int2(floor((hi - 0.01) / LAND_TEXEL));
			[loop] for (int ly = l0.y; ly <= l1.y; ly++)
			{
				[loop] for (int lx = l0.x; lx <= l1.x; lx++)
					ground = max(ground, LandMap.Load(int3(int2(lx, ly) & (LAND_TEXELS - 1), 0)).x);
			}
		}
		if (ground > NO_GROUND)
			top = max(top, ground + FarDepth * BANK_RANGE.y * FLUFF_REACH);
	}
	TopOut[id.xy] = top > TOP_NONE ? top + LEVEL_STEP + GROUND_FIX : TOP_NONE;
}
#	elif TOP == 1
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= uint(TOP_TEXELS)))
		return;
	float top = TOP_NONE;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
			top = max(top, TopIn[uint2(int2(id.xy) + int2(x, y)) & (TOP_TEXELS - 1)]);
	}
	TopOut[id.xy] = top;
}
#	elif TOP == 2
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	uint width, height;
	TopOut.GetDimensions(width, height);
	if (any(id.xy >= width))
		return;
	// 2d: its own four texels of the mip before and one more on every side (toroidal). A texel then holds every top within
	// its own width of any point in it, so a ray's probes, at most a texel apart, miss nothing between them (with its own
	// four alone, a ray crossing texels diagonally passed through the corner of one no probe read)
	float top = TOP_NONE;
	[unroll] for (int y = -1; y <= 2; y++)
	{
		[unroll] for (int x = -1; x <= 2; x++)
			top = max(top, TopIn[uint2(int2(id.xy) * 2 + int2(x, y)) & (2 * width - 1)]);
	}
	TopOut[id.xy] = top;
}
#	elif TOP == 4
RWTexture2D<float4> CellTopOut : register(u0);
RWTexture2D<float> CellFogTopOut : register(u1);  // 5e3: TOP 0's input

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= Resolution))
		return;
	CellTopOut[id.xy] = CellTopOf(id.xy);
	CellFogTopOut[id.xy] = CellFogTopOf(id.xy);
}
#	else
RWTexture2DArray<float4> DrawAOut : register(u0);
RWTexture2D<float4> LightFarOut : register(u1);
RWTexture2DArray<float4> DrawBOut : register(u2);

#		if defined(LIGHT_LIMIT_FIX)
// 4l: Light Limit Fix's lights that reach the grid (FluidFieldGroundFog::PickCellLights: world positions, nearest the player
// first, only those whose shadow is bound), shadowed as Exponential Height Fog's volumetric fog shadows them
#			include "LightLimitFix/LightLimitFix.hlsli"
StructuredBuffer<LightLimitFix::Light> CellLights : register(t29);
Texture2DArray<float> EngineLocalShadowMaps : register(t27);
cbuffer EngineLocalShadowCB : register(b1)
{
	LightLimitFix::LocalShadowData EngineLocalShadows[4];
};

/** A light's shadow at a camera-relative point (Exponential Height Fog's SampleLocalLightShadow; a fixed PCF rotation). */
float CellLightShadow(LightLimitFix::Light light, float3 positionCR, float3 towardLight)
{
	float shadow = 1.0;
	[branch] if (light.lightFlags & LightLimitFix::LightFlags::LocalShadow)
		shadow = LightLimitFix::GetLocalShadow(LinearSampler, light.localShadowIndex, positionCR, FrameBuffer::CameraPosAdjust.xyz, towardLight, false, 0.5);
	else if (light.lightFlags & LightLimitFix::LightFlags::Shadow)
	{
		const LightLimitFix::LocalShadowData data = EngineLocalShadows[light.shadowLightIndex];
		shadow = data.Params.y > 0.0 ? LightLimitFix::GetLocalShadow(EngineLocalShadowMaps, LinearSampler, data, (uint)data.Params2.z, positionCR, FrameBuffer::CameraPosAdjust.xyz, towardLight, false, 0.5, data.Params2.w, 1u, 0.0) : 0.0;
	}
	return shadow;
}

/** 5c3: lights with no shadow map, of the nearest OCCLUDED_LIGHTS (CellLights is sorted nearest first), are occluded by
 * the beds on the way: up to OCCLUDE_STEPS samples a cell and a half apart between the cell's light point and the light,
 * OCCLUDE_CLEAR world units at both ends left out (the cell itself; a torch on a wall stands in its closed cells). */
static const uint OCCLUDED_LIGHTS = 8;
static const uint OCCLUDE_STEPS = 32;
static const float OCCLUDE_CLEAR = 24.0;
static const float OCCLUDE_SOFTNESS = 8.0;

/** The share of a light the beds let through from a world point to it: a sample in a closed cell takes it; under the
 * cell's floor (but not in its lower level's gap, floor to ceiling) or over its ceiling it takes it as it goes in, over
 * OCCLUDE_SOFTNESS. */
float BedOcclusion(float3 world, float3 lightPosition)
{
	const float3 d = lightPosition - world;
	const float len = length(d);
	const float clear = OCCLUDE_CLEAR / max(len, 1e-3);
	if (clear >= 0.5)
		return 1.0;
	const uint steps = clamp(uint(ceil((len - 2.0 * OCCLUDE_CLEAR) / (1.5 * CellSize))), 1u, OCCLUDE_STEPS);
	float open = 1.0;
	[loop] for (uint s = 0; s < steps && open > 0.0; s++)
	{
		const float3 p = world + d * lerp(clear, 1.0 - clear, (s + 0.5) / steps);
		const int2 c = int2(floor(p.xy / CellSize));
		if (any(c < GridMin) || any(c >= GridMin + int(Resolution)))
			continue;
		const uint2 t = uint2(c) & (Resolution - 1);
		const float4 top = Bed[uint3(t, 0)];
		[branch] if (top.z == 2.0)
		{
			open = 0.0;
			break;
		}
		float under = top.x - p.z;
		[branch] if (under > 0.0)
		{
			const float4 lower = Bed[uint3(t, 1)];
			if (lower.z != 2.0 && p.z > lower.x && p.z < lower.w)
				under = 0.0;
		}
		open *= 1.0 - smoothstep(0.0, OCCLUDE_SOFTNESS, max(under, p.z - top.w));
	}
	return open;
}

/** The cell lights at a world point: LLF's attenuation and fade, shadowed (5c3: by the beds where they have no shadow map),
 * times CELL_LIGHT_STRENGTH. */
float3 CellLocalLight(float3 world)
{
	const float3 positionCR = world - FrameBuffer::CameraPosAdjust.xyz;
	float3 sum = 0.0;
	[loop] for (uint i = 0; i < LightCount; i++)
	{
		const LightLimitFix::Light light = CellLights[i];
		const float3 toLight = light.positionWS.xyz - world;
		const float distanceSqr = dot(toLight, toLight);
		// Nothing past its radius (lightning's: its 0.1 lux reach)
		if (distanceSqr >= light.radius * light.radius || distanceSqr < 1e-6)
			continue;
		const float distance = sqrt(distanceSqr);
		// As EHF biases its froxels: no singular bright cell next to an inverse-square light
		const bool inverseSquare = (light.lightFlags & LightLimitFix::LightFlags::InverseSquare) != 0;
		const float attenuation = LightLimitFix::GetAttenuation(inverseSquare ? max(distance, 0.5 * CellSize) : distance, light);
		if (attenuation < 1e-5)
			continue;
		float shadow = 1.0;
		[branch] if (light.lightFlags & (LightLimitFix::LightFlags::LocalShadow | LightLimitFix::LightFlags::Shadow))
			shadow = CellLightShadow(light, positionCR, toLight / distance);
		else if (i < OCCLUDED_LIGHTS)
			shadow = BedOcclusion(world, light.positionWS.xyz);
		sum += Color::PointLight(light.color) * attenuation * light.fade * shadow;
	}
	return sum * CELL_LIGHT_STRENGTH;
}
#		endif

#		if defined(SCREEN_SPACE_GI)
// 4s: Screen Space GI's buffers, this frame's, the main view's: its lit diffuse scene before the composite with mips (at
// its own resolution, top-left of a full-size texture), its view depth with mips, its indirect light (full resolution)
Texture2D<float3> GIRadiance : register(t31);
Texture2D<float> GIDepth : register(t32);
Texture2D<float4> GIIlY : register(t33);
Texture2D<float2> GIIlCoCg : register(t34);
Texture2D<float3> GIMasks : register(t38);  // Deferred's Masks: .z the YCoCg luma of the ambient in each pixel's diffuse

/** SSGI's indirect light at a pixel as fog takes it, scattering every way: its luma SH's band 0 through the cosine lobe
 * (the sphere's mean, no normal's), the chroma scaled with it from the up-facing luma SSGI pairs it with. */
float3 GIIndirect(int2 pixel)
{
	const sh2 y = GIIlY.Load(int3(pixel, 0));
	const sh2 lobe = SphericalHarmonics::EvaluateCosineLobe(float3(0.0, 0.0, 1.0));
	const float up = SphericalHarmonics::FuncProductIntegral(y, lobe);
	const float mean = lobe.x * y.x;
	const float2 coCg = GIIlCoCg.Load(int3(pixel, 0)) * (up > 1e-5 ? saturate(mean / up) : 0.0);
	return max(0.0, Color::YCoCgToRGB(float3(mean, coCg)));
}

/** The light bounced into a cell from its floor and from what stands round it, from four taps on the floor's quadrants
 * projected with this draw's camera; a tap counts only as far as SSGI's depth there is the floor's own, so nothing in
 * front of the floor (and no sky) adds its light. No tap kept, no bounce. */
float3 CellBounce(float2 centre, float floorHeight)
{
	const float3 floorCR = float3(centre, floorHeight) - FrameBuffer::CameraPosAdjust.xyz;
	// Relief reads as more depth at grazing angles; at least a cell, and at most four (nearer stands on the cell)
	const float tolerance = clamp(BOUNCE_RELIEF * length(floorCR) / max(abs(floorCR.z), 1e-3), CellSize, 4.0 * CellSize);
	float2 screen[4];
	float depth[4];
	[unroll] for (uint q = 0; q < 4; q++)
	{
		const float4 clip = mul(FrameBuffer::CameraViewProj, float4(floorCR + float3((float2(q & 1, q >> 1) - 0.5) * 0.5 * CellSize, 0.0), 1.0));
		screen[q] = clip.w > 0.0 ? float2(0.5, -0.5) * clip.xy / clip.w + 0.5 : -1.0;
		depth[q] = clip.w;
	}
	// The radiance mip whose texels are about a quadrant on screen; the depth mip under it texel for texel (its 5 mips)
	const float2 texels = GIFrame / float(1u << GIResMip);
	const float2 a = (screen[1] - screen[0]) * texels, b = (screen[2] - screen[0]) * texels;
	const uint mip = uint(clamp(floor(0.5 * log2(max(abs(a.x * b.y - a.y * b.x), 1.0))), 0.0, 4.0 - float(GIResMip)));
	const uint depthMip = GIResMip + mip;
	const float3 ambientUp = Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))));
	float3 floorLight = 0.0, floorAmbient = 0.0, wallLight = 0.0;
	float floorWeight = 0.0, wallWeight = 0.0;
	[unroll] for (uint t = 0; t < 4; t++)
	{
		if (any(screen[t] < 0.0) || any(screen[t] >= 1.0))
			continue;
		const int2 pixel = int2(screen[t] * GIFrame);
		const int2 texel = pixel >> depthMip;
		const float w = saturate(1.0 - abs(GIDepth.Load(int3(texel, depthMip)) - depth[t]) / tolerance);
		[branch] if (w > 0.0)
		{
			floorLight += GIRadiance.Load(int3(texel, mip)) * w;
			floorAmbient += ColorManagement::SceneToLinear(ambientUp * (GIMasks.Load(int3(pixel, 0)).z / max(Color::RGBToYCoCg(ambientUp).x, 1e-5))) * w;
		}
		floorWeight += w;
		const float wallW = saturate(1.0 - abs(GIDepth.Load(int3(pixel, 0)) - depth[t]) / tolerance);
		[branch] if (wallW > 0.0)
			wallLight += GIIndirect(pixel) * wallW;
		wallWeight += wallW;
	}
	// Both carry SSGI's strength (applied in scene space); the ambient the game lit the floor with is in the fog's sky term
	const float strength = ColorManagement::SceneToLinear(GIStrength);
	floorLight = max(0.0, floorLight / strength - floorAmbient) / max(floorWeight, 1.0);
	wallLight = wallLight / strength / max(wallWeight, 1.0);
	return ColorManagement::LinearToScene(BOUNCE_STRENGTH * (BOUNCE_FLOOR * floorLight + BOUNCE_WALL * wallLight));
}
#		endif

#		if defined(LIGHT_LIMIT_FIX) || defined(SCREEN_SPACE_GI)
RWTexture2DArray<float3> CellLightOut : register(u3);

/** CellLight at a cell's light point over its floor: LLF's lights and SSGI's bounce, whichever are in. */
float3 CellLightAt(float3 world, float floorHeight)
{
	float3 light = 0.0;
#			if defined(LIGHT_LIMIT_FIX)
	light += CellLocalLight(world);
#			endif
#			if defined(SCREEN_SPACE_GI)
	[branch] if (Bounce != 0)
		light += CellBounce(world.xy, floorHeight);
#			endif
	return light;
}
#		endif

float2 LightAt(float3 world)
{
	const float3 positionCR = world - FrameBuffer::CameraPosAdjust.xyz;
	return float2(SunVisibility(positionCR), SkyVisibility(positionCR));
}

/** 4v: the share of the sky a cell's light point sees past the beds round it: per direction the steepest rise over
 * OPEN_RADII, a closed bed (indoors: a wall) blocking it whole; off the grid is open. 5a5: each neighbour's level under
 * the light point, not the same index (a floor under a gallery is lit against the floor beside it). 1 outdoors, where
 * Skylighting shades the sky term. */
float Openness(int2 cell, float3 world)
{
	if (!SharedData::InInterior)
		return 1.0;
	float open = 0.0;
	[loop] for (uint d = 0; d < OPEN_DIRECTIONS; d++)
	{
		float2 direction;
		sincos(d * (2.0 * Math::PI / OPEN_DIRECTIONS), direction.y, direction.x);
		float rise = 0.0;
		[unroll] for (uint r = 0; r < 2; r++)
		{
			const int2 other = cell + int2(round(direction * OPEN_RADII[r] / CellSize));
			if (any(other < GridMin) || any(other >= GridMin + int(Resolution)))
				continue;
			const uint2 texel = uint2(other) & (Resolution - 1);
			const float4 upperBed = Bed[uint3(texel, 0)], lowerBed = Bed[uint3(texel, 1)];
			const float4 bed = upperBed.x > world.z + 0.5 * LEVEL_STEP && lowerBed.z != 2.0 && lowerBed.x <= world.z + 0.5 * LEVEL_STEP ? lowerBed : upperBed;
			const float up = max(0.0, bed.x - world.z);
			rise = max(rise, bed.z == 2.0 ? 1.0 : up * rsqrt(up * up + OPEN_RADII[r] * OPEN_RADII[r]));
		}
		open += 1.0 - rise;
	}
	return pow(open / OPEN_DIRECTIONS, OPEN_STRENGTH);
}

/** 3a: whether a sphere round a world point reaches this draw's view (b12, the march's camera): its four side planes,
 * which also leave out what lies behind the camera. */
bool InView(float3 world, float radius)
{
	const float4x4 m = FrameBuffer::CameraViewProj;
	const float4 p = float4(world - FrameBuffer::CameraPosAdjust.xyz, 1.0);
	const float4 planes[4] = { m[3] + m[0], m[3] - m[0], m[3] + m[1], m[3] - m[1] };
	[unroll] for (uint i = 0; i < 4; i++)
	{
		if (dot(planes[i], p) < -radius * length(planes[i].xyz))
			return false;
	}
	return true;
}

/** 5b1: a cell's light where it is lit (fog over it, in view), the unlit defaults elsewhere, in real branches: HLSL's &&
 * and ?: evaluate both sides, so the light was computed for every cell and dropped. Writes CellLight; returns DrawB.w. */
float CellLightPacked(uint3 texel, int2 cell, float3 lightPoint, float floorHeight, bool fog, float viewReach)
{
	bool lit = fog;
	[branch] if (lit)
		lit = InView(lightPoint, viewReach);
	float2 light = 1.0;
	float3 local = 0.0;
	[branch] if (lit)
	{
		light = LightAt(lightPoint) * float2(1.0, Openness(cell, lightPoint));
#		if defined(LIGHT_LIMIT_FIX) || defined(SCREEN_SPACE_GI)
		if (LocalLights != 0)
			local = CellLightAt(lightPoint, floorHeight);
#		endif
	}
#		if defined(LIGHT_LIMIT_FIX) || defined(SCREEN_SPACE_GI)
	if (LocalLights != 0)
		CellLightOut[texel] = local;
#		endif
	return PackLight(light);
}

// One thread a cell and a far texel (the grid and the top map are both 512 a side)
[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
#		if defined(HALF_ROWS)
	// 5f3: every other band of 8 rows of cells a frame, from half the dispatch (rows interleaved one by one ran slower than
	// the whole grid: measured)
	const uint3 id = uint3(dispatchID.x, ((dispatchID.y >> 3) * 2 + (SharedData::FrameCount & 1)) * 8 + (dispatchID.y & 7), 0);
#		else
	const uint3 id = dispatchID;
#		endif
	if (any(id.xy >= Resolution) || any(id.xy >= uint(TOP_TEXELS)))
		return;
	const int2 cell = GridMin + ((int2(id.xy) - GridMin) & int(Resolution - 1));
	const float2 centre = (float2(cell) + 0.5) * CellSize;
	const float grown = AnyYoung != 0 ? Grown(centre) : 1.0;  // 5g: the settled fog it is shaded by, as grown
	// 3a: every sample that reads a cell lies within its neighbours (the 2 x 2 blend) and the fog's height over its floor
	const float viewReach = 3.0 * CellSize + MaxDepth * FLUFF_REACH + LEVEL_STEP + INDOOR_BELOW;
	// 5d5: the squared distance, in cells, to the nearest cell round it with no floor at all (level 0 closed), from level 0
	float edgeSquared = 4.0;
	[unroll] for (uint level = 0; level < 2; level++)
	{
		// The march's cell (item 4); light only where fog lies (the march reads it only there)
		const uint3 texel = uint3(id.xy, level);
		const float4 bed = Bed[texel];
		const float4 column = Column[texel];
		const float2 drawFloor = DrawFloor[texel];
		const bool open = bed.z != 2.0 && drawFloor.x > NO_FLOOR;
		const float settled = FarDepth * FogShares(bed).x * (bed.z == 0.0 ? Forming(bed) : 1.0) * grown;  // 5j: as the sim settles it
		// A top-level cell under a rock or log (the sim keeps fog out of it whole; floorless where wholly covered): filled
		// from the ground cells round it, radially weighted, so the march's 2 x 2 blend never steps at a log's foot (its
		// edge traced the cell grid); the log's own surface draws the edge. 5a1: only from the neighbours within a level of the
		// lowest of them (a cell by a bridge's foot took the mean of the road and the deck). 5d5: a cell with no floor at all
		// (closed) beside fog too, with no fog: it votes no fog in the march, so the fog thins toward it, not a wall of it
		if (level == 0 && (bed.z == 1.0 || bed.z == 2.0 || drawFloor.x <= NO_FLOOR)) {
			float lowest = 1e30;
			[unroll] for (int ly = -1; ly <= 1; ly++)
			{
				[unroll] for (int lx = -1; lx <= 1; lx++)
				{
					const uint3 other = uint3(uint2(cell + int2(lx, ly)) & (Resolution - 1), 0);
					const float otherFloor = DrawFloor[other].x;
					if ((lx != 0 || ly != 0) && Bed[other].z == 0.0 && otherFloor > NO_FLOOR)
						lowest = min(lowest, otherFloor);
				}
			}
			float4 fill = 0.0, fillB = 0.0;
			float floorFill = 0.0, weights = 0.0;
			[unroll] for (int ky = -1; ky <= 1; ky++)
			{
				[unroll] for (int kx = -1; kx <= 1; kx++)
				{
					if (kx == 0 && ky == 0)
						continue;
					const uint3 other = uint3(uint2(cell + int2(kx, ky)) & (Resolution - 1), 0);
					const float4 otherBed = Bed[other];
					const float2 otherFloor = DrawFloor[other];
					if (otherBed.z != 0.0 || otherFloor.x <= NO_FLOOR || otherFloor.x > lowest + LEVEL_STEP)
						continue;
					const float w = kx != 0 && ky != 0 ? 0.5 : 1.0;
					const float4 otherColumn = Column[other];
					fill += otherColumn * w;
					fillB += float4(otherFloor.y, FarDepth * Forming(otherBed) * FogShare(otherBed.y) * grown, 0.0, 0.0) * w;
					floorFill += otherFloor.x * w;
					weights += w;
				}
			}
			if (weights > 0.0) {
				fill /= weights;
				fillB /= weights;
				floorFill /= weights;
				DrawAOut[texel] = float4(open ? drawFloor.x : floorFill, bed.z == 2.0 ? 0.0 : fill.x, fill.yz);
				const float3 fillPoint = float3(centre, floorFill + 0.5 * fill.x);
				DrawBOut[texel] = float4(fill.w, fillB.x, fillB.y, CellLightPacked(texel, cell, fillPoint, floorFill, fill.x > 0.5, viewReach));
				continue;
			}
		}
		// 4h: the column smoothed over the open cells round it on this floor, so the march's bilinear shows no cell steps
		// (4x1: its velocity and churn too, or the noise's flow shears into needles by a mover); never across rock, closed
		// cells or a ledge
		float4 smoothed = 0.0;
		float smoothWeights = 0.0;
		[unroll] for (int sy = -1; sy <= 1; sy++)
		{
			[unroll] for (int sx = -1; sx <= 1; sx++)
			{
				const int2 other = cell + int2(sx, sy);
				const uint3 otherTexel = uint3(uint2(other) & (Resolution - 1), level);
				const float otherKind = Bed[otherTexel].z;
				const float otherFloor = DrawFloor[otherTexel].x;
				if (level == 0 && otherKind == 2.0 && all(other >= GridMin) && all(other < GridMin + int(Resolution)))
					edgeSquared = min(edgeSquared, float(sx * sx + sy * sy));
				if (any(other < GridMin) || any(other >= GridMin + int(Resolution)) || otherKind == 1.0 || otherKind == 2.0 || otherFloor <= NO_FLOOR || abs(otherFloor - drawFloor.x) >= LEVEL_STEP)
					continue;
				const float w = (sx == 0 ? 2.0 : 1.0) * (sy == 0 ? 2.0 : 1.0);
				smoothed += Column[otherTexel] * w;
				smoothWeights += w;
			}
		}
		const float4 smoothedColumn = smoothWeights > 0.0 ? smoothed / smoothWeights : column;
		// 5a5: drawn no deeper than its fog's highest reach stays under the level's ceiling (a table, a low overhang); 5d1: by
		// the share of its floors under it (Bed.w: floor(ceiling) + share / 2), so no single texel caps the cell
		const float capped = 2.0 * frac(bed.w);
		const float depth = lerp(smoothedColumn.x, min(smoothedColumn.x, max(floor(bed.w) - CEILING_MARGIN - drawFloor.x, 0.0) / FLUFF_REACH), capped) * smoothstep(0.5, EDGE_FADE, sqrt(edgeSquared));
		DrawAOut[texel] = float4(open ? drawFloor.x : -1.0e7, depth, smoothedColumn.yz);
		const float3 lightPoint = float3(centre, bed.x + 0.5 * depth);
		DrawBOut[texel] = float4(smoothedColumn.w, drawFloor.y, settled, CellLightPacked(texel, cell, lightPoint, drawFloor.x, open && depth > 0.5, viewReach));
	}
	const int2 topMin = TopMin();
	const int2 world = topMin + ((int2(id.xy) - topMin) & (TOP_TEXELS - 1));
	const float2 farCentre = (float2(world) + 0.5) * TOP_TEXEL;
	float2 farLight = 1.0;
	// Past the grid's interior (inside it the march reads LightNear) and within the rays' reach
	const float2 logical = farCentre / CellSize - float2(GridMin);
	const float inner = (EDGE_BAND + 1.0) + TOP_TEXEL / CellSize;
	const bool interior = all(logical > inner) && all(logical < float(Resolution) - inner);
	if (!interior && distance(farCentre, FrameBuffer::CameraPosAdjust.xy) < MaxDistance + TOP_TEXEL) {
		float forming, carries, ceiling;
		const float ground = Ground(float3(farCentre, 1e30), forming, carries, ceiling);
		// 3a: the far fog's bilinear reach (two texels) and its height
		const float3 farPoint = float3(farCentre, ground + 0.5 * FarDepth);
		[branch] if (ground > NO_GROUND && InView(farPoint, 2.0 * TOP_TEXEL + FarDepth * BANK_RANGE.y * FLUFF_REACH + LEVEL_STEP + GROUND_FIX))
			farLight = LightAt(farPoint);
	}
	// 5l13: w the sun on the ground under the grid, for the sim's drying (FogInputsCS): everywhere the grid reaches, not only in
	// view (the sim must not follow the camera); the sun's height softens it toward dawn and dusk
	float sunOnGround = 0.0;
	[branch] if (!SharedData::InInterior && SharedData::DirLightDirection.z > 0.0 && all(logical >= 0.0) && all(logical < float(Resolution)))
	{
		float forming, carries, ceiling;
		const float ground = Ground(float3(farCentre, 1e30), forming, carries, ceiling);
		if (ground > NO_GROUND)
			sunOnGround = SunVisibility(float3(farCentre, ground + 0.5 * FarDepth) - FrameBuffer::CameraPosAdjust.xyz) * smoothstep(0.0, SUN_DRY_HEIGHT, SharedData::DirLightDirection.z);
	}
	// 5j: and the share of Ground Thickness the land holds there at this fogginess (FogShare), for the fog past the grid
	LightFarOut[id.xy] = float4(farLight, FogShare(max(LandReceptivity(LandMap, LandCell, farCentre, SnowShare), R_BASE)), sunOnGround);
}
#	endif
#elif defined(TEMPORAL)
// 4a/4b: this frame's half-resolution fog blended with last frame's, reprojected by where each texel's fog lies along its
// ray (4p: by the surface behind it, fog seen across a pool slid with the far wall): the march's jitter averages out over
// frames while the camera moves too (the game's TAA can't resolve it then: stripes).
// Last frame's, read bilinearly, is clamped to the range round this frame's texel (no ghosting) and dropped across a depth
// edge (by its nearest texel's distance).
Texture2D<float4> FogNow : register(t8);
Texture2D<float2> FogNowDistance : register(t9);  // x the surface's distance, y the fog's own
Texture2D<float> FogHistoryDistance : register(t25);
RWTexture2D<float4> FogOut : register(u0);
RWTexture2D<float> FogOutDistance : register(u1);

/** This frame's weight when last frame's is valid (about the last 6 frames count). */
static const float BLEND_NEW = 0.15;

#	if !defined(MARCH_SPLIT)
[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	const uint2 size = uint2(SharedData::BufferDim.xy);
#		if defined(MARCH_NATIVE)
	const uint2 halfSize = size;
#		else
	const uint2 halfSize = (size + 1) / 2;
#		endif
	if (any(id.xy >= halfSize))
		return;
	const float4 now = FogNow[id.xy];
	const float2 distances = FogNowDistance[id.xy];
	const float distance = distances.x;
	FogOutDistance[id.xy] = distance;
	float4 result = now;
	if (HasHistory != 0) {
		// The fog this texel shows, camera-relative, and where it was on screen last frame
#		if defined(MARCH_NATIVE)
		float2 uv = (float2(id.xy) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
#		else
		float2 uv = (float2(id.xy * 2) + 1.0) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
#		endif
		const float4 farPoint = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, 1.0, 1));
		const float3 direction = normalize(farPoint.xyz / farPoint.w);
		const float3 moved = FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
		const float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(direction * distances.y + moved, 1.0));
		const float2 historyUV = previousClip.xy / previousClip.w * float2(0.5, -0.5) + 0.5;
		if (previousClip.w > 0.0 && all(historyUV > 0.0) && all(historyUV < 1.0)) {
			// 4p: in the history's texture, the part of it dynamic resolution rendered last frame
			const float2 historyPlace = FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(historyUV);
			const int2 historyTexel = clamp(int2(historyPlace * float2(halfSize)), 0, int2(halfSize) - 1);
			const float historyDistance = FogHistoryDistance[historyTexel];
			// Not across a depth edge (another surface was there): by the surface's own distance
			if (abs(historyDistance - length(direction * distance + moved)) < 0.05 * max(distance, 1.0) + 16.0) {
				float4 lo = now, hi = now, m1 = 0.0, m2 = 0.0;
				[unroll] for (int y = -1; y <= 1; y++)
				{
					[unroll] for (int x = -1; x <= 1; x++)
					{
						const float4 n = FogNow[clamp(int2(id.xy) + int2(x, y), 0, int2(halfSize) - 1)];
						lo = min(lo, n);
						m1 += n;
						m2 += n * n;
						hi = max(hi, n);
					}
				}
				// 4p: between its texels (the nearest one moved the history in whole texels under a slow camera)
				// 4y1: inside the box, within one standard deviation of the 3 x 3's mean (the noise widens the box, so it alone lets the lag through)
				const float4 mean = m1 / 9.0;
				const float4 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
				const float4 history = clamp(FogHistory.SampleLevel(LinearSampler, historyPlace, 0), max(lo, mean - sigma), min(hi, mean + sigma));
				result = lerp(history, now, BLEND_NEW);
			}
		}
	}
	FogOut[id.xy] = result;
}
#	else
/** Where the fog this texel shows was on screen last frame, in the history's texture; false off screen or across a depth
 * edge (another surface was there). */
bool HistoryPlace(uint2 texel, uint2 halfSize, float2 distances, out float2 o_place)
{
	o_place = 0.0;
	const float distance = distances.x;
	// The fog this texel shows, camera-relative, and where it was on screen last frame
	float2 uv = (float2(texel * 2) + 1.0) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	const float4 farPoint = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, 1.0, 1));
	const float3 direction = normalize(farPoint.xyz / farPoint.w);
	const float3 moved = FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	const float4 previousClip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(direction * distances.y + moved, 1.0));
	const float2 historyUV = previousClip.xy / previousClip.w * float2(0.5, -0.5) + 0.5;
	if (previousClip.w > 0.0 && all(historyUV > 0.0) && all(historyUV < 1.0)) {
		// 4p: in the history's texture, the part of it dynamic resolution rendered last frame
		o_place = FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(historyUV);
		const int2 historyTexel = clamp(int2(o_place * float2(halfSize)), 0, int2(halfSize) - 1);
		const float historyDistance = FogHistoryDistance[historyTexel];
		// Not across a depth edge: by the surface's own distance
		return abs(historyDistance - length(direction * distance + moved)) < 0.05 * max(distance, 1.0) + 16.0;
	}
	return false;
}

/** 4p: last frame's fog between its texels (the nearest one moved the history in whole texels under a slow camera), 4y1:
 * inside the 3 x 3's box, within one standard deviation of its mean (the noise widens the box, so it alone lets the lag
 * through). */
float4 ClampedHistory(float2 place, float4 lo, float4 hi, float4 m1, float4 m2)
{
	const float4 mean = m1 / 9.0;
	const float4 sigma = sqrt(max(m2 / 9.0 - mean * mean, 0.0));
	return clamp(FogHistory.SampleLevel(LinearSampler, place, 0), max(lo, mean - sigma), min(hi, mean + sigma));
}

// 5f5: the march took a checkerboard (MARCH_SPLIT 2) or a quarter (4) of the texels this frame. Each group loads its 8 x 8
// texels and an apron into group-shared memory, rebuilds the texels not marched (and those a texel round) from the marched
// ones near them, weighed by distance on screen and by how near their surfaces lie (as the composite weighs its blur), then
// blends with the history as the full march does, its box over the rebuilt texels; a marched texel weighs more, a rebuilt
// one less, so over their turns each counts about as much as the full march's
RWTexture2D<float2> FogOutHalfDistance : register(u2);  // This frame's distances, the rebuilt texels' too (the haze composite's)

#		if MARCH_SPLIT == 4
#			define REBUILD_REACH 2
#			define MARCH_NEIGHBOURS 9
#		else
#			define REBUILD_REACH 1
#			define MARCH_NEIGHBOURS 4
static const int2 BESIDE[4] = { int2(0, -1), int2(-1, 0), int2(1, 0), int2(0, 1) };  // The checkerboard's marched four
#		endif
#		define APRON (REBUILD_REACH + 1)
#		define TILE (8 + 2 * APRON)
#		define CORE 10  // The group's texels and one round them: the box's
static const float MARCHED_WEIGHT = MARCH_SPLIT == 4 ? 0.4 : 0.3;
static const float REBUILT_WEIGHT = 0.05;
/** As the composite's EDGE_TOLERANCE: a relative surface distance over which a texel stops counting. */
static const float REBUILD_TOLERANCE = 0.05;
groupshared float4 tileFog[TILE * TILE];
groupshared float2 tileDistance[TILE * TILE];
groupshared float4 coreFog[CORE * CORE];
groupshared float2 coreDistance[CORE * CORE];

/** Whether the march took this texel this frame (GroundFogCS main's pattern). */
bool Marched(uint2 texel)
{
#		if MARCH_SPLIT == 2
	return ((texel.x + texel.y + SharedData::FrameCount) & 1) == 0;
#		else
	return all((texel & 1) == QuarterOffset());
#		endif
}

/** The distance to a texel's surface as the march takes it: the nearest of its four pixels'. */
float HalfSurfaceDistance(uint2 texel, uint2 size)
{
	uint2 pixel = min(texel * 2, size - 1);
	float depth = DepthTexture[pixel];
	[unroll] for (uint k = 1; k < 4; k++)
	{
		const uint2 other = min(texel * 2 + uint2(k & 1, k >> 1), size - 1);
		const float otherDepth = DepthTexture[other];
		if (otherDepth < depth) {
			depth = otherDepth;
			pixel = other;
		}
	}
	float2 uv = float2(pixel + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;
	return SurfaceDistance(depth, uv);
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex) {
	const uint2 size = uint2(SharedData::BufferDim.xy);
	const uint2 halfSize = (size + 1) / 2;
	const int2 origin = int2(group.xy * 8) - APRON;
	const int2 last = int2(halfSize) - 1;
	// The marched texels' fog and distances; the others' own surface distance where they are rebuilt
	for (uint i = index; i < uint(TILE * TILE); i += 64) {
		const int2 local = int2(i % TILE, i / TILE);
		const uint2 texel = uint2(clamp(origin + local, 0, last));
		[branch] if (Marched(texel))
		{
			tileFog[i] = FogNow[texel];
			tileDistance[i] = FogNowDistance[texel];
		}
		else
		{
			tileFog[i] = 0.0;
			const bool rebuilt = all(local >= REBUILD_REACH) && all(local < TILE - REBUILD_REACH);
			float own = 0.0;
			[branch] if (rebuilt)
				own = HalfSurfaceDistance(texel, size);
			tileDistance[i] = float2(own, 0.0);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	for (uint j = index; j < uint(CORE * CORE); j += 64) {
		const int2 local = int2(j % CORE, j / CORE) + REBUILD_REACH;
		const uint at = local.y * TILE + local.x;
		if (Marched(uint2(clamp(origin + local, 0, last)))) {
			coreFog[j] = tileFog[at];
			coreDistance[j] = tileDistance[at];
			continue;
		}
		const float own = tileDistance[at].x;
		float4 fog = 0.0;
		float fogDistance = 0.0, weights = 0.0, nearestGap = 1e30, nearestDistance = own;
		float4 nearest = float4(0.0, 0.0, 0.0, 1.0);
#		if MARCH_SPLIT == 4
		// The quarter's marched texels within reach lie on its lattice, from this texel's offset to it
		const int2 lattice = int2((uint2(clamp(origin + local, 0, last)) - QuarterOffset()) & 1) - REBUILD_REACH;
#		endif
		[unroll] for (uint n = 0; n < MARCH_NEIGHBOURS; n++)
		{
#		if MARCH_SPLIT == 2
			const int2 step = BESIDE[n];
#		else
			const int2 step = lattice + 2 * int2(n % 3, n / 3);
			if (any(step > REBUILD_REACH))
				continue;
#		endif
			const int2 other = local + step;
			// At the screen's edge the clamped texel may not be one
			if (!Marched(uint2(clamp(origin + other, 0, last))))
				continue;
			const uint o = other.y * TILE + other.x;
			const float gap = abs(tileDistance[o].x - own) / max(own, 1.0);
			const float w = exp(-float(dot(step, step)) / 1.5) * saturate(1.0 - gap / REBUILD_TOLERANCE);
			fog += tileFog[o] * w;
			fogDistance += tileDistance[o].y * w;
			weights += w;
			if (gap < nearestGap) {
				nearestGap = gap;
				nearest = tileFog[o];
				nearestDistance = tileDistance[o].y;
			}
		}
		// None on this texel's surface (a thin edge): the nearest in distance
		coreFog[j] = weights > 1e-3 ? fog / weights : nearest;
		coreDistance[j] = float2(own, weights > 1e-3 ? fogDistance / weights : nearestDistance);
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(id.xy >= halfSize))
		return;
	const int2 c = int2(id.xy - group.xy * 8) + 1;
	const float4 now = coreFog[c.y * CORE + c.x];
	const float2 distances = coreDistance[c.y * CORE + c.x];
	FogOutDistance[id.xy] = distances.x;
	FogOutHalfDistance[id.xy] = distances;
	float4 result = now;
	float2 place;
	[branch] if (HasHistory != 0)
	{
		[branch] if (HistoryPlace(id.xy, halfSize, distances, place))
		{
			float4 lo = now, hi = now, m1 = 0.0, m2 = 0.0;
			[unroll] for (int y = -1; y <= 1; y++)
			{
				[unroll] for (int x = -1; x <= 1; x++)
				{
					const float4 n = coreFog[(c.y + y) * CORE + c.x + x];
					lo = min(lo, n);
					m1 += n;
					m2 += n * n;
					hi = max(hi, n);
				}
			}
			result = lerp(ClampedHistory(place, lo, hi, m1, m2), now, Marched(id.xy) ? MARCHED_WEIGHT : REBUILT_WEIGHT);
		}
	}
	FogOut[id.xy] = result;
}
#	endif
#elif !defined(COMPOSITE)
/** The landscape's surface at a full-resolution pixel (LandscapeDepth), camera-relative. */
float3 LandscapePoint(uint2 pixel, uint2 size)
{
	float2 uv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	const float4 positionCS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, LandscapeDepth[pixel], 1));
	return positionCS.xyz / positionCS.w;
}

/** 5l5: the scene's surface at a pixel, camera-relative, as LandscapePoint. */
float3 ScenePoint(uint2 pixel)
{
	float2 uv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	const float4 positionCS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(uv.x, -uv.y + 1) - 1, DepthTexture[pixel], 1));
	return positionCS.xyz / positionCS.w;
}

[numthreads(8, 8, 1)] void main(uint3 threadID : SV_DispatchThreadID) {
	const uint2 size = uint2(SharedData::BufferDim.xy);
#	if defined(MARCH_NATIVE)
	const uint2 halfSize = size;
#	else
	const uint2 halfSize = (size + 1) / 2;
#	endif
#	if MARCH_SPLIT == 2
	// 5f5: a checkerboard of the texels a frame, alternating, from half the threads (so whole waves are idle, not every
	// other ray); the temporal pass rebuilds the rest
	const uint3 dispatchID = uint3(threadID.x * 2 + ((threadID.y + SharedData::FrameCount) & 1), threadID.y, 0);
#	elif MARCH_SPLIT == 4
	const uint3 dispatchID = uint3(threadID.xy * 2 + QuarterOffset(), 0);
#	else
	const uint3 dispatchID = threadID;
#	endif
	if (any(dispatchID.xy >= halfSize))
		return;

#	if defined(MARCH_NATIVE)
	const uint2 pixel = dispatchID.xy;
	const float depth = DepthTexture[pixel];
#	else
	// The nearest of its four pixels: fog marched to a far surface would spill over a near one's edge
	uint2 pixel = min(dispatchID.xy * 2, size - 1);
	float depth = DepthTexture[pixel];
	[unroll] for (uint k = 1; k < 4; k++)
	{
		const uint2 other = min(dispatchID.xy * 2 + uint2(k & 1, k >> 1), size - 1);
		const float otherDepth = DepthTexture[other];
		if (otherDepth < depth) {
			depth = otherDepth;
			pixel = other;
		}
	}
#	endif

	float2 uv = float2(pixel + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;
	if (HasLod != 0) {
		// The landscape here and two pixels across and down: its distance, and its slope from the three
		const float3 land[3] = { LandscapePoint(pixel, size), LandscapePoint(min(pixel + uint2(2, 0), size - 1), size), LandscapePoint(min(pixel + uint2(0, 2), size - 1), size) };
		landscapeDistance = LandscapeDepth[pixel] >= 1.0 ? 1e30 : length(land[0]);
		const float3 normal = cross(land[1] - land[0], land[2] - land[0]);
		landscapeFlat = smoothstep(0.64, 0.87, abs(normal.z) / max(length(normal), 1e-6));
		// 5l5: the scene's own surface likewise, for water
		const float3 scene[3] = { ScenePoint(pixel), ScenePoint(min(pixel + uint2(2, 0), size - 1)), ScenePoint(min(pixel + uint2(0, 2), size - 1)) };
		const float3 sceneNormal = cross(scene[1] - scene[0], scene[2] - scene[0]);
		sceneLevel = smoothstep(0.985, 0.996, abs(sceneNormal.z) / max(length(sceneNormal), 1e-6));
	}
	float fogDistance;
	FogHalf[dispatchID.xy] = FogOverRay(depth, uv, float2(dispatchID.xy), fogDistance);
#	if defined(CELL_TOP_CHECK)
	FogHalf[dispatchID.xy] = float4(fogOverCellTop, 0.0, 0.0, 1.0);
#	endif
	const float surfaceDistance = SurfaceDistance(depth, uv);
	FogHalfDistance[dispatchID.xy] = float2(surfaceDistance, fogDistance > 0.0 ? min(fogDistance, surfaceDistance) : surfaceDistance);
}
#else
/** Relative distance difference over which a half-resolution texel stops counting for a pixel (an edge between surfaces). */
static const float EDGE_TOLERANCE = 0.05;
/** The blur's Gaussian spread, in half-resolution texels squared. */
static const float BLUR_SPREAD = 1.2;

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint2 size = uint2(SharedData::BufferDim.xy);
#	if defined(MARCH_NATIVE)
	if (any(dispatchID.xy >= size))
		return;
#	else
	if (any(dispatchID.xy >= (size + 1) / 2))
		return;
#	endif

	// 5e2: a thread per 2 x 2 pixels: the four share the nearest 3 x 3 half-resolution texels; all clear (most of the
	// screen): nothing to lay over, nothing more read
#	if defined(MARCH_NATIVE)
	const int2 halfMax = int2(size) - 1;
#	else
	const int2 halfMax = int2((size + 1) / 2) - 1;
#	endif
	const int2 centre = int2(dispatchID.xy);
	float4 samples[9];
	float clearest = 1.0;
	[unroll] for (int n = 0; n < 9; n++)
	{
		samples[n] = FogHalfIn[clamp(centre + int2(n % 3 - 1, n / 3 - 1), 0, halfMax)];
		clearest = min(clearest, samples[n].a);
	}
	if (clearest >= 0.999)
		return;
	float distances[9];
	[unroll] for (int m = 0; m < 9; m++)
		distances[m] = FogHalfDistanceIn[clamp(centre + int2(m % 3 - 1, m / 3 - 1), 0, halfMax)];
	// 4z4: right after the haze composite (t39 bound) the scene holds the haze to its surface: the fog's light dims through
	// the haze in front of it, at the fog's own distance, and that haze stays in front. 5e2: once per block, at its middle
	uint2 hazeSize;
	FogHalfDistanceNow.GetDimensions(hazeSize.x, hazeSize.y);
	float3 hazeTransmittance = 1.0, hazeLight = 0.0;
	if (hazeSize.x > 0) {
#	if defined(MARCH_NATIVE)
		float2 blockUV = (float2(dispatchID.xy) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
#	else
		float2 blockUV = float2(dispatchID.xy * 2 + 1) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
#	endif
		const float4 farPoint = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(blockUV.x, -blockUV.y + 1) - 1, 1.0, 1));
		const float3 fogPoint = normalize(farPoint.xyz / farPoint.w) * FogHalfDistanceNow[clamp(centre, 0, halfMax)].y;
		const ViewAtmosphere::Medium haze = ViewMedium::SampleViewMedium(fogPoint, blockUV, LinearSampler);
		hazeTransmittance = haze.transmittance;
		hazeLight = ColorManagement::LinearToScene(haze.luminance);
	}
#	if defined(MARCH_NATIVE)
	[loop] for (uint corner = 0; corner < 1; corner++)
	{
		const uint2 pixel = dispatchID.xy;
		const float2 position = float2(pixel);
#	else
	[loop] for (uint corner = 0; corner < 4; corner++)
	{
		const uint2 pixel = dispatchID.xy * 2 + uint2(corner & 1, corner >> 1);
		if (any(pixel >= size))
			continue;
		const float2 position = (float2(pixel) + 0.5) * 0.5 - 0.5;
#	endif
		float2 uv = float2(pixel + 0.5) * SharedData::BufferDim.zw;
		uv *= FrameBuffer::DynamicResolutionParams2.xy;
		const float distance = SurfaceDistance(DepthTexture[pixel], uv);

		// A 3 x 3 Gaussian over them (the march's jitter averages out), each weighed down by how far its surface lies from
		// this pixel's
		float4 fog = 0.0;
		float weights = 0.0;
		float nearestGap = 1e30;
		float4 nearest = float4(0.0, 0.0, 0.0, 1.0);
		int2 nearestTexel = centre;
		[unroll] for (int dy = -1; dy <= 1; dy++)
		{
			[unroll] for (int dx = -1; dx <= 1; dx++)
			{
				const float4 sample = samples[(dy + 1) * 3 + dx + 1];
				const float gap = abs(distances[(dy + 1) * 3 + dx + 1] - distance) / max(distance, 1.0);
				const float2 offset = float2(centre + int2(dx, dy)) - position;
				const float w = exp(-dot(offset, offset) / BLUR_SPREAD) * saturate(1.0 - gap / EDGE_TOLERANCE);
				fog += sample * w;
				weights += w;
				if (gap < nearestGap) {
					nearestGap = gap;
					nearest = sample;
					nearestTexel = centre + int2(dx, dy);
				}
			}
		}
		// No texel on this pixel's surface (a thin edge): the closest in distance. 5k7: none where the pixel is nearer than that
		// texel's fog (a grass blade in front of it; this frame's fog distance, bound with the haze)
		const bool beforeFog = hazeSize.x > 0 && distance < FogHalfDistanceNow[clamp(nearestTexel, 0, halfMax)].y;
		fog = weights > 1e-3 ? fog / weights : beforeFog ? float4(0.0, 0.0, 0.0, 1.0) :
		                                                   nearest;
		if (fog.a >= 0.999)
			continue;
		const float4 scene = MainRW[pixel];
		float3 light = fog.rgb;
		if (hazeSize.x > 0)
			light = fog.rgb * hazeTransmittance + (1.0 - fog.a) * hazeLight;
		// The scene is stored pre-exposed (Linear Lighting); the fog is lit in plain radiance
		MainRW[pixel] = float4(scene.rgb * fog.a + PreExposure::Encode(light), scene.a);
	}
}
#endif
