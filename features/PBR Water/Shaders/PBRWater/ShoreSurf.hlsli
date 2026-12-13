#ifndef __PBR_WATER_SHORE_SURF_HLSLI__
#define __PBR_WATER_SHORE_SURF_HLSLI__

// PBR Water - the surf simulation under the shore wave train (ComposeSurf). Part of PBRWater.hlsli, included where it
// stands in the wave program; not included on its own.

namespace PBRWater
{
	// The surf simulation: the broken wave's own water through the inner surf and up the beach (Hibberd and Peregrine
	// 1979; Shen and Meyer 1963): the shallow water equations with wetting and drying on a camera-centred grid
	// (ShoreFoamCS lays out what the waves bring, SwashStepCS steps it, SwashOutCS packs it for the draws).
	//
	// The hand-over is one band fixed in space by the depth against the waves' height and the slope the rays run up
	// (SurfSharesAt): from where a mean wave's bore has formed to where its tube has settled into it, the simulation
	// is let go of the train's waves and the drawn surface passes from the train to it (ComposeSurf). Past the grid
	// the train runs to the waterline and ends there.
	//
	// The sheet's edge is found per pixel: the mesh lies on the sand wherever the water can reach (DisplaceSurface), the
	// stencil pass keeps what the water covers (AboveWaterline), and the colour pass finds the exact edge (Water.hlsl).

	/// Water shallower than this (units, 3 mm) is the sand's wet sheen, not water.
	static const float SwashMinDepth = 0.003 * UnitsPerMetre;

	/**
	 * The break ratio (ShoreBreakRatio: 1 where a wave of the sea's mean height breaks, growing about as depth^-5/4
	 * inshore of that) at which the mean wave's depth has fallen to `share` of the depth its bore forms at, on the
	 * context's ray: ShoreBreakerStage's bore (stage 0.80) inverted, past the plunge and the tube's collapse (Galvin's
	 * plunge distance and half of it again, shorter for a spiller). Share 0.5 is stage 0.90, the tube settled into the
	 * bore. Some 1.1 to 2.7 on a 1:50 beach, 2.4 to 5.7 on a 1:5 one.
	 */
	float SurfBandRatio(WaveContext ctx, float share)
	{
		float m = clamp(ctx.shore.slope, 0.01, 0.3);
		float plunge = max(4.0 - 9.25 * m, 2.0) * lerp(0.35, 1.0, ShoreBreakerPlunging(ShoreBreakerIribarren(ctx)));
		float formed = max(1.0 - 1.5 * plunge * ShoreBreakerLimit * m, 0.05);
		return pow(share * formed, -1.25);
	}

	/// How the train and the surf simulation share the water at a point.
	struct SurfShares
	{
		float incoming;  // 0..1 the simulation takes the train's incoming waves here
		float outgoing;  // 0..1 and gives up what it sends back out to sea: where the train alone is the water
		float drawn;     // 0..1 share of the simulation in the drawn surface
	};

	/// The shares at the context's point, absolute `absXY`: a function of the place only (the depth and the sea arriving there).
	SurfShares SurfSharesAt(WaveContext ctx, float2 absXY)
	{
		SurfShares o;
		// Up the beach the simulation is all the water.
		o.incoming = 0.0;
		o.outgoing = 0.0;
		o.drawn = 1.0;
		[branch] if (ctx.elevation < 0.0)
		{
			// One band: seaward of it the simulation is held to the train (both invariants), so the two agree where the
			// drawn surface starts passing to it; across it the simulation runs free as it takes the surface over.
			float ratio = ShoreBreakRatio(ctx.shoreHeight * ctx.damping * MetresPerUnit, ctx.depth * MetresPerUnit);
			float band = smoothstep(SurfBandRatio(ctx, 1.0), SurfBandRatio(ctx, 0.5), ratio);
			o.incoming = 1.0 - band;
			o.outgoing = 1.0 - band;
			o.drawn = band;
		}
#if defined(FLUIDFIELD_WATERSURFACE_HLSLI)
		SimFade(float3(absXY - FrameBuffer::CameraPosAdjust.xy, 0.0), SWE_SURF_SIM_FADE ? 1.0 : ctx.river, o.drawn);
#endif
		return o;
	}

