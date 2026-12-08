#ifndef __PBR_WATER_OPTICS_HLSLI__
#define __PBR_WATER_OPTICS_HLSLI__

#include "Common/Color.hlsli"
#include "PBRWater/Noise.hlsli"
#include "PBRWater/PBRWater.hlsli"

// PBR Water - optical properties of the water body, used by the surface shading.
//
//   Clarity    : suspended sediment ("turbidity") in drifting patches, stirred up by the waves' orbital motion in the
//                shallows and surf, carried by storms and kicked up by waders. It adds extinction and tints the water
//                towards the sediment colour.
//   Extinction : absorption plus scattering. The water form's shallow colour and visibility give the total; particle
//                scattering is spectrally flat, so the water's colour comes from absorption.
//   Downwelling: sunlight reaching depth z is attenuated by K_d ~ a + b_b (Gordon 1989), not the full extinction:
//                particles scatter mostly forwards, so murky water still lets light down while blurring the view.
//   Scattering : Henyey-Greenstein phase function (forward peaked, like ocean particles; Petzold 1972).
//   Waves      : sunlight transmitted through thin wave crests, coloured by what survives the path through them.

namespace PBRWater
{
	static const float WaterIOR = 1.333;

	/// Pure water's absorption (1/m) averaged over each linear-sRGB channel's band under sunlight (CIE 1931 colour matching
	/// through the sRGB matrix, 5778 K): Pope and Fry 1997, Appl. Opt. 36, 8710-8723 (omlc.org/spectra/water/data/pope97.txt).
	/// One wavelength per channel over-absorbs red by a quarter: absorption climbs from 0.22 to 0.62 /m across its band.
	/// No water, however clear, takes less. Red is gone within a few metres, blue lasts tens.
	static const float3 PureWaterAbsorption = float3(0.213, 0.055, 0.0089);
	/// Pure water's own scattering (1/m; Morel 1974, ~ lambda^-4.32): tiny, half of it back towards the surface, and what
	/// makes the clearest water blue.
	static const float3 PureWaterScattering = float3(0.0010, 0.0019, 0.0045);

	/// Per-channel extinction (1/unit). The water form's shallow colour is read as the tint light picks up over the water
	/// form's visibility distance, where 5% of the light remains. The engine hands the shader that colour times the
	/// weather's water multiplier (Tune5.yzw), a per-weather, per-hour grade that is light, not water: taken back out, so
	/// the water's absorption, and the colour of everything seen through it and glowing in it (the subsurface
	/// scattering), stay its own at sunset and in a storm. Never below pure water's own absorption, so deep clear water
	/// stays blue-green whatever the form's colour. Only the multiplier's hue matters (the tint is normalised), and it is
	/// taken out at most 4:1 between channels: a near-black channel (night, storm grades) would otherwise swing the tint to
	/// another hue entirely and the water glow neon green or go brown.
	float3 Extinction(float3 shallowColor, float visibilityUnits)
	{
		float3 multiplier = Tune5.yzw;
		multiplier = max(multiplier / max(max(multiplier.r, max(multiplier.g, multiplier.b)), 1e-4), 0.25);
		float3 formColour = shallowColor / multiplier;
		float3 tint = saturate(formColour / max(max(formColour.r, max(formColour.g, formColour.b)), 1e-4));
		tint = max(tint, 0.02);
		return max((log(20.0) - log(tint)) / max(visibilityUnits, 1.0), (PureWaterAbsorption + PureWaterScattering) * MetresPerUnit);
	}

	/// Henyey-Greenstein phase function, normalised so that an isotropic medium gives 1.
	float PhaseHG(float cosTheta, float g)
	{
		float g2 = g * g;
		float denom = max(1.0 + g2 - 2.0 * g * cosTheta, 1e-4);
		return (1.0 - g2) / (denom * sqrt(denom));
	}

	/// Direction towards the sun as seen from under a flat surface. Snell's law bends it towards the
	/// vertical: under water the sun is never more than ~49 degrees from the zenith.
	float3 RefractedSunDirection(float3 toSun)
	{
		float3 travel = refract(-normalize(float3(toSun.xy, max(toSun.z, 0.02))), float3(0, 0, 1), 1.0 / WaterIOR);
		return -travel;
	}

