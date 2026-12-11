// The Water Sim's side of PBR Water's seam: the bodies of the hooks PBRWater.hlsli declares ("Water Sim"). Included at
// the end of PBRWater.hlsli when a top-level file included FluidField/WaterSurface.hlsli before it.
namespace PBRWater
{
	// Guards against bad data only: the sim's surface is shown as it is
	static const float FluidHeightLimit = 140.0;

	/// Fluid Field's share of the water here (FluidField::AreaWeight): in its area the water is its simulation's alone.
	/// Eased out toward the edge of the loaded cells, like the waves: past it the water is the flat LOD water, and the
	/// simulation's surface met it in a step.
	float FluidShare(float3 positionWS)
	{
		const float2 absXY = positionWS.xy + FrameBuffer::CameraPosAdjust.xy;
		return FluidField::AreaWeight(absXY) * LoadedGridFade(absXY);
	}

#if SWE_SHEET_REACH
	/// The particles' sheet share on the sim surface `surfaceZ` it rises from (the detail pass keeps a sheet within that
	/// water's run-up), not on one above it: their detail is 2D, so a lower body's sheet is not an upper plane's. Fades over
	/// two sheet thicknesses (WaterParticles.hlsli SHEET_THICKNESS)
	float SheetShare(FluidField::Detail detail, float surfaceZ)
	{
		return detail.sheet * (1.0 - smoothstep(0.0, 9.0, surfaceZ - detail.sheetLevel));
	}
#else
	/// The particles' sheet share where its level is this plane's: their detail is 2D, so a sheet on a rock top or
	/// overhang above the river is not the river's (the same rule as SplineHeight's for the sim's cells)
	float SheetShare(FluidField::Detail detail, float planeZ)
	{
		return detail.sheet * (1.0 - smoothstep(FluidField::LEVEL_MATCH.x, FluidField::LEVEL_MATCH.y, abs(detail.sheetLevel - planeZ)));
	}
#endif

	/// Fluid Field's water surface: its height above this draw's own still plane at the (undisplaced) position (units), and
	/// its slope; 0 outside the simulation.
	void FluidSurface(float3 positionWS, out float height, out float2 slope)
	{
		float4 surface;
		const float3 absPos = positionWS + FrameBuffer::CameraPosAdjust.xyz;
		const bool simulated = FluidField::SampleSurface(absPos, surface);
		height = simulated ? clamp(surface.z - absPos.z, -FluidHeightLimit, FluidHeightLimit) : 0.0;
		slope = simulated ? surface.xy : 0.0;
	}

	/// Fluid Field's water particles on top of its surface: their ripples (`ripples`: the share of them the mesh here is
	/// fine enough to carry; 1 for shading, which also takes their slope) and, where they carry a sheet of water the
	/// simulation's cells are too coarse for (over a low rock, through a narrow gap), the sheet's surface in place of the
	/// simulation's.
	void FluidDetail(float3 positionWS, float ripples, bool shading, inout float height, inout float2 slope)
	{
		const float3 absPos = positionWS + FrameBuffer::CameraPosAdjust.xyz;
		const FluidField::Detail detail = FluidField::SampleDetail(absPos.xy, shading);
#if SWE_SHEET_REACH
		height = lerp(height, clamp(detail.sheetLevel - absPos.z, -FluidHeightLimit, FluidHeightLimit), SheetShare(detail, absPos.z + height)) + detail.ripple * ripples;
#else
		height = lerp(height, clamp(detail.sheetLevel - absPos.z, -FluidHeightLimit, FluidHeightLimit), SheetShare(detail, absPos.z)) + detail.ripple * ripples;
#endif
		slope += detail.slope;
	}

	// On lakes and the sea his wind waves, shore train, ripples and wakes stay: the sim's water adds to them. Only on a
	// river (no waves of his there) is the surface the sim's alone.
	void SimFade(float3 positionWS, float river, inout float value) { value *= 1.0 - FluidShare(positionWS) * river; }
	void SimFade(float3 positionWS, float river, inout float2 value) { value *= 1.0 - FluidShare(positionWS) * river; }

	void SimContext(float3 positionWS, inout float depth)
	{
		const float fluidShare = FluidShare(positionWS);
		// The sim knows the rocks and placed meshes his terrain does not: over a rock's dry top the depth is 0
		if (fluidShare > 0.0)
			depth = lerp(min(depth, 1e4), FluidField::SampleFlowOutput(positionWS.xy + FrameBuffer::CameraPosAdjust.xy).w, fluidShare);
	}

	void SimDisplace(float3 positionWS, float spacing, bool motion, inout float current, inout float previous, inout float waves)
	{
		const float fluidShare = FluidShare(positionWS);
		float fluidHeight;
		float2 fluidSlope;
		FluidSurface(positionWS, fluidHeight, fluidSlope);
		const float simHeight = fluidHeight;
		// The particles' ripples only where the vertices are close enough together to carry them; the shading has them all
		FluidDetail(positionWS, 1.0 - smoothstep(6.0, 14.0, spacing), false, fluidHeight, fluidSlope);
		current += fluidHeight * fluidShare;
		waves += fluidHeight * fluidShare;  // so the per-pixel waterline counts the sim's water
		// Last frame's surface, so the water's motion vectors follow the sim (with the particles' detail as it is now)
		if (motion)
			previous += (clamp(FluidField::PreviousHeight(positionWS + FrameBuffer::CameraPosAdjust.xyz) - (positionWS.z + FrameBuffer::CameraPosAdjust.z), -FluidHeightLimit, FluidHeightLimit) + fluidHeight - simHeight) * fluidShare;
	}

	void SimLimit(inout float limit) { limit += FluidHeightLimit; }

#if SWE_PLANE_END_DISCARD
	/// Whether the sim ends this plane at the still-plane position: past a falls' crest or where it has no water
	/// (PlaneHasWater), or where its surface lies beyond this plane's displacement (the mesh hangs at the limit there, not
	/// on the water, which another plane nearer its level draws). Both water passes discard there (Water.hlsl).
	bool SimEndsPlane(float3 positionWS)
	{
		if (FluidShare(positionWS) <= 0.0)
			return false;
		const float3 absPos = positionWS + FrameBuffer::CameraPosAdjust.xyz;
		if (!FluidField::PlaneHasWater(absPos, absPos.z))
			return true;
#	if SWE_ONE_SHORE
		float height;
		float2 slope;
		FluidSurface(positionWS, height, slope);
		return abs(height) >= FluidHeightLimit;
#	else
		return false;
#	endif
	}
#endif
}
