#ifndef __PBR_WATER_SHADING_HLSLI__
#define __PBR_WATER_SHADING_HLSLI__

#include "Common/BRDF.hlsli"
#include "PBRWater/Foam.hlsli"
#include "PBRWater/Optics.hlsli"

// PBR Water - pixel shading helpers.
//
//   Surface   : FFT wave normals, trilinear / anisotropically filtered over the pixel footprint; the
//               slope variance the filter averages away is recovered from mip-filtered second moments
//               (LEAN mapping, Olano & Baker 2010; Bruneton et al. 2010) and folded into the GGX
//               roughness, so distant water keeps its glitter energy instead of aliasing.
//   Interface : exact dielectric Fresnel (air/water IOR 1.333), including total internal
//               reflection when seen from below (Snell's window).
//   Volume    : Beer-Lambert transmittance along the refracted path, with extinction from the water
//               form's shallow colour and visibility plus spatially varying sediment, light reaching
//               the bottom attenuated by K_d, and in-scattering towards the body colour (Optics.hlsli).
//   Scatter   : sunlight transmitted through thin wave crests (Optics.hlsli).
//   Sun       : the waves shade themselves from the sun: each point marches towards it through a heightfield of the
//               displaced surface around the eye (PBRWater::UpdateSunMap). The water it crosses hides the sun's glint
//               and attenuates the light reaching the foam and the water below; the crest glow reads its thickness.
//   Wind      : micro-roughness from the local wind (Cox & Munk 1954): the lee of the upwind shore lies
//               glassy and rain roughens the surface.
//   Foam      : the open sea's and the shore's Jacobian coverages (PBRWater.hlsli), drawn plainly (PBRWater/Foam.hlsli).
// ============================================================================

namespace PBRWater
{
	Texture2D<float> WaveHeightfield : register(t27);  // the highest water surface around the eye, as depth against SunMap1 (PBRWater::UpdateSunMap): z = SunMap1.x + (0.5 - depth) 2 SunMap1.y, 1 where there is none

	/// The sunlight's way to a point of the surface through the waves around it.
	struct SunThroughWaves
	{
		float path;     // water it crosses (units)
		float visible;  // 0..1 how much of the sun is seen past the crests: its glint
		bool valid;     // the point is on the heightfield
	};

