// Fluid Field water particles, pass 2: each particle adds its ripple, and its presence, to the two sums the detail
// texture is made from. A ripple is a low ridge or furrow, drawn out along the particle's travel.
// shortcut: the adds are interlocked, texel by texel over each ripple's footprint, which is most of the particles' cost;
// drawn as blended quads by the rasteriser they would cost a fraction, if the count has to grow.

#include "FluidField/WaterParticles.hlsli"

StructuredBuffer<Particle> Particles : register(t3);
RWTexture2D<int> RippleSum : register(u0);
RWTexture2D<int> CoverSum : register(u1);

/** @brief World units: a ripple's width (the Gaussian's sigma across its travel). */
static const float SIGMA_ACROSS = 3.5;
/** @brief Seconds of travel a ripple is drawn out over, and the longest that makes it (sigma along, world units). */
static const float STRETCH = 0.1;
static const float SIGMA_ALONG_MOST = 10.0;
/** @brief Seconds a ripple takes to rise after its particle is seeded, and to sink before it ends. */
static const float FADE = 0.5;
/** @brief Sigmas out to which a ripple is drawn. */
static const float REACH = 1.8;

[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (id.x >= ParticleCount)
		return;
	const Particle p = Particles[id.x];
	if (p.Age >= p.Life)
		return;

	const float fade = saturate(p.Age / FADE) * saturate((p.Life - p.Age) / FADE);
	const float speed = length(p.Velocity);
	const float2 along = speed > 1.0 ? p.Velocity / speed : float2(1.0, 0.0);
	const float2 across = float2(-along.y, along.x);
	// In texels from here on
	const float sigmaAlong = clamp(speed * STRETCH, SIGMA_ACROSS, SIGMA_ALONG_MOST) / DetailTexel;
	const float sigmaAcross = SIGMA_ACROSS / DetailTexel;
	const float2 centre = (p.Position - WindowMin) / DetailTexel;
	const int reachAlong = int(ceil(REACH * sigmaAlong)), reachAcross = int(ceil(REACH * sigmaAcross));

	[loop] for (int a = -reachAlong; a <= reachAlong; a++)
	{
		[loop] for (int c = -reachAcross; c <= reachAcross; c++)
		{
			const int2 texel = int2(floor(centre + along * float(a) + across * float(c)));
			if (any(texel < 0) || any(texel >= int(DetailRes)))
				continue;
			// Weighed by the texel's own place in the ripple, so the ripple moves smoothly between texels
			const float2 d = float2(texel) + 0.5 - centre;
			const float u = dot(d, along) / sigmaAlong, v = dot(d, across) / sigmaAcross;
			const float weight = exp(-0.5 * (u * u + v * v)) * fade;
			InterlockedAdd(RippleSum[texel], int(round(weight * p.Strength * FIXED)));
			InterlockedAdd(CoverSum[texel], int(round(weight * FIXED)));
		}
	}
}
