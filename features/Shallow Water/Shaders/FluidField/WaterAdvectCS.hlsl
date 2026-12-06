// Fluid Field water, pass 2: the velocity's self-advection, momentum-conservative (Stelling & Duinmeijer 2003, as written
// out in Jeschke & Wojtan 2023, appendix A). Each face velocity is carried by the cell-centred mass flux upstream of it
// over the upwind face depth, so momentum moves with the same fluxes the height pass moves water with. The semi-Lagrangian
// advection it replaces conserved no momentum: water climbing a rock or crossing a drop lost its way on top and stalled.
// The carried differences are second order where the flow is smooth (minmod-limited): first-order upwind smears the flow
// like a fluid thick as syrup (a viscosity of speed x half a cell). SECOND_ORDER 0 is first order again, as the paper's
// own bulk solver is (Jeschke & Wojtan 2023, 4.2). Not yet judged on its own: both times it was blamed for ridges and
// holes, those turned out to be something else (the old bed; water drawn over dry cells and a discard in the water pass).

#include "FluidField/WaterCommon.hlsli"

Texture2D<float2> VelocityIn : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float2> VelocityOut : register(u0);

float D(int2 logical)
{
	return LoadDepth(Depth, logical);
}

float2 V(int2 logical)
{
	return LoadClamped(VelocityIn, logical);
}

/** @brief Upwind depth on the face between cell a (behind) and cell b (ahead) for a velocity along it. */
float FaceDepth(float velocity, float depthA, float depthB)
{
	return velocity > 0.0 ? depthA : velocity < 0.0 ? depthB :
	                                                  0.5 * (depthA + depthB);
}

/** @brief x mass flux through the west face of a cell, and y through its south face. */
float FluxX(int2 c)
{
	const float u = V(c).x;
	return u * FaceDepth(u, D(c + int2(-1, 0)), D(c));
}

float FluxY(int2 c)
{
	const float v = V(c).y;
	return v * FaceDepth(v, D(c + int2(0, -1)), D(c));
}

/** @brief Share of the limited slope used to reconstruct a face's two sides: 0.5 is second order, 0 first-order upwind. */
static const float SECOND_ORDER = 0.5;

float Minmod(float a, float b)
{
	return a * b <= 0.0 ? 0.0 : (abs(a) < abs(b) ? a : b);
}

/**
 * @brief The upwind difference of a velocity component at a face along a_step, for a carrying flux of a_flux's sign: the
 * difference of its values at the face's two sides, each reconstructed from upstream with a minmod-limited slope (first
 * order at fronts, walls and extrema, where the limiter drops the slope).
 */
float UpwindDifference(int2 c, int2 a_step, uint a_component, float a_flux)
{
	const float sign = a_flux >= 0.0 ? 1.0 : -1.0;
	const int2 up = a_flux >= 0.0 ? -a_step : a_step;
	const float u0 = V(c)[a_component], u1 = V(c + up)[a_component], u2 = V(c + 2 * up)[a_component], d1 = V(c - up)[a_component];
	const float downSide = u0 + SECOND_ORDER * Minmod(u0 - u1, d1 - u0);
	const float upSide = u1 + SECOND_ORDER * Minmod(u1 - u2, u0 - u1);
	return sign * (downSide - upSide);
}

/**
 * @brief The convection of one face velocity. a_along / a_across: its own axis and the other; a_west is the cell on the
 * face's behind side (the face is between it and a_east). Returns the new velocity.
 */
float Advect(int2 a_east, int2 a_along, int2 a_across, uint a_component)
{
	const int2 west = a_east - a_along;
	const float here = V(a_east)[a_component];
	const float hW = D(west), hE = D(a_east);
	// Only between wet cells: a face onto a dry one is the velocity pass's (closed or filling)
	if (hW <= WetThreshold || hE <= WetThreshold)
		return here;
	const float hFace = max(FaceDepth(here, hW, hE), WetThreshold);

	// Along: the mass flux at the upstream cell's centre (the mean of its two faces) carries the upwind difference
	const bool xAxis = a_component == 0;
	const float qUp = here >= 0.0 ? 0.5 * ((xAxis ? FluxX(west) : FluxY(west)) + (xAxis ? FluxX(a_east) : FluxY(a_east))) :
	                                0.5 * ((xAxis ? FluxX(a_east) : FluxY(a_east)) + (xAxis ? FluxX(a_east + a_along) : FluxY(a_east + a_along)));
	const float dAlong = UpwindDifference(a_east, a_along, a_component, here);

	// Across: the other component's flux at this face (the mean of the four around it)
	const float qAcross = 0.25 * ((xAxis ? FluxY(west) : FluxX(west)) + (xAxis ? FluxY(a_east) : FluxX(a_east)) +
									 (xAxis ? FluxY(west + a_across) : FluxX(west + a_across)) + (xAxis ? FluxY(a_east + a_across) : FluxX(a_east + a_across)));
	const float dAcross = UpwindDifference(a_east, a_across, a_component, qAcross);

	const float next = here - DeltaTime / CellSize * qUp / hFace * dAlong -
	                   DeltaTime / CellSize * qAcross / hFace * dAcross;
	// Held between its neighbours, so a thin face (a small depth under a large flux) never overshoots
	const float lo = min(here, min(V(west)[a_component], V(a_east + a_along)[a_component]));
	const float hi = max(here, max(V(west)[a_component], V(a_east + a_along)[a_component]));
	return clamp(next, min(lo, V(a_east - a_across)[a_component]), max(hi, V(a_east + a_across)[a_component]));
}

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	const int2 logical = StorageToLogical(id);
	VelocityOut[id] = float2(Advect(logical, int2(1, 0), int2(0, 1), 0), Advect(logical, int2(0, 1), int2(1, 0), 1));
}
