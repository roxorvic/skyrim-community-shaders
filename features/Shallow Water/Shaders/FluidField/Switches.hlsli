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

#endif