	/**
	 * Marches from a point of the water surface towards the sun through the heightfield of the displaced surface, adding up
	 * the stretches below the water: a crest between the point and the sun, the point's own wave on its far side from the
	 * sun, the lip curling over a breaker's face. Air between two waves counts for nothing. Jittered per pixel and frame:
	 * the temporal filter integrates the steps into a smooth path, so thin lips are not missed between them.
	 * @param positionWS camera-relative position of the surface
	 * @param toSun      direction towards the sun
	 * @param stillLevel camera-relative still water level here (SurfaceDisplacement::shore.w)
	 * @param jitter     0..1 per pixel and frame
	 */
	SunThroughWaves SunPathThroughWaves(float3 positionWS, float3 toSun, float stillLevel, float jitter)
	{
		SunThroughWaves o;
		o.path = 0.0;
		o.visible = 1.0;
		o.valid = false;
		if (SunMap0.w < 0.5 || toSun.z < 0.02)
			return o;
		float3 absPos = positionWS + FrameBuffer::CameraPosAdjust.xyz;
		// Fades out towards the heightfield's edge, past which the crests are missing.
		float2 edge = abs(absPos.xy - SunMap0.xy) * (2.0 * SunMap0.z);
		float fade = saturate((1.0 - max(edge.x, edge.y)) / 0.2);
		// Only a low sun puts long stretches of water in its way (high sun: the crests' own shadows are a few pixels), and
		// past 50 m they are sub-pixel: the march is skipped there (sun above 35 degrees, fading in below it to 25).
		fade *= saturate((0.5736 - normalize(toSun).z) / (0.5736 - 0.4226)) * saturate(2.0 - length(positionWS) / (25.0 * UnitsPerMetre));
		[branch] if (fade <= 0.0) return o;
		o.valid = true;

		// Nothing stands higher than the still water plus the largest displacement: the march ends there.
		float3 dir = normalize(toSun);
		float rise = stillLevel + FrameBuffer::CameraPosAdjust.z + DisplacementLimit() - absPos.z;
		float reach = min(max(rise, 0.0) / dir.z, 20.0 * UnitsPerMetre);
		// Nor does anything off the heightfield count: the march also ends where it leaves it (the point is on it, fade > 0),
		// so every step reads it. (abs(uvDir) = 0 gives an exit at infinity.)
		float2 uv0 = (absPos.xy - SunMap0.xy) * SunMap0.z * float2(1.0, -1.0) + 0.5;
		float2 uvDir = dir.xy * SunMap0.z * float2(1.0, -1.0);
		float2 toEdge = (uvDir > 0.0 ? 1.0 - uv0 : uv0) / abs(uvDir);
		reach = min(reach, min(toEdge.x, toEdge.y));
		// Six steps: the jitter moves them every frame and the temporal filter adds them up.
		static const uint Steps = 6;
		float stepLength = reach / Steps;
		// The heightfield's grid filters out waves shorter than its spacing, which the surface here still carries.
		static const float Bias = 0.04 * UnitsPerMetre;
		static const float Soft = 0.04 * UnitsPerMetre;
		// saturate((top - z - Bias) / Soft) along the ray, top decoded from the heightfield's depth: linear in the depth and t.
		float above = (SunMap1.x + SunMap1.y - absPos.z - Bias) / Soft;
		float perDepth = -2.0 * SunMap1.y / Soft;
		float perT = -dir.z / Soft;
		float path = 0.0;
		[loop] for (uint i = 0; i < Steps; i++)
		{
			float t = (i + jitter) * stepLength;
			float depth = WaveHeightfield.SampleLevel(LinearClampSampler, uv0 + uvDir * t, 0);
			path += depth < 0.9999 ? saturate(above + perDepth * depth + perT * t) : 0.0;
		}
		o.path = path * stepLength * fade;
		// Any water at all in the way refracts the sun's direct beam away: its glint is gone past a few centimetres.
		o.visible = saturate(1.0 - o.path / (0.1 * UnitsPerMetre));
		return o;
	}

	/// Perceptual roughness from the base roughness plus filtered-out slope variance.
	float CombinedRoughness(float baseRoughness, float slopeVariance)
	{
		float alpha = baseRoughness * baseRoughness;
		alpha = sqrt(alpha * alpha + 2.0 * slopeVariance);
		return saturate(sqrt(alpha));
	}

	/**
	 * Wind speed (m/s) just above the water. Close to the upwind shore (short fetch) the water lies in the lee, where the
	 * wind has not yet reached the surface.
	 */
	float LocalWindSpeed(float fetchMetres)
	{
		float shelter = sqrt(saturate(fetchMetres / 150.0));
		return Params0.y * lerp(0.25, 1.0, shelter);
	}

	/// Mean square slope of the ripples too small for the waves and normal maps: the capillary share of the
	/// Cox & Munk (1954) clean-surface fit, mss = 0.003 + 5.08e-3 U (up-wind 3.16e-3 U, cross-wind 0.003 + 1.92e-3 U).
	float WindMeanSquareSlope(float windSpeed)
	{
		return Surface0.x * 0.25 * (0.003 + 5.08e-3 * max(windSpeed, 0.0));
	}

	/// Rain drops ring and crown the surface.
	float RainMeanSquareSlope()
	{
		return 0.015 * saturate(Surface0.w);
	}

	/// Angular radius of the sun disc (rad).
	static const float SunAngularRadius = 0.00465;
	/// Physical radius given to point lights (units, ~a torch flame): Skyrim lights have no emitter size.
	float PointLightEmitterRadius() { return Tune5.x; }

	/// Angular radius (tangent) of a spherical emitter at `distance`; never more than 45 degrees.
	float EmitterAngularRadius(float radius, float distance)
	{
		return radius / max(distance, radius);
	}

