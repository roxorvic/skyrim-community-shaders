#ifndef FLUIDFIELD_SWITCHES_HLSLI
#define FLUIDFIELD_SWITCHES_HLSLI

// Compile-time switches shared by more than one Fluid Field shader file (0 restores the behaviour before the feature)

// Bed kind 3 (BedCapture): a sample inside a solid at the water's level is a wall, never part of a water cell's bed; a
// down-facing face over the water's level is a roof, with the land's bed under it. Read by BedCapture, WaterCommon and
// WaterParticles
#ifndef SWE_BED_INSIDE
#	define SWE_BED_INSIDE 1
#endif

// WaterOutputCS writes coverage -1 on cells dry over a bed at or over vanilla's level; the water shader (SimFilm) then keeps
// the pixel's own film there. Writer and reader both read this one define
#ifndef SWE_OBSTACLE_FILM
#	define SWE_OBSTACLE_FILM 1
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

#endif