	/**
	 * The surf's output (SwashOutCS) at grid `uv`. At high frame rates the surf runs every other frame and the last two
	 * outputs are blended (ShoreSimulation::GetFoamBlendCode): Shore0.z is the newest slice * 2 + its weight, Shore2.z the
	 * texels the grid scrolled from the older one, packed (x + 2048) * 4096 + (y + 2048).
	 */
	float4 SurfSample(float2 uv)
	{
		float slice = Shore0.z >= 2.0 ? 1.0 : 0.0;
		float weight = Shore0.z - 2.0 * slice;
		float4 result = ShoreFoamTexture.SampleLevel(LinearClampSampler, float3(uv, slice), 0);
		[branch] if (weight < 0.999)
		{
			uint w, h, slices;
			ShoreFoamTexture.GetDimensions(w, h, slices);
			uint code = (uint)Shore2.z;
			float2 shift = float2(code / 4096u, code % 4096u) - 2048.0;
			float4 older = ShoreFoamTexture.SampleLevel(LinearClampSampler, float3(uv + shift / float2(w, h), 1.0 - slice), 0);
			result = lerp(older, result, weight);
		}
		return result;
	}

	/// The surf's newest output at texel `c`.
	float4 SurfLoad(int2 c)
	{
		return ShoreFoamTexture.Load(int4(c, Shore0.z >= 2.0 ? 1 : 0, 0));
	}

	/// The surf simulation's grid coordinates of absolute `absXY` (Foam2), and whether they are inside it.
	bool ShoreGridUV(float2 absXY, out float2 uv)
	{
		uv = (absXY - Foam2.xy) * Foam2.z;
		return Foam2.w > 0.5 && all(uv > 0.0) && all(uv < 1.0);
	}

	/// The shore's foam (SwashStepCS) at absolute `absXY`, 0..1, fading out over the grid's border; 0 outside it.
	float ShoreFoamField(float2 absXY)
	{
		float2 uv;
		float foam = 0.0;
		[branch] if (ShoreGridUV(absXY, uv))
			foam = saturate(SurfSample(uv).w) * BorderFade(uv);
		return foam;
	}

	/**
	 * The shore's foam coverage `coverage` (0..1), broken into the lace whitewater drains into
	 * (PBRWaterFoamLace): a share `coverage` of the water is white, in bubble rafts around open holes, at most nine
	 * tenths of it. Two layers of the map, a 6 m tile and a 2.2 m one turned across it, hide its repeats; they slide
	 * slowly past each other, so the lace bursts and re-forms. Where the pixel is too coarse for the rafts the coverage is
	 * drawn at the rafts' mean thickness: the map's mips tend to its mean, and the cut eases to that with them.
	 * @param laceXY    the water's undisplaced absolute position: the lace rides on the water
	 * @param footprint the pixel's footprint on the undisplaced water (units)
	 */
	float ShoreFoamLace(float coverage, float2 laceXY, float footprint)
	{
		// Even a fresh bore's foam is a raft of bubbles with bursts open in it, never a sheet: full coverage leaves the
		// map's widest holes (a fifth of the water) open, so the foam keeps its texture and its relief to be lit by. With
		// a tenth open, a bore's front read as one flat white strip.
		coverage = min(coverage, 0.8);
		float drawn = coverage;
		[branch] if (coverage > 0.0)
		{
			static const float Tile = 6.0 * UnitsPerMetre;  // PBRWaterFoamLace::TileMetres
			static const float Texel = Tile / 256.0;        // PBRWaterFoamLace::Size
			static const float Second = 0.37;               // the second layer's tile, in tiles
			static const float Drift = 1.0 / 400.0;         // tiles a second: a whole number of tiles a day (the clock wraps daily)
			float t = Optics0.z * Drift;                    // ClarityTime, defined further on
			float2 uvA = laceXY / Tile + float2(t, 0.5 * t);
			float2 uvB = mul(float2x2(0.8, -0.6, 0.6, 0.8), laceXY) / (Second * Tile) + float2(0.31 - 0.5 * t, 0.17 + t);
			float lod = log2(max(footprint / Texel, 1.0));
			float a = FoamLaceTexture.SampleLevel(OceanSampler, uvA, lod).x;
			float b = FoamLaceTexture.SampleLevel(OceanSampler, uvB, lod - log2(Second)).x;
			// 0.7 a + 0.3 b of two uniform maps, back to uniform through its distribution (a trapezoid).
			static const float WA = 0.7, WB = 0.3;
			float s = WA * a + WB * b;
			float level = s < WB ? s * s / (2.0 * WA * WB) : (s < WA ? (s - 0.5 * WB) / WA : 1.0 - (1.0 - s) * (1.0 - s) / (2.0 * WA * WB));
			// The rafts' edges: soft over 0.08 of coverage close up. Each mip averages the walls and holes it merges, so its
			// levels crowd towards the mean and a fixed cut would turn the coarse noise left in them into hard flat blobs: the
			// cut widens by the footprint a mip spans, so the share drawn white stays the coverage. From one texel to the next
			// the map's level changes by 0.13 on average at full size and about 0.2 in its first mips (more across the rafts'
			// walls): where a texel is about a pixel, a narrower cut snaps each texel to white or open, speckle that crawls
			// as the water moves. The cut spans at least a quarter wherever a texel is a pixel or less.
			float width = max(0.08 * exp2(max(lod - 1.0, 0.0)), 0.25 * saturate(footprint / Texel));
			float lace = saturate((coverage * (1.0 + width) - level) / width);
			// A raft thins towards its edges, where it borders a burst hole: drawn translucent there and full only in its
			// core, so a fresh bore's near-total cover keeps the rafts' tone (and the relief Water.hlsl lights from it)
			// instead of drawing as one flat sheet.
			float thickness = lerp(0.55, 1.0, saturate((coverage - level) / 0.3));
			// The second layer's rafts (~15 cm) blur first: by four texels a raft the lace has gone to its coverage.
			drawn = lerp(lace * thickness, coverage * 0.85, smoothstep(2.0, 4.5, lod));
		}
		return drawn;
	}