	/// Turbidity split by where the sediment sits in the water column.
	struct Turbidity
	{
		float mixed;   // spread through the column: fine particles, plankton, river and storm runoff
		float bottom;  // concentrated near the bed: sand and silt stirred up by waves and wading
	};

	/**
	 * Sediment stirred up by the waves' orbital motion at the bed. Linear wave theory gives the near-bed
	 * orbital velocity u_b = a w / sinh(k h); fine sand and silt start moving at ~0.1 m/s, so the surf
	 * zone and wave-swept shallows turn murky in a swell while deep or calm water stays clear.
	 */
	float ResuspensionTurbidity(float depthUnits, float fetchRatio, float damping, float shoreBreak)
	{
		if (Clarity1.w <= 0.0)
			return 0.0;
		float h = max(depthUnits * MetresPerUnit, 0.05);
		float omega = max(Shore4.x, 0.3);
		float amplitude = 0.5 * Optics0.w * MetresPerUnit * fetchRatio * damping;
		// Eckart's explicit approximation of the dispersion relation w^2 = g k tanh(k h).
		float k0h = omega * omega * h / GravityMetres;
		float kh = min(k0h / sqrt(max(SafeTanh(k0h), 1e-6)), 20.0);
		float sinhKh = 0.5 * (exp(kh) - exp(-kh));
		float bedVelocity = amplitude * omega / max(sinhKh, 1e-3);
		return Clarity1.w * saturate(saturate((bedVelocity - 0.08) / 0.5) + 0.5 * shoreBreak);
	}

	/// Sediment spread through the whole column, with the sediment patches `patches` there (TurbidityPatches).
	float MixedTurbidity(float patches)
	{
		return Clarity0.y * lerp(1.0 - Clarity0.z, 1.0 + 2.0 * Clarity0.z, patches) + Clarity2.y;
	}

	/**
	 * @param positionWS camera-relative position of the water column
	 * @param patches    sediment patches there (TurbidityPatches, interpolated from the vertices)
	 * @param depthUnits water depth there (units), used for wave resuspension
	 */
	Turbidity GetTurbidity(float3 positionWS, float patches, float depthUnits, float fetchRatio, float damping, float shoreBreak)
	{
		Turbidity t;
		t.mixed = 0.0;
		t.bottom = 0.0;
		// Enable Water Clarity off: the water is as clear as its form colours make it.
		[branch] if (ClarityEnabled())
		{
			t.mixed = MixedTurbidity(patches);
			t.bottom = max(ResuspensionTurbidity(depthUnits, fetchRatio, damping, shoreBreak), Clarity1.w * RippleStirredSediment(positionWS) * fetchRatio * damping) + Clarity2.z * RippleSilt(positionWS);
		}
		return t;
	}

	/// Mean bottom-layer concentration over a column `depth` deep.
	float BottomLayerColumnMean(float depth)
	{
		float H = max(Clarity2.w, 1.0);
		float d = max(depth, 1e-3);
		return H / d * (1.0 - exp(-d / H));
	}

	/// Turbidity averaged over a column `depth` deep: the mixed part plus the bottom layer's mean.
	float ColumnTurbidity(Turbidity t, float depth)
	{
		return t.mixed + t.bottom * BottomLayerColumnMean(depth);
	}

	struct WaterOptics
	{
		float3 extinction;   // c = a + b (1/unit)
		float3 scattering;   // b (1/unit)
		float3 downwelling;  // K_d for light travelling straight down (1/unit); divide by the direction cosine
	};

	/// Single-scattering albedo of the sediment: mostly scattering, absorbing a little more blue,
	/// which is what makes muddy light yellow-brown.
	float3 SedimentAlbedo()
	{
		float3 c = max(Clarity1.xyz, 1e-3);
		return 0.6 + 0.35 * c / max(c.r, max(c.g, c.b));
	}

