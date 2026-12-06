#ifndef FLUIDFIELD_SLOWWATERNOISE_HLSLI
#define FLUIDFIELD_SLOWWATERNOISE_HLSLI

// Fluid Field water: the still-water noise. Needs WaterCommon.hlsli (SimTime) and the two tiles bound at t9 and t10.

// The still-water noise. A surface that stands still reads as glass, however fast the water under it runs (a chute's
// standing waves as much as a pond): two tileable noise tiles made at load (a big and a small one,
// ShallowWaterSolver::CreateNoise) are added to the surface handed over, before anything is derived from it, so the mesh,
// its normals and the waterline all carry them. NoiseHeight times a share that falls as the surface itself gets lively
// (NoiseStill where its depth changes by NoiseStillRate or less, down to NoiseLively at NoiseLivelyRate): a lively
// surface has its own relief.
Texture2D<float> NoiseBig : register(t9);
Texture2D<float> NoiseSmall : register(t10);
static const int NOISE_RES = 256;
// World units a tile spans: its waves are an eighth to a third of that long (24 m: 3 to 8 m; 6 m: 0.75 to 2 m)
static const float2 NOISE_TILES = float2(1680.0, 420.0);
// The small tile's height against the big one's
static const float NOISE_SMALL = 0.5;
// Seconds each of the two carried copies rides the flow before it starts over, faded out as it does
static const float NOISE_PERIOD = 4.0;
// World units per second the tiles drift on their own: they slide over each other, so the pattern keeps changing on
// water that hardly moves
static const float2 NOISE_DRIFT_BIG = float2(4.0, 2.5);
static const float2 NOISE_DRIFT_SMALL = float2(-5.0, 7.0);
// The pattern is drawn out along the flow: read at three points this many seconds of flow apart, and averaged
static const float NOISE_STRETCH = 0.35;

/** @brief A tile's value at a world position and its gradient per world unit (the bilinear's own, from the same texels). */
float3 LoadNoise(Texture2D<float> a_tex, float2 a_worldPos, float a_tile)
{
	const float2 p = a_worldPos / a_tile * float(NOISE_RES) - 0.5;
	const int2 i = int2(floor(p));
	const float2 t = p - float2(i);
	const int mask = NOISE_RES - 1;
	const float a = a_tex[uint2(i & mask)], b = a_tex[uint2((i + int2(1, 0)) & mask)];
	const float c = a_tex[uint2((i + int2(0, 1)) & mask)], d = a_tex[uint2((i + int2(1, 1)) & mask)];
	return float3(lerp(lerp(a, b, t.x), lerp(c, d, t.x), t.y), float2(lerp(b - a, d - c, t.y), lerp(c - a, d - b, t.x)) * (float(NOISE_RES) / a_tile));
}

/** @brief The two tiles at a world position, carried by a_flow (two copies half a period apart, cross-faded), -1 to 1, and its gradient per world unit. */
float3 CarriedNoise(float2 a_worldPos, float2 a_flow)
{
	const float phase = frac(SimTime / NOISE_PERIOD);
	float3 sum = 0.0;
	float power = 0.0;
	[unroll] for (int k = 0; k < 2; k++)
	{
		const float ph = frac(phase + 0.5 * k);
		const float w = 1.0 - abs(2.0 * ph - 1.0);
		// Each copy its own part of the tiles, or the two show as one pattern doubled
		const float2 origin = a_worldPos - a_flow * (ph * NOISE_PERIOD) + 517.0 * k;
		float3 copy = 0.0;
		[unroll] for (int tap = -1; tap <= 1; tap++)
		{
			const float2 q = origin + a_flow * (tap * NOISE_STRETCH);
			copy += LoadNoise(NoiseBig, q - NOISE_DRIFT_BIG * SimTime, NOISE_TILES.x) + NOISE_SMALL * LoadNoise(NoiseSmall, q - NOISE_DRIFT_SMALL * SimTime, NOISE_TILES.y);
		}
		sum += w * copy / (3.0 * (1.0 + NOISE_SMALL));
		power += w * w;
	}
	// Two unlike copies half and half are flatter than one alone: evened out, so the height does not pulse
	return sum * rsqrt(max(power, 1e-3));
}

#endif  // FLUIDFIELD_SLOWWATERNOISE_HLSLI