	/**
	 * GGX specular lobe for a light of finite angular size, exact Fresnel included. `toEye`/`toLight` point away from the
	 * surface.
	 *
	 * A light of angular radius theta reflected in a mirror covers a cone of half vectors of radius theta / (2
	 * sqrt(N.V)), so its spread adds to the microfacet variance (Karis 2013, "Real Shading in Unreal Engine 4"). This
	 * bounds the lobe's peak by the source's own radiance, 1 / (pi theta^2), and keeps every denominator positive on
	 * calm water and at grazing angles, where a true point light overflows.
	 */
	float SpecularGGX(float3 N, float3 toEye, float3 toLight, float roughness, float sourceAngularRadius)
	{
		float NdotL = saturate(dot(N, toLight));
		float NdotV = saturate(abs(dot(N, toEye)) + 1e-4);
		float3 H = SafeNormalize(toEye + toLight, N);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(toEye, H));

		float alpha = roughness * roughness;
		float a2 = alpha * alpha + sourceAngularRadius * sourceAngularRadius / (4.0 * NdotV);
		float d = NdotH * NdotH * (a2 - 1.0) + 1.0;  // >= a2 > 0
		float D = a2 / (Math::PI * d * d);

		float Vis = BRDF::Vis_SmithJointApprox(roughness, NdotV, NdotL);
		return D * Vis * FresnelAirWater(VdotH) * NdotL;
	}

	// ------------------------------------------------------------------------
	// Per-pixel surface
	// ------------------------------------------------------------------------
	struct SurfaceShading
	{
		float3 normal;
		float roughness;
		float fftFoam;       // 0..1 the open sea's foam here (FftFoam): drawn with the rest of the foam (Water.hlsl)
		float swashSurface;  // the surf simulation's surface at this pixel (units above the still water; SurfSheet)
		float swashDepth;    // its depth (units; 0 where dry)
		float swashFoam;     // 0..1 the white water it carries
		float simShare;      // 0..1 share of the surf simulation in the surface here (ComposeSurf)
#if defined(PBRW_DEBUG)
		float3 waveInfo;   // the shore wave here, for the debug view
		float train;       // 0..1 share of the shore wave train (debug)
		float room;        // 0..1 room the shore field gives the train here (debug)
		float exposure;    // 0..1 exposure to the swell (debug)
		float levelError;  // the shore field's still water level minus this water's (units; < -1e8 outside the field) (debug)
#endif
		float3 waveNormal;   // the waves' own normal, without the ripples and detail maps (the foam's projection)
		float2 ripple;       // the interactive ripples' slope (ApplyDetail)
		float baseVariance;  // slope variance of the waves and the wind's ripples (ApplyDetail adds the detail maps')
		float detailScale;   // strength of the vanilla detail normal maps here (ApplyDetail)
		float fetchRatio;    // FetchHeightRatio of the fetch here
		float breakerFoam;   // 0..1 the breaking wave's white water (BreakerFoam): EvaluateSurface leaves its coverage, ApplyFoamLace draws the lace
		float2 laceXY;       // where the lace is read (WaveResult::laceXY)
		float2 foamFlow;     // simulated flow velocity for advecting foam lace (world units/s)
		float curl;          // 0..1 a breaker's curl shown here (WaveResult::curl): a thin sheet of water over the air in its tube
		float crest;         // units above the still water the shore wave's crest stands here (ShoreTrain::crest)
		float beach;         // 0..1 waves break on this shore (no surf or swash on rock faces and cliffs)
		float breakStage;    // 0..1 how far the shore waves here have got with breaking (stirs up the bottom)
		float depth;
		float height;     // water surface above the still water at this pixel (units): the waves or the surf simulation (far below the ground where that is dry)
		float elevation;  // bed above the still water at this pixel (units, -1e6 unknown)
		float fetchMetres;
		float turbidity;  // column sediment, filled in by the water column shading
		float windSpeed;  // local wind at the surface (m/s)
		float2 waveDir;   // the direction the waves travel in (wind, or towards the beach)
	};

	/// The debug view (Settings::DebugView) that compares the shore field's water level with this water's.
	static const uint DebugShoreLevel = 12;
	/// The debug view of one shore wave.
	static const uint DebugShoreWave = 13;
	/// The debug view of the waves' sun shadows (Water.hlsl).
	static const uint DebugWaveSun = 14;

	void SimSurface(float4 waveParam, float footprint, inout SurfaceShading o) PBRW_SIM_HOOK  // the sim: its slope, height and crest in its area

	    /**
	 * The waves at a pixel: everything of the surface the vanilla detail normal maps do not enter. The first half of
	 * ShadeSurface; the deferred surface runs it in SurfaceMaterialCS and keeps what ApplyDetail and the lighting read
	 * (Material.hlsli).
	 * @param waveParam  xyz undisplaced camera-relative position, w 1 on a river's mesh
	 * @param footprint  the pixel's footprint on the water (units): the longer of its screen derivatives of the position
	 */
		SurfaceShading EvaluateSurface(float4 waveParam, float footprint)
	{
		SurfaceShading o = (SurfaceShading)0;

		float2 absXY = waveParam.xy + FrameBuffer::CameraPosAdjust.xy;
		WaveContext ctx = BuildWaveContext(waveParam.xyz, 1.0, false, waveParam.w);
		WaveResult waves = (WaveResult)0;
		waves.normal = float3(0.0, 0.0, 1.0);
		[branch] if (WavesActive())
			waves = EvaluateWavesFiltered(waveParam.xyz, ctx, footprint);
		// Enable Foam off: no foam of any kind reaches Water.hlsl's foam pass.
		[branch] if (!FoamEnabled())
		{
			waves.fftFoam = 0.0;
			waves.breakerFoam = 0.0;
			waves.aeration = 0.0;
			waves.sheetFoam = 0.0;
		}
		o.ripple = 0.0;
		[branch] if (WavesActive())
			o.ripple = RippleSlope(waveParam.xyz, ctx.depth);
		float wind = LocalWindSpeed(ctx.fetchMetres);
		// The vanilla normal maps are the wind's ripples: calm water turns glassy, wind ripples it; river currents and
		// rain ripple it whatever the wind. On top of the FFT waves they keep most of their strength: they carry the
		// capillary texture and, on rivers, the flowmap normals.
		float windDetail = lerp(Tune4.z, Tune4.w, saturate(wind / 8.0));
		o.detailScale = max(windDetail, max(waveParam.w, Surface0.w));
		// A breaker's face drawn up to plunge is stretched glassy: the wind's ripples on it are pulled out along the face.
		o.detailScale *= 1.0 - 0.5 * waves.clearFace;

		// Specular anti-aliasing: the normal varies within the pixel, so the lobe widens by that variance, or a
		// mirror-like sun glint lands on single pixels at ~1e4x the sky radiance and blooms. - waves: the slope
		// variance their mip filtering removed (LEAN), from the cascades and the shore train; - detail maps: Toksvig
		// (2005) from the shortening of their mip-filtered normals (Water.hlsl). All of it from filtered textures, none
		// from screen derivatives, which 2x2 quads share (the ripples are magnified, never sub-pixel, so they need no
		// term).
		float windVariance = 0.5 * (WindMeanSquareSlope(wind) + RainMeanSquareSlope());
		o.baseVariance = waves.slopeVariance + windVariance;
		o.windSpeed = wind;
		// The foam's coverages, drawn together in Water.hlsl: the open sea's and the shore's (breakerFoam: the breakers' now
		// and what they and the bores have left on the water), both the Jacobian rule's (PBRWater::BiasedJacobian).
		o.fftFoam = waves.fftFoam;
		o.breakerFoam = waves.breakerFoam;
		o.laceXY = waves.laceXY;
		o.curl = saturate(waves.curl);
		// The surf simulation per pixel (ComposeSurf): its sheet's edge is not linear across a triangle.
		o.swashSurface = waves.sheetSurface;
		o.swashDepth = waves.sheetDepth;
		o.swashFoam = waves.sheetFoam;
		o.simShare = waves.surf;
		o.beach = ctx.beach;
#if defined(PBRW_DEBUG)
		o.train = ctx.train;
		o.room = ctx.shore.room;
		o.exposure = ctx.shore.exposure;
		o.waveInfo = 0.0;
		[branch] if ((uint)Draw0.z == DebugShoreWave && ctx.train > 0.0)
		{
			ShoreWave wave = ShoreWaveAt(absXY, CoastPoint(absXY, ctx.shore), ctx, Shore2.x);
			o.waveInfo = float3(wave.phase, wave.stage, wave.height / 4.0) * ctx.train;
		}
		o.levelError = 0.0;
		[branch] if ((uint)Draw0.z == DebugShoreLevel)
			o.levelError = ShoreLevel(absXY) - (waveParam.z + FrameBuffer::CameraPosAdjust.z);
#endif
		o.breakStage = waves.breakStage;
		o.depth = ctx.depth;
		o.height = waves.displacement.z;
		o.elevation = ctx.hasTerrain > 0.5 ? ctx.elevation : -1e6;
		o.fetchMetres = ctx.fetchMetres;
		o.fetchRatio = FetchHeightRatio(ctx.fetchMetres);
		o.turbidity = 0.0;
		o.waveNormal = waves.normal;
		o.crest = waves.crest;
		o.waveDir = SafeNormalize(float3(lerp(Params1.xy, ctx.shore.direction, ctx.train), 0.0), float3(Params1.xy, 0.0)).xy;
#if defined(FLUIDFIELD_WATERSURFACE_HLSLI)
		SimSurface(waveParam, footprint, o);
#endif
		return o;
	}

	/**
	 * Breaks EvaluateSurface's shore foam coverage into its lace (ShoreFoamLace).
	 * @param laceFootprint how far the lace's position (SurfaceShading::laceXY) moves to the next pixel (units)
	 */
	void ApplyFoamLace(inout SurfaceShading o, float laceFootprint)
	{
		if (dot(o.foamFlow, o.foamFlow) > 1.0)
			o.breakerFoam = ShoreFoamLaceFlow(o.breakerFoam, o.laceXY, laceFootprint, o.foamFlow);
		else
			o.breakerFoam = ShoreFoamLace(o.breakerFoam, o.laceXY, laceFootprint);
	}

	/**
	 * Combines the waves' normal, the interactive ripples and the vanilla detail normal into the surface's normal and
	 * roughness (from EvaluateSurface's waves, or the deferred surface's material).
	 * @param detailNormal vanilla normal-map normal (z up)
	 * @param detailVariance slope variance the mip filter averaged out of the vanilla normal maps (Toksvig), at their
	 *                       blended amplitude
	 */
	void ApplyDetail(inout SurfaceShading o, float3 detailNormal, float detailVariance)
	{
		float3 waveNormal = o.waveNormal;

		// Add surface slopes: waves + ripples + vanilla detail (partial-derivative blending).
		float2 slope = -waveNormal.xy / max(waveNormal.z, 0.05) + o.ripple;
		float2 detailSlope = detailNormal.xy / max(detailNormal.z, 0.05) * o.detailScale;
		slope += detailSlope;
		o.normal = normalize(float3(-slope, 1.0));
		// Slopes (a height field) cannot hold a surface turned vertical or past it: a breaker's face, a curl's lip.
		// There the ripples and the detail maps tilt the waves' own normal within its tangent plane instead. Both forms
		// give the waves' own normal exactly, so blending them by how steep the surface is leaves no seam.
		float steep = smoothstep(0.35, 0.1, waveNormal.z);
		[branch] if (steep > 0.0)
		{
			// The detail's slopes laid onto the face: what runs along the crest tilts the normal along the crest, what
			// runs along the way the face looks tilts it up or down the face.
			float2 facing = SafeNormalize(float3(waveNormal.xy, 0.0), float3(1.0, 0.0, 0.0)).xy;
			float3 alongCrest = float3(-facing.y, facing.x, 0.0);
			float3 upFace = SafeNormalize(cross(waveNormal, alongCrest), float3(0.0, 0.0, 1.0));
			float2 detail = o.ripple + detailSlope;
			float3 tilted = SafeNormalize(waveNormal - alongCrest * dot(detail, alongCrest.xy) - upFace * dot(detail, facing), waveNormal);
			o.normal = SafeNormalize(lerp(o.normal, tilted, steep), tilted);
		}

		float mapVariance = detailVariance * o.detailScale * o.detailScale;
		o.roughness = CombinedRoughness(Light0.x, o.baseVariance + mapVariance);
	}

	/**
	 * The surface at a pixel of the forward path: the waves, then the detail normal maps over them.
	 * @param waveParam  xyz undisplaced camera-relative position, w 1 on a river's mesh
	 * @param detailNormal vanilla normal-map normal (z up)
	 * @param detailVariance slope variance the mip filter averaged out of the vanilla normal maps (Toksvig), at their
	 *                       blended amplitude
	 */
	SurfaceShading ShadeSurface(float4 waveParam, float3 detailNormal, float detailVariance)
	{
		float footprint = max(length(ddx_fine(waveParam.xy)), length(ddy_fine(waveParam.xy)));
		SurfaceShading o = EvaluateSurface(waveParam, footprint);
		ApplyFoamLace(o, max(footprint, max(length(ddx_fine(o.laceXY)), length(ddy_fine(o.laceXY)))));
		ApplyDetail(o, detailNormal, detailVariance);
		return o;
	}