	/// Share of a Henyey-Greenstein scatterer's light sent backwards (its integral over the back hemisphere).
	float HGBackscatterFraction(float g)
	{
		g = abs(g) < 1e-3 ? 1e-3 : g;
		return (1.0 - g) / (2.0 * g) * ((1.0 + g) * rsqrt(1.0 + g * g) - 1.0);
	}

	WaterOptics GetWaterOptics(float3 baseExtinction, float turbidity)
	{
		WaterOptics o;
		float sediment = max(turbidity, 0.0) * Clarity0.x;
		float3 sedimentAlbedo = SedimentAlbedo();
		o.extinction = baseExtinction + sediment;
		// Absorption and scattering apart: pure water's own of each, and what the form adds beyond them split between
		// particles, which scatter alike at every wavelength (half of what the clearest-coloured channel adds), and
		// dissolved matter, which only absorbs (the rest); the sediment scatters with its albedo.
		float3 pure = (PureWaterAbsorption + PureWaterScattering) * MetresPerUnit;
		float3 excess = max(baseExtinction - pure, 0.0);
		float particles = 0.5 * min(excess.r, min(excess.g, excess.b));
		o.scattering = PureWaterScattering * MetresPerUnit + particles + sediment * sedimentAlbedo;
		// K_d ~ a + b_b (Gordon 1989), b_b from the particles' phase function.
		o.downwelling = max(o.extinction - (1.0 - HGBackscatterFraction(Optics0.x)) * o.scattering, 0.0) * Optics0.y;
		return o;
	}

	/// Fraction of the light at the surface that reaches `depth` (direct sun at `sunCosine`, plus sky light).
	float3 DownwellingTransmittance(WaterOptics o, float depth, float sunCosine, float sunShare)
	{
		float3 sun = exp(-o.downwelling * depth / max(sunCosine, 0.3));
		float3 sky = exp(-o.downwelling * depth / 0.75);
		return lerp(sky, sun, sunShare);
	}

	/// Exact unpolarised Fresnel reflectance for a dielectric. `eta` = n_incident / n_transmitted. Returns 1 under total
	/// internal reflection, which is what makes Snell's window from below (Schlick has none).
	float FresnelDielectric(float cosI, float eta)
	{
		cosI = saturate(cosI);
		float sinT2 = eta * eta * (1.0 - cosI * cosI);
		if (sinT2 >= 1.0)
			return 1.0;
		float cosT = sqrt(1.0 - sinT2);
		float rs = (eta * cosI - cosT) / (eta * cosI + cosT);
		float rp = (cosI - eta * cosT) / (cosI + eta * cosT);
		return 0.5 * (rs * rs + rp * rp);
	}

	/// Fresnel for light entering water from air (exact: Schlick passes 8 % too little at 80 degrees, 19 % at 88); the HP
	/// Water BSDF's entry and exit transmission is one minus this.
	float FresnelAirWater(float cosTheta)
	{
		return FresnelDielectric(cosTheta, 1.0 / WaterIOR);
	}

	/// Phase function of the water's scatterers: 5% Rayleigh, 95% Henyey-Greenstein (g = Optics0.x), isotropic = 1.
	float ScatterPhase(float cosTheta, float g)
	{
		return 0.05 * 0.75 * (1.0 + cosTheta * cosTheta) + 0.95 * PhaseHG(cosTheta, g);
	}