	/// Dual-phase flow-advected ShoreFoamLace so river and rapids foam rides with the simulated current.
	float ShoreFoamLaceFlow(float coverage, float2 laceXY, float footprint, float2 flow)
	{
		static const float Period = 2.5;
		const float speed = length(flow);
		const float2 clampedFlow = speed > 300.0 ? flow * (300.0 / speed) : flow;
		const float phase0 = frac(Optics0.z / Period);
		const float phase1 = frac(phase0 + 0.5);
		const float blend = abs(2.0 * phase0 - 1.0);
		const float a = ShoreFoamLace(coverage, laceXY - clampedFlow * (phase0 * Period), footprint);
		const float b = ShoreFoamLace(coverage, laceXY - clampedFlow * (phase1 * Period) + float2(137.0, 73.0), footprint);
		return lerp(a, b, blend);
	}

	/// The surf simulation at a point (SampleSurf).
	struct SurfSheet
	{
		float surface;  // its surface (units above the still water): the bed where it is dry
		float depth;    // its depth (units)
		float foam;     // 0..1 the white water it carries
		float2 slope;   // the surface's gradient (units/unit)
		float share;    // 1 inside the grid, fading to 0 over its border; 0 outside
	};

	/**
	 * The surf simulation at absolute `absXY` (SwashOutCS).
	 * @param withSlope also work out the surface's gradient (four more reads)
	 * @param spacing vertex spacing (units; 0: exact): a mesh coarser than the grid reads the surface averaged over its
	 *                  spacing, so a bore's two-cell front does not step from vertex to vertex
	 */
	SurfSheet SampleSurf(float2 absXY, bool withSlope, float spacing)
	{
		SurfSheet o = (SurfSheet)0;
		float2 uv;
		[branch] if (ShoreGridUV(absXY, uv))
		{
			uint w, h;
			uint slices;
			ShoreFoamTexture.GetDimensions(w, h, slices);
			float2 texel = 1.0 / float2(w, h);
			float3 sheet;
			float2 reach = 0.35 * spacing * Foam2.z;
			[branch] if (reach.x <= 0.5 * texel.x)
			{
				// A cubic B-spline (four bilinear taps, as SampleShoreField0): bilinear reads stair-step a bore's front.
				float2 t = uv / texel - 0.5;
				float2 i = floor(t);
				float2 f = t - i;
				float2 f2 = f * f;
				float2 f3 = f2 * f;
				float2 w0 = (-f3 + 3.0 * f2 - 3.0 * f + 1.0) / 6.0;
				float2 w1 = (3.0 * f3 - 6.0 * f2 + 4.0) / 6.0;
				float2 w3 = f3 / 6.0;
				float2 g0 = w0 + w1;
				float2 g1 = 1.0 - g0;
				float2 uv0 = (i - 0.5 + w1 / g0) * texel;
				float2 uv1 = (i + 1.5 + w3 / max(g1, 1e-6)) * texel;
				sheet = g0.y * (g0.x * SurfSample(uv0).yzw + g1.x * SurfSample(float2(uv1.x, uv0.y)).yzw) +
				        g1.y * (g0.x * SurfSample(float2(uv0.x, uv1.y)).yzw + g1.x * SurfSample(uv1).yzw);
			}
			else
			{
				sheet = 0.25 * (SurfSample(uv + reach).yzw +
								   SurfSample(uv - reach).yzw +
								   SurfSample(uv + float2(reach.x, -reach.y)).yzw +
								   SurfSample(uv + float2(-reach.x, reach.y)).yzw);
			}
			o.surface = sheet.x;
			o.depth = sheet.y;
			o.foam = sheet.z;
			o.share = BorderFade(uv);
			[branch] if (withSlope)
			{
				float east = SurfSample(uv + float2(texel.x, 0.0)).y;
				float west = SurfSample(uv - float2(texel.x, 0.0)).y;
				float north = SurfSample(uv + float2(0.0, texel.y)).y;
				float south = SurfSample(uv - float2(0.0, texel.y)).y;
				o.slope = float2(east - west, north - south) * (0.5 * Foam2.z / texel);
			}
		}
		return o;
	}

