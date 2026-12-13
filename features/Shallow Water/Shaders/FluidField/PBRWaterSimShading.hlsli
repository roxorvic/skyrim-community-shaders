// The Water Sim's side of PBR Water's seam, pixel stage: SimSurface (Shading.hlsli's hook) and what Water.hlsl calls.
// Included at the end of Shading.hlsli when a top-level file included FluidField/WaterSurface.hlsli first.
namespace PBRWater
{
	/**
	 * The same over Fluid Field's water, whose surface the heightfield does not hold: marched against the simulation's own
	 * surface (its near level, eased out toward that level's edge; nothing past it). Never `valid`: what is measured here
	 * dims the sun's light and glint, but the water's own glow keeps its estimate, the same inside the level and out.
	 */
	SunThroughWaves FluidSunPath(float3 positionWS, float3 toSun, float jitter)
	{
		SunThroughWaves o;
		o.path = 0.0;
		o.visible = 1.0;
		o.valid = false;
		float3 absPos = positionWS + FrameBuffer::CameraPosAdjust.xyz;
		float top;
		if (toSun.z < 0.02 || !FluidField::NearSurfaceHeight(absPos.xy, top))
			return o;
		// The sim's water stands no higher than this over a point of its surface nearby: the march ends there
		static const float Rise = 0.6 * UnitsPerMetre;
		float3 dir = normalize(toSun);
		float reach = min(Rise / dir.z, 8.0 * UnitsPerMetre);
		static const uint Steps = 8;
		float stepLength = reach / Steps;
		// The surface here is the smoothed one, the march's the cells' own: the bias covers the difference
		static const float Bias = 0.07 * UnitsPerMetre;
		static const float Soft = 0.05 * UnitsPerMetre;
		float path = 0.0;
		[loop] for (uint i = 0; i < Steps; i++)
		{
			float3 p = absPos + dir * ((i + jitter) * stepLength);
			if (FluidField::NearSurfaceHeight(p.xy, top))
				path += saturate((top - p.z - Bias) / Soft) * stepLength;
		}
		o.path = path * FluidField::NearWeight(FluidField::NearLevel(), absPos.xy);
		o.visible = saturate(1.0 - o.path / (0.1 * UnitsPerMetre));
		return o;
	}

	/// Sim speeds (units/s) over which a river's own detail normals come back in the sim's area: none where its water
	/// stands, all where it runs (s44606 wet cells: p5 20, p50 69, p75 109)
	static const float2 SimDetailSpeed = float2(6.0, 75.0);
	/// The sim's foam (FlowOut.z) at which it starts to show and at which it is his full coverage: the old lobe look's
	/// measured mapping (FoamLook AERATION_PER_FOAM 1.2: lobes from ~0.17, full by ~0.67; a landing pool runs 0.1-0.65)
	static const float2 SimFoamCover = float2(0.20, 0.85);
#if SWE_CHURN
	/// Slope variance added under full foam cover (about a fresh breeze's)
	static const float SimChurnVariance = 0.03;
#endif