	/**
	 * HP Water BSDF, macro volume term (diffR): light scattered towards the viewer along a ray through the water, the
	 * sum over exponentially spaced segments of L (1 - T) albedo P T_accum (Beer-Lambert per segment, albedo =
	 * scattering / extinction). Sunlight carries the phase function and is attenuated by K_d with depth; skylight is
	 * taken as coming straight down. High albedo (sediment) tends to isotropic: the multiple-scattering stand-in of the model.
	 * @param rayDir direction the view ray travels through the water (unit)
	 * @param path length of the ray in the water (units); only the first 12 / min(extinction) of it contributes
	 * @param startDepth depth of the ray's start below the surface (units)
	 * @param sunTravel direction the sunlight travels through the water (unit, from RefractedSunDirection)
	 * @param sun sunlight reaching the water's surface, shadow and entry terms (G_entry T_entry) included
	 * @param sky skylight reaching the water's surface
	 */
	float3 VolumeScatter(WaterOptics o, float3 rayDir, float path, float startDepth, float3 sunTravel, float3 sun, float3 sky)
	{
		static const int Samples = 6;
		static const float ExpFactor = 8.0;
		static const float MaxColumnPhase = 4.0;
		float3 extinction = max(o.extinction, 1e-8);
		float3 albedo = saturate(o.scattering / extinction);
		float dMax = min(path, 12.0 / min(extinction.x, min(extinction.y, extinction.z)));
		float phase = ScatterPhase(dot(sunTravel, -rayDir), Optics0.x);
		float isotropic = smoothstep(0.7, 1.0, Color::RGBToLuminance(albedo));
		phase = lerp(phase, 1.0, isotropic);
		// The forward lobe peaks at ~45x; over a whole column that blows out when the view crosses the sun's direction.
		phase = min(phase, MaxColumnPhase);
		// Skylight travels down on average; a uniform sky's irradiance is pi times its radiance, so pi / (4 pi) of it.
		float skyPhase = 0.25 * min(lerp(ScatterPhase(rayDir.z, Optics0.x), 1.0, isotropic), MaxColumnPhase);
		float sunCosine = max(-sunTravel.z, 0.3);
		float k = log(ExpFactor);
		float normaliser = 1.0 / (ExpFactor - 1.0);

		float3 accumulated = 0.0;
		float3 transmittance = 1.0;
		float d0 = 0.0;
		[unroll] for (int i = 0; i < Samples; i++)
		{
			float d1 = dMax * (exp(k * (i + 1.0) / Samples) - 1.0) * normaliser;
			float depth = max(startDepth - 0.5 * (d0 + d1) * rayDir.z, 0.0);
			float3 segment = exp(-extinction * (d1 - d0));
			float3 incident = sun * (phase * 0.25 * Color::BRDFScale) * exp(-o.downwelling * depth / sunCosine) + sky * skyPhase * exp(-o.downwelling * depth / 0.75);
			accumulated += incident * (1.0 - segment) * albedo * transmittance;
			transmittance *= segment;
			d0 = d1;
		}
		return accumulated;
	}

	/**
	 * HP Water BSDF, transmission term (diffT) for the thin water of wave crests: sunlight scattered once inside the
	 * layer (thin-layer SSS, strongest where the surface turns away from the sun, G_sss = 1 - N.L) and sunlight
	 * passing through a surface that faces away from it towards a viewer looking at the sun (backlit, G_backlit =
	 * -N.L, a narrow forward lobe). Both are coloured by what survives the path through the water.
	 * @param thickness wave thickness scale (units)
	 * @param sunPath water the sunlight crosses to reach the point (units; SunPathThroughWaves), < 0: estimated from
	 *                  half the thickness
	 * @param sun sunlight irradiance at the surface, shadow included
	 */
	float3 WaveTransmission(float3 N, float3 toEye, float3 toLight, WaterOptics o, float thickness, float sunPath, float3 sun)
	{
		static const float SssScatterBoost = 2.0;
		static const float BacklitG = 0.9;
		static const float BacklitPhaseMax = 20.0;
		float NdotL = dot(N, toLight);
		float3 extinction = max(o.extinction, 1e-8);
		float3 albedo = saturate(o.scattering / extinction);
		sunPath = sunPath < 0.0 ? 0.5 * thickness : sunPath;
		float3 sunLight = sun * exp(-extinction * sunPath);

		float3 thinLayer = sunLight * albedo * (1.0 - exp(-extinction * thickness)) * (ScatterPhase(dot(-toLight, toEye), Optics0.x) * 0.25 * Color::BRDFScale) *
		                   ((1.0 - saturate(NdotL)) * SssScatterBoost);
		float3 backlit = sunLight * exp(-extinction * thickness) * (saturate(-NdotL) * min(PhaseHG(dot(toEye, -toLight), BacklitG), BacklitPhaseMax));
		return thinLayer + backlit;
	}
}

#endif  // __PBR_WATER_OPTICS_HLSLI__