	/**
	 * How far inshore of the hand-over a point is, 0..1, from the simulation's share of the drawn surface (grid border
	 * fade included): from halfway through the band the simulation alone says where the water is, and a drained cell is
	 * bare sand even below the still water; further out the sea holds (ComposeSurf, SeaFloorHold, AboveWaterline).
	 */
	float SurfInner(float drawnShare)
	{
		return smoothstep(0.5, 1.0, drawnShare);
	}

	/**
	 * Hands the train's surface to the surf simulation where the simulation is the water (SurfSharesAt): the heights
	 * pass to its surface and the train's forward lean fades out (the simulation is a height field), over the hand-over
	 * band. A breaker's lip stays (ShoreTrain::lip), drawn over whichever water is under it.
	 * @param pixel shading: the surface's gradient is read too, and where the simulation is dry the surface is far below
	 *              the ground (not water). For geometry the dry surface is the bed, so the mesh lies on it.
	 * @param spacing vertex spacing of the geometry (units; 0 for shading): SampleSurf
	 */
	void ComposeSurf(inout ShoreTrain train, float3 positionWS, WaveContext ctx, bool pixel, float spacing)
	{
		train.rawHeight = train.displacement.z;
		train.seaHold = 1.0;
		float2 absXY = positionWS.xy + FrameBuffer::CameraPosAdjust.xy;
		float2 uv;
		[branch] if (ctx.hasTerrain > 0.5 && ShoreGridUV(absXY, uv))
		{
			float drawn = SurfSharesAt(ctx, absXY).drawn;
			// A wave still crashing keeps its own surface: the simulation takes it once its bore has formed, so the crash
			// plays out instead of turning into swash where it stands.
			drawn *= 1.0 - 0.85 * saturate(train.impact - train.bore);
			[branch] if (drawn > 0.0)
			{
				SurfSheet sheet = SampleSurf(absXY + (1.0 - drawn) * train.displacement.xy, pixel, spacing);
				drawn *= sheet.share;
				// A cell the simulation drained below the still water in the hand-over band is still sea: the train's
				// surface is drawn. Inshore of it a drained cell is bare sand.
				float inner = SurfInner(drawn);
				train.seaHold = 1.0 - inner;
				// The sea holds only below a draw-down that follows the train's troughs, so between swashes the backwash
				// bares sand under the still water instead of stopping on one line.
				float drawDown = max(-train.rawHeight, 0.0);
				float belowSea = (1.0 - smoothstep(-0.05 * UnitsPerMetre - drawDown, -drawDown, ctx.elevation)) * (inner < 0.5 ? 1.0 : 0.0);
				drawn *= lerp(1.0, smoothstep(0.0, 2.0 * SwashMinDepth, sheet.depth), belowSea);
				float keep = 1.0 - drawn;
				// Dry: no water for pixels; the geometry keeps the train's height and DisplaceSurface lays it on the bed.
				float surface = pixel ? (sheet.depth > SwashMinDepth ? sheet.surface : (belowSea > 0.0 ? train.displacement.z : -1e6)) :
				                        lerp(train.displacement.z, sheet.surface, smoothstep(0.0, 2.0 * SwashMinDepth, sheet.depth));
				train.displacement = float3(train.displacement.xy * keep, lerp(train.displacement.z, surface, drawn));
				train.previousDisplacement = float3(train.previousDisplacement.xy * keep, lerp(train.previousDisplacement.z, surface, drawn));
				train.slope = lerp(train.slope, sheet.slope, drawn);
				train.compression *= keep;
				// The train's white water rides on into the simulation's water and gives way only where the simulation is
				// all of it, which by then carries the bore's foam itself.
				float whiteKeep = 1.0 - drawn * drawn;
				train.foam *= whiteKeep;
				train.bore *= whiteKeep;
				train.aeration *= whiteKeep;
				train.impact *= whiteKeep;
				train.clearFace *= keep;
				train.crest = lerp(train.crest, max(sheet.surface, 0.0), drawn);
				train.surf = drawn;
				train.sheetSurface = sheet.surface;
				train.sheetDepth = sheet.depth;
				train.sheetFoam = sheet.foam * drawn;
			}
		}
#if defined(FLUIDFIELD_WATERSURFACE_HLSLI)
		// SeaFloorHold sets a level (a trough floor); inside the simulation the level is the simulation's, on every water type.
		SimFade(positionWS, 1.0, train.seaHold);
#endif
	}
}

#endif  // __PBR_WATER_SHORE_SURF_HLSLI__