#if defined(PBRW_DEBUG)
	float3 DebugView(uint mode, SurfaceShading s, float foam, float waveHeight)
	{
		switch (mode) {
		case 1:
			return s.normal * 0.5 + 0.5;
		case 2:
			return foam.xxx;
		case 3:
			// Depth (red, 10 m), beach where waves break and run up (green), break stage of the shore waves (blue).
			return float3(saturate(s.depth / (10.0 * UnitsPerMetre)), s.beach, s.breakStage);
		case 4:
			// Cascade foam: the open sea's (red), the shore breakers' (green; BreakerFoam) and the shore waves' break stage (blue).
			return float3(s.fftFoam, s.breakerFoam, s.breakStage);
		case 5:
			return s.roughness.xxx;
		case 6:
			// Height against the still water, signed and in metres: red 0.5 at the still water, 0 at -4 m, 1 at +4 m. Green the
			// metres again as contour lines, blue how far the shore waves here have got with breaking.
			{
				float metres = waveHeight * MetresPerUnit;
				return float3(saturate(0.5 + metres / 8.0), frac(metres), s.breakStage);
			}
		case 7:
			{
				// Fetch on a log scale: blue 100 m (pond, river), green ~3 km (bay, harbour), red 100 km+ (open sea).
				float t = saturate((log10(max(s.fetchMetres, 10.0)) - 2.0) / 3.0);
				return lerp(lerp(float3(0.0, 0.2, 1.0), float3(0.0, 1.0, 0.2), saturate(t * 2.0)), float3(1.0, 0.1, 0.0), saturate(t * 2.0 - 1.0));
			}
		case 8:
			// Water clarity: blue clear, brown murky.
			return lerp(float3(0.05, 0.25, 0.6), float3(0.55, 0.35, 0.1), saturate(s.turbidity / 2.0)) * (0.4 + 0.6 * saturate(s.turbidity));
		case 9:
			// Local wind: black calm, white 15 m/s.
			return saturate(s.windSpeed / 15.0).xxx;
		case 10:
			// Shore field: share of the shore wave train (red), room for it (green), exposure to the swell (blue).
			return float3(s.train, s.room, s.exposure);
		case 11:
			// Direction the waves travel in (red east, green north).
			return float3(s.waveDir * 0.5 + 0.5, 0.0);
		case DebugShoreWave:
			// The shore wave here: where on it this point is (red, 0 ahead of the wave to 1 behind), how far through its life
			// (green, 0.5 reaching its limit) and its height (blue, 4 m).
			return s.waveInfo;
		case DebugShoreLevel:
			// The shore field's water level against this water's: green within 0.5 m, red where the field's is lower (it
			// sees this water as land), blue where higher; black outside the field.
			if (s.levelError < -1e8)
				return 0.0;
			return float3(saturate(-s.levelError / 140.0 - 0.25), 1.0 - saturate(abs(s.levelError) / 35.0), saturate(s.levelError / 140.0 - 0.25));
		default:
			return 0.0;
		}
	}

#endif

#if defined(PBRW_DEBUG)
	/// Anti-aliased triangle edges from the geometry shader barycentrics, about half a pixel wide: the projected grid's
	/// cells are a few pixels across, and wider lines filled them in.
	float WireframeMask(float3 barycentric)
	{
		float3 d = fwidth(barycentric);
		float3 a = smoothstep(0.0, d * 0.6, barycentric);
		return 0.8 * (1.0 - min(a.x, min(a.y, a.z)));
	}
#endif
}

#if defined(FLUIDFIELD_WATERSURFACE_HLSLI)
#	include "FluidField/PBRWaterSimShading.hlsli"
#endif

#endif  // __PBR_WATER_SHADING_HLSLI__