	void SimSurface(float4 waveParam, float footprint, inout SurfaceShading o)
	{
		const float fluidShare = FluidShare(waveParam.xyz);
		float fluidHeight;
		float2 fluidSlope;
		FluidSurface(waveParam.xyz, fluidHeight, fluidSlope);
#if SWE_SLOPE_FOOTPRINT
		// Slopes finer than the pixel's footprint alias (shimmer): the cells' fades out over one to two cells, the particles'
		// over one to two of their texels, and what fades widens the lobe instead (slope variance)
		const float2 footprintXY = waveParam.xy + FrameBuffer::CameraPosAdjust.xy;
		const float cellSize = lerp(SharedData::fluidFieldSettings.FarCellSize, SharedData::fluidFieldSettings.CellSize, FluidField::LevelInside(FluidField::NearLevel(), footprintXY));
		const float cellKeep = 1.0 - smoothstep(1.0, 2.0, footprint / max(cellSize, 1e-3));
		const float detailKeep = 1.0 - smoothstep(1.0, 2.0, footprint / max(SharedData::fluidFieldSettings.DetailTexel, 1e-3));
		float2 detailSlope = 0.0;
		FluidDetail(waveParam.xyz, 1.0, true, fluidHeight, detailSlope);
		const float lostVariance = 0.5 * (dot(fluidSlope, fluidSlope) * (1.0 - cellKeep) * (1.0 - cellKeep) + dot(detailSlope, detailSlope) * (1.0 - detailKeep) * (1.0 - detailKeep));
		fluidSlope = fluidSlope * cellKeep + detailSlope * detailKeep;
		o.baseVariance += lostVariance * (fluidShare * Ripple1.y) * (fluidShare * Ripple1.y);
#else
		FluidDetail(waveParam.xyz, 1.0, true, fluidHeight, fluidSlope);
#endif
		// On a river none of his ripple simulation (lakes keep it); the sim's slope by his Ripple Normal Strength: it stands in for his ripples here
		const float fluidRiver = fluidShare * waveParam.w;
#if SWE_NEAR_HANDOVER
		// ...where its near level resolves the surface: over the far level's cells (metres across) his ripples and detail stay
		const float handOver = fluidRiver * FluidField::LevelInside(FluidField::NearLevel(), waveParam.xy + FrameBuffer::CameraPosAdjust.xy);
#else
		const float handOver = fluidRiver;
#endif
		o.ripple = o.ripple * (1.0 - handOver) + fluidSlope * (fluidShare * Ripple1.y);
		// The sim's surface counts for the per-pixel waterline (Water.hlsl pbrFilm) and the crest
		o.height += fluidHeight * fluidShare;
		o.crest += fluidHeight * fluidShare;
		const float2 absXY = waveParam.xy + FrameBuffer::CameraPosAdjust.xy;
		const float4 simFlow = FluidField::SampleFlowOutput(absXY);
		// A river's flowmap normals are its running texture: kept where the sim's water runs, calm where it stands
#if SWE_CHURN
		// ...and where its foam covers (a landing's churn, rapids), which also roughens it
		const float churnCover = saturate((simFlow.z - SimFoamCover.x) / (SimFoamCover.y - SimFoamCover.x)) * fluidShare;
		o.detailScale *= 1.0 - handOver * (1.0 - max(max(smoothstep(SimDetailSpeed.x, SimDetailSpeed.y, length(simFlow.xy)), 0.25), churnCover));
		o.baseVariance += SimChurnVariance * churnCover;
#else
		o.detailScale *= 1.0 - handOver * (1.0 - max(smoothstep(SimDetailSpeed.x, SimDetailSpeed.y, length(simFlow.xy)), 0.25));
#endif
		// No wind wave stirs a river's bed in the sim's area: his resuspension and stirred sediment take both from here
		o.fetchRatio *= 1.0 - fluidRiver;
		o.breakStage *= 1.0 - fluidRiver;
		// The sim's foam drawn as his: his lace, Enable Foam and the bubbles under it
		o.breakerFoam = max(o.breakerFoam, saturate((simFlow.z - SimFoamCover.x) / (SimFoamCover.y - SimFoamCover.x)) * fluidShare);
		if (fluidShare > 0.0)
			o.foamFlow = simFlow.xy * fluidShare;
		// His lace rides on the water at laceXY; with his waves off it is never set
		if (!WavesActive())
			o.laceXY = absXY;
	}

	/// On a river in the sim's area the water shadows itself by the sim's own surface (FluidSunPath): the heightfield holds his waves only.
	void SimSunPath(float4 waveParam, float3 positionWS, float3 toSun, float jitter, inout SunThroughWaves sun)
	{
		const float fluidShare = FluidShare(waveParam.xyz) * waveParam.w;
		[branch] if (fluidShare > 0.0)
		{
			const SunThroughWaves fluidSun = FluidSunPath(positionWS, toSun, jitter);
			sun.path = lerp(sun.path, fluidSun.path, fluidShare);
			sun.visible = lerp(sun.visible, fluidSun.visible, fluidShare);
			sun.valid = sun.valid && fluidShare < 0.5;
		}
	}

