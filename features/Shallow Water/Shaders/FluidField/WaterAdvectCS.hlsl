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

#if SWE_MOMENTUM_FLUX
// Floor of the predicted depth in the final division (Kurganov & Petrova 2007's epsilon), in world units. A small a-priori
// number, not the wet threshold: that one stalls a dry front (the thin face's velocity is scaled by 2h^2/(h^2 + eps^2))
static const float KP_EPS = 0.5;

/** @brief Share of the limited slope used to reconstruct a face's two sides: 0.5 is second order, 0 first-order upwind. */
static const float SECOND_ORDER = 0.5;

float Minmod(float a, float b)
{
	return a * b <= 0.0 ? 0.0 : (abs(a) < abs(b) ? a : b);
}

/** @brief The mass flux through the west (x) or south (y) face of cell c, the one the height pass moves. */
float MassFluxComp(int2 c, uint a_component)
{
	return a_component == 0 ? MassFluxX(Depth, VelocityIn, c) : MassFluxY(Depth, VelocityIn, c);
}

/**
 * @brief The component's value at the point between faces k and k + 1 along a_step (face 0 is a_east), reconstructed from
 * the upwind side when a_positive (the carrying flux's sign), each side with a minmod-limited slope.
 */
float Reconstruct(int2 a_east, uint a_component, int2 a_step, int a_k, bool a_positive)
{
	const float v0 = V(a_east + a_k * a_step)[a_component], v1 = V(a_east + (a_k + 1) * a_step)[a_component];
	const float vBehind = V(a_east + (a_k - 1) * a_step)[a_component], vPast = V(a_east + (a_k + 2) * a_step)[a_component];
	const float forward = v0 + SECOND_ORDER * Minmod(v0 - vBehind, v1 - v0);
	const float backward = v1 + SECOND_ORDER * Minmod(v1 - vPast, v0 - v1);
	return a_positive ? forward : backward;
}

#	if SWE_EDDY_VISCOSITY
/** @brief Cell's eddy viscosity (WaterCommon's CellTurbulence), by logical cell. */
float Nu(int2 c)
{
	return CellTurbulence(VelocityIn, Depth, c).nu;
}

/**
 * @brief B8: the conservative depth-weighted mixing of one face's momentum, sum over neighbour faces of nu_e h_e (u_nb - u) /
 * dx^2. Along its axis the link sits at a cell (its depth and viscosity); across, between the two faces (their mean). Only
 * links between wet cells count: a dry cell or a wall (depth 0) closes it.
 */
float EddyMixing(int2 a_east, int2 a_along, int2 a_across, uint a_component)
{
	const int2 west = a_east - a_along;
	const float here = V(a_east)[a_component];
	const float hW = D(west), hE = D(a_east);
	const float wet = WetThreshold;
	float sum = 0.0;
	// Along: the cell ahead of the face (link to the face past it), the cell behind (link to the face before it)
	const float hEE = D(a_east + a_along), hWW = D(west - a_along);
	if (hE > wet && hEE > wet)
		sum += Nu(a_east) * hE * (V(a_east + a_along)[a_component] - here);
	if (hW > wet && hWW > wet)
		sum += Nu(west) * hW * (V(a_east - a_along)[a_component] - here);
	// Across: the faces beside it, each over its own two cells
	const float nuOwn = 0.5 * (Nu(west) + Nu(a_east)), hOwn = 0.5 * (hW + hE);
	[unroll] for (int s = -1; s <= 1; s += 2)
	{
		const int2 off = s * a_across;
		const float hA = D(west + off), hB = D(a_east + off);
		if (hW > wet && hE > wet) {
			if (hA > wet && hB > wet)
				sum += 0.5 * (nuOwn + 0.5 * (Nu(west + off) + Nu(a_east + off))) * 0.5 * (hOwn + 0.5 * (hA + hB)) * (V(a_east + off)[a_component] - here);
			else
				sum += 0.5 * nuOwn * hOwn * (0.0 - here);
		}
	}
	return 2.5 * sum / (CellSize * CellSize);
}
#	endif

/**
 * @brief The new velocity of one face (a_east is the cell ahead of it, a_along / a_across its own axis and the other): the
 * momentum flux form (Stelling & Duinmeijer 2003) over the two cells' centres. The momentum h*u of the face's control volume
 * moves with the same mass fluxes the height pass uses; the new u is that momentum over the predicted new depth h*.
 */
float Advect(int2 a_east, int2 a_along, int2 a_across, uint a_component)
{
	const int2 west = a_east - a_along;
	const float here = V(a_east)[a_component];
	const float dtdx = DeltaTime / CellSize;
	const uint across = 1 - a_component;

	// Mass fluxes along the face's axis at the cells west, ahead and past it; across it at the corners
	const float qW = MassFluxComp(west, a_component), qE = MassFluxComp(a_east, a_component), qEE = MassFluxComp(a_east + a_along, a_component);
	const float qLs = MassFluxComp(west, across), qLn = MassFluxComp(west + a_across, across);
	const float qRs = MassFluxComp(a_east, across), qRn = MassFluxComp(a_east + a_across, across);

	// Predicted depth at the face, from the depth each of its two cells has after the height pass
	const float hLs = D(west) - dtdx * (qE - qW + qLn - qLs);
	const float hRs = D(a_east) - dtdx * (qEE - qE + qRn - qRs);
	const float hstar = 0.5 * (hLs + hRs);

	const float qbL = 0.5 * (qW + qE), qbR = 0.5 * (qE + qEE);
	const float qN = 0.5 * (qLn + qRn), qS = 0.5 * (qLs + qRs);
	const float usL = Reconstruct(a_east, a_component, a_along, -1, qbL >= 0.0);
	const float usR = Reconstruct(a_east, a_component, a_along, 0, qbR >= 0.0);
	const float usN = Reconstruct(a_east, a_component, a_across, 0, qN >= 0.0);
	const float usS = Reconstruct(a_east, a_component, a_across, -1, qS >= 0.0);

	const float hbar = 0.5 * (D(west) + D(a_east));
	float hu = hbar * here - dtdx * ((qbR * usR - qbL * usL) + (qN * usN - qS * usS));
#	if SWE_EDDY_VISCOSITY
	hu += DeltaTime * EddyMixing(a_east, a_along, a_across, a_component);
#	endif
	const float next = 2.0 * hstar * hu / (hstar * hstar + max(hstar * hstar, KP_EPS * KP_EPS));

	// Only where water goes: a face onto a dry cell is the velocity pass's (closed or filling)
#	if SWE_HR_WETTING
	if (hstar <= 0.0)
#	else
	if (D(west) <= WetThreshold || D(a_east) <= WetThreshold)
#	endif
		return here;
#	if SWE_ADV_CLAMP
	const float lo = min(here, min(V(west)[a_component], V(a_east + a_along)[a_component]));
	const float hi = max(here, max(V(west)[a_component], V(a_east + a_along)[a_component]));
	return clamp(next, min(lo, V(a_east - a_across)[a_component]), max(hi, V(a_east + a_across)[a_component]));
#	else
	return next;
#	endif
}
#else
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
#endif

[numthreads(FLUIDFIELD_GROUP_SIZE, FLUIDFIELD_GROUP_SIZE, 1)] void main(uint2 id : SV_DispatchThreadID) {
	if (any(id >= GridRes))
		return;

	const int2 logical = StorageToLogical(id);
	VelocityOut[id] = float2(Advect(logical, int2(1, 0), int2(0, 1), 0), Advect(logical, int2(0, 1), int2(1, 0), 1));
}
