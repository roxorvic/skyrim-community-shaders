#ifndef FLUIDFIELD_NOISE_HLSLI
#define FLUIDFIELD_NOISE_HLSLI

/** @brief Hash of a lattice point to [-1, 1]. */
float Hash3(int3 p)
{
	uint h = uint(p.x) * 73856093u ^ uint(p.y) * 19349663u ^ uint(p.z) * 83492791u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return float(h & 0xFFFFu) / 32767.5 - 1.0;
}

/** @brief Smooth value noise in 3D (space and time), in [-1, 1]. */
float ValueNoise(float3 p)
{
	int3 i = int3(floor(p));
	float3 f = p - float3(i);
	float3 u = f * f * (3.0 - 2.0 * f);
	return lerp(lerp(lerp(Hash3(i), Hash3(i + int3(1, 0, 0)), u.x), lerp(Hash3(i + int3(0, 1, 0)), Hash3(i + int3(1, 1, 0)), u.x), u.y),
		lerp(lerp(Hash3(i + int3(0, 0, 1)), Hash3(i + int3(1, 0, 1)), u.x), lerp(Hash3(i + int3(0, 1, 1)), Hash3(i + int3(1, 1, 1)), u.x), u.y), u.z);
}

#endif  // FLUIDFIELD_NOISE_HLSLI