	/// How far a pixel's own film may stand over the sim's depth (its cells step along a shore: past this the ground's own
	/// line ends the water, not their teeth) and under it (a steep bank right behind a deep cell left dry flecks), units
	static const float FilmSlack = 0.04 * UnitsPerMetre;
	static const float FilmUnder = 0.12 * UnitsPerMetre;

	/// In Fluid Field's area water is only where its simulation has some, or its particles carry a sheet. Over its dry cells the surface it hands over is
	/// the level of the water beside them (so the mesh never drains into a wall), and wherever the ground behind the pixel
	/// lay under that level, lower than the sim's bed for the cell, it was drawn as a loose patch of water on the bank
	void SimFilm(float3 waveParamXYZ, inout float film)
	{
		const float pbrFluidShare = FluidShare(waveParamXYZ);
		if (pbrFluidShare > 0.0) {
			const float2 pbrAbsXY = waveParamXYZ.xy + FrameBuffer::CameraPosAdjust.xy;
			const FluidField::Detail pbrDetail = FluidField::SampleDetail(pbrAbsXY, false);
			// (a sheet's film is the pixel's own, its surface over the ground behind it: the sheet only lets it show, eased in)
			const float simDepth = FluidField::SampleFlowOutput(pbrAbsXY).w;
#if SWE_SHEET_REACH
			float simHeight;
			float2 simSlope;
			FluidSurface(waveParamXYZ, simHeight, simSlope);
			const float simFilm = max(simDepth, SheetShare(pbrDetail, waveParamXYZ.z + FrameBuffer::CameraPosAdjust.z + simHeight) * 0.3 * UnitsPerMetre);
#else
			const float simFilm = max(simDepth, SheetShare(pbrDetail, waveParamXYZ.z + FrameBuffer::CameraPosAdjust.z) * 0.3 * UnitsPerMetre);
#endif
			// Raised to the sim's depth only where the ground stood over the plane (dry flecks), never thickening a film the pixel already has
			const float bounded = film <= 0.0 ? clamp(film, simDepth - FilmUnder, simFilm + FilmSlack) : min(film, simFilm + FilmSlack);
#if SWE_OBSTACLE_FILM
			// Over the sim's obstacle-dry cells its bed is coarser than the ground behind the pixel: the pixel's own film stands there
			film = lerp(film, bounded, pbrFluidShare * (1.0 - FluidField::ObstacleDryShare(pbrAbsXY)));
#else
			film = lerp(film, bounded, pbrFluidShare);
#endif
#if !SWE_PLANE_END_DISCARD
			// The plane also ends where the sim's water has left it: past a falls' crest (WaterOutputCS PastCrest), or without
			// SWE_ONE_SHORE over the next pool down; from there the falls' sheet is the water. Never by a discard in this pass alone: the blend
			// then composites whatever an old frame left in this target (stale patches); SWE_PLANE_END_DISCARD discards in both
			if (!FluidField::PlaneHasWater(waveParamXYZ + FrameBuffer::CameraPosAdjust.xyz, waveParamXYZ.z + FrameBuffer::CameraPosAdjust.z))
				film = min(film, 0.0);
#	if SWE_ONE_SHORE
			// ...and where the sim's surface lies beyond this plane's displacement (FluidHeightLimit): the mesh hangs at the
			// limit there, not on the water, which another plane nearer its level draws
			float reachHeight;
			float2 reachSlope;
			FluidSurface(waveParamXYZ, reachHeight, reachSlope);
			if (abs(reachHeight) >= FluidHeightLimit)
				film = min(film, 0.0);
#	endif
#endif
		}
	}
}
