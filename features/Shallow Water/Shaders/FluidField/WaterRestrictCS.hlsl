// Fluid Field water, two-way nesting (R6): after the near level steps and before the far level does, the near level's water
// replaces the far level's on the far cells it covers (restriction, as AGRIF's update step), so what happens near (wakes,
// the falls' inflow, its level) runs on in the far level. Volume-exact: a far cell's depth is its near cells' mean; a far
// face's velocity is its near faces' depth-weighted mean, so it carries their summed flux. Far cells under the near sponge
// keep their own state (the sponge pulls the near water there toward it; fed back, the far level would read itself).
// Every other far texel is copied through. One dispatch over the far grid into its other ping-pong layer.

cbuffer RestrictCB : register(b0)
{
	int2 FineGridMin;    // World cell of the near level's logical texel (0, 0), as it was last stepped
	uint FineRes;        // Near texels per side, a power of two
	uint Ratio;          // Near cells per far cell along each axis; the two lattices share the world origin
	int2 CoarseGridMin;  // World cell of the far level's logical texel (0, 0), as it was last stepped
	uint CoarseRes;      // Far texels per side, a power of two
	uint FineMargin;     // Near cells from the near level's edge left out: its sponge
};

Texture2D<float> FineDepth : register(t0);
Texture2D<float2> FineVelocity : register(t1);  // Staggered: u on the west face, v on the south face
Texture2D<float> CoarseDepth : register(t2);
Texture2D<float2> CoarseVelocity : register(t3);
RWTexture2D<float> DepthOut : register(u0);
RWTexture2D<float2> VelocityOut : register(u1);

// The far cell takes its near cells' mean wet surface and a far face their summed upwind flux (0: their mean depth and
// depth-weighted velocity, which sank the far level under a rocky near bed). Not volume-exact: the far bed is not the near's
#ifndef SWE_RESTRICT_SURFACE
#	define SWE_RESTRICT_SURFACE 1
#endif
#if SWE_RESTRICT_SURFACE
Texture2D<float2> FineCellMap : register(t4);    // x the near cell's bed
Texture2D<float2> CoarseCellMap : register(t5);  // x the far cell's bed
static const float WET = 1.0;                    // WaterParams::wetThreshold
#endif

/** @brief Both levels are toroidal over world cells: world cell c lives in storage texel c mod Res. */
uint2 FineTexel(int2 a_cell)
{
	return uint2(a_cell & int(FineRes - 1));
}

/** @brief The far cell lies wholly inside the near level, clear of its sponge. */
bool Covered(int2 a_coarse)
{
	const int2 lo = a_coarse * int(Ratio) - FineGridMin;
	return all(lo >= int(FineMargin)) && all(lo + int(Ratio) <= int(FineRes - FineMargin));
}

#if SWE_RESTRICT_SURFACE
uint2 CoarseTexel(int2 a_cell)
{
	return uint2(a_cell & int(CoarseRes - 1));
}

/** @brief The far cell's depth: under its near cells' mean wet surface where it is covered, else its own. */
float RestrictedDepth(int2 a_coarse)
{
	float depth = CoarseDepth[CoarseTexel(a_coarse)];
	if (Covered(a_coarse)) {
		const int2 fine = a_coarse * int(Ratio);
		float eta = 0.0, wet = 0.0;
		for (uint y = 0; y < Ratio; y++)
			for (uint x = 0; x < Ratio; x++) {
				const uint2 t = FineTexel(fine + int2(x, y));
				if (FineDepth[t] > WET) {
					eta += FineCellMap[t].x + FineDepth[t];
					wet += 1.0;
				}
			}
		depth = wet > 0.0 ? max(eta / wet - CoarseCellMap[CoarseTexel(a_coarse)].x, 0.0) : 0.0;
	}
	return depth;
}

/** @brief The far face across a_axis (component a_k) carries its Ratio near faces' upwind flux at its own upwind depth. */
float FaceVelocity(int2 a_coarse, int2 a_axis, uint a_k)
{
	const int2 fine = a_coarse * int(Ratio);
	float flux = 0.0;
	for (uint i = 0; i < Ratio; i++) {
		const int2 f = fine + int(i) * a_axis.yx;
		const float u = a_k == 0 ? FineVelocity[FineTexel(f)].x : FineVelocity[FineTexel(f)].y;
		flux += u * FineDepth[FineTexel(u > 0.0 ? f - a_axis : f)];
	}
	const float h = RestrictedDepth(flux > 0.0 ? a_coarse - a_axis : a_coarse);
	return h > WET ? flux / (float(Ratio) * h) : 0.0;
}
#else
/** @brief The depth-weighted mean of the Ratio near faces on the far cell's face across a_axis (component a_k). */
float FaceVelocity(int2 a_fine, int2 a_axis, uint a_k)
{
	float flux = 0.0, weight = 0.0;
	for (uint i = 0; i < Ratio; i++) {
		const int2 f = a_fine + int(i) * a_axis.yx;
		const float h = 0.5 * (FineDepth[FineTexel(f - a_axis)] + FineDepth[FineTexel(f)]);
		flux += h * (a_k == 0 ? FineVelocity[FineTexel(f)].x : FineVelocity[FineTexel(f)].y);
		weight += h;
	}
	return weight > 0.0 ? flux / weight : 0.0;
}
#endif

[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= CoarseRes))
		return;
	const int2 coarse = CoarseGridMin + ((int2(id) - CoarseGridMin) & int(CoarseRes - 1));
	const int2 fine = coarse * int(Ratio);

	float depth = CoarseDepth[id];
	float2 velocity = CoarseVelocity[id];
	const bool covered = Covered(coarse);
#if SWE_RESTRICT_SURFACE
	if (covered)
		depth = RestrictedDepth(coarse);
	if (covered || Covered(coarse - int2(1, 0)))
		velocity.x = FaceVelocity(coarse, int2(1, 0), 0);
	if (covered || Covered(coarse - int2(0, 1)))
		velocity.y = FaceVelocity(coarse, int2(0, 1), 1);
#else
	if (covered) {
		float sum = 0.0;
		for (uint y = 0; y < Ratio; y++)
			for (uint x = 0; x < Ratio; x++)
				sum += FineDepth[FineTexel(fine + int2(x, y))];
		depth = sum / float(Ratio * Ratio);
	}
	// The west and south faces, also on the covered area's rim: the far level then moves the near level's flux across it
	if (covered || Covered(coarse - int2(1, 0)))
		velocity.x = FaceVelocity(fine, int2(1, 0), 0);
	if (covered || Covered(coarse - int2(0, 1)))
		velocity.y = FaceVelocity(fine, int2(0, 1), 1);
#endif
	DepthOut[id] = depth;
	VelocityOut[id] = velocity;
}
