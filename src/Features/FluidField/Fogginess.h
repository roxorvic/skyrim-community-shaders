#pragma once

// 5j: how foggy it is outdoors (FogShare.hlsli's Fogginess, 0 none to 1), from the hour, the weather, the season and the
// wind. Free of plugin headers so tests/FluidField checks it. The weather's thresholds are from the load order's weathers
// (tools/fog-issues/steps-5j/thresholds.txt: medians and quartiles of their groups by flag).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace FluidFieldSim::Fogginess
{
	inline float Smooth(float a_from, float a_to, float a_x)
	{
		const float t = std::clamp((a_x - a_from) / (a_to - a_from), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	/** @brief Fog distance (Sky::fogFar) of a fog weather and of a clear one; fog max (the record's day max) of rain and of fog;
	 * wind (0 to 1) of a calm fog weather and of a storm. */
	constexpr float FAR_FOGGY = 17500.0f, FAR_CLEAR = 80000.0f;
	constexpr float MAX_CLEAR = 0.875f, MAX_FOGGY = 0.95f;
	constexpr float WIND_CALM = 0.17f, WIND_STRONG = 0.27f;
	/** @brief How much of its fog hard rain (Wetness Effects' 0 to 1) takes; EHF's density ratio's weight (1: as it says). */
	// 5l9 (Victor, 2026-11-28: less): halved; with the dents (5l3) hard rain then leaves ~0.4 of the dry layer, not ~0.27
	constexpr float RAIN_THIN = 0.25f, EHF_WEIGHT = 0.5f;
	/** @brief The hour: the fog through the night; 5n6: hours after the night's end it is thickest (6:00 in vanilla's
	 * climate; after the sunrise colours' peak it was 8:00), hours it rises over before that, hours after its peak it is
	 * gone; a fog weather's thinning at midday. */
	constexpr float NIGHT = 0.5f, DAWN_AFTER = 1.0f, RISE = 3.0f, CLEAR_AFTER = 3.5f, FOG_NOON = 0.2f;
	/** @brief 5l13: in full sun the fog dries this many times as fast as it forms (FogInputsCS SunDry: it settles at
	 * 1 / (1 + SUN_DRY) of the shade's; 5n7: 1 -> 2); 5n7: the sun dries from SUN_FROM to SUN_FULL hours after the night's end
	 * (7:00 to 9:00 in vanilla's climate; from the sunrise colours' peak to the day's start it was 7:30 to 10:00). */
	constexpr float SUN_DRY = 2.0f, SUN_FROM = 2.0f, SUN_FULL = 4.0f;
	/** @brief The season's at mid-winter (mid Morning Star), mid-spring, mid-summer and mid-autumn, linear between. */
	constexpr std::array<float, 4> SEASON = { 1.0f, 0.75f, 0.55f, 0.9f };
	/** @brief The most wind thins it, and the wind (0 to 1) from which it thins to where it thins most. */
	constexpr float WIND_THIN = 0.6f, THIN_FROM = 0.15f, THIN_FULL = 0.5f;
	/** @brief 5j: snow-covered ground's receptivity (LandMap.hlsli LandReceptivity) at its most, and its share of that in
	 * winter, spring, summer and autumn (Victor: heavier on snow in winter); a step a season, so the beds are rebuilt only
	 * when the season changes (FogSolver's bedAll). */
	constexpr float SNOW_SHARE = 0.8f;
	constexpr std::array<float, 4> SNOW_SEASON = { 1.0f, 0.55f, 0.35f, 0.7f };

	/** @brief A weather record's fog by its kind and fog max: a_flags TESWeather::WeatherDataFlag (1 pleasant, 2 cloudy, 4
	 * rainy, 8 snow); pleasant or none 0, cloudy 1, rain 0.5, snow 0.6. Blended across a change by the caller. */
	inline float WeatherKind(std::uint32_t a_flags, float a_dayMax)
	{
		const float kind = (a_flags & 1) ? 0.0f : (a_flags & 4) ? 0.5f :
		                                      (a_flags & 8)     ? 0.6f :
		                                      (a_flags & 2)     ? 1.0f :
		                                                          0.0f;
		return kind * Smooth(MAX_CLEAR, MAX_FOGGY, a_dayMax);
	}

	/** @brief The weather's fog, 0 to 1: its kind times calm and near fog (the live sky's), less in hard rain, times EHF's
	 * density over its own where a scene sets it (a_ehfRatio 1 where none does). */
	inline float Weather(float a_kind, float a_wind, float a_fogFar, float a_rain, float a_ehfRatio)
	{
		const float score = a_kind * (1.0f - Smooth(WIND_CALM, WIND_STRONG, a_wind)) * (0.5f + 0.5f * (1.0f - Smooth(FAR_FOGGY, FAR_CLEAR, a_fogFar))) * (1.0f - RAIN_THIN * a_rain);
		return std::clamp(score * std::lerp(1.0f, std::clamp(a_ehfRatio, 0.25f, 4.0f), EHF_WEIGHT), 0.0f, 1.0f);
	}

	/** @brief The hour's fog: NIGHT through the night, rising over RISE hours to 1 at DAWN_AFTER past a_nightEnd (the climate's
	 * night end, Util::Climate::DayHours), gone from CLEAR_AFTER hours after that until a_dayEnd (the sunset's start), back
	 * to NIGHT by a_nightStart. Hours 0 to 24. */
	inline float Hour(float a_hour, float a_nightEnd, float a_dayEnd, float a_nightStart)
	{
		const float dawn = a_nightEnd + DAWN_AFTER, rise = dawn - RISE, clear = dawn + CLEAR_AFTER;
		if (a_hour >= rise && a_hour < dawn)
			return std::lerp(NIGHT, 1.0f, Smooth(rise, dawn, a_hour));
		if (a_hour >= dawn && a_hour < clear)
			return 1.0f - Smooth(dawn, clear, a_hour);
		if (a_hour >= clear && a_hour < a_dayEnd)
			return 0.0f;
		if (a_hour >= a_dayEnd && a_hour < a_nightStart)
			return NIGHT * Smooth(a_dayEnd, a_nightStart, a_hour);
		return NIGHT;
	}

	/** @brief The season's: a_month 0 (the start of Morning Star) to 12, from mid-season anchors. */
	inline float Season(float a_month)
	{
		const float q = std::fmod(a_month - 0.5f + 12.0f, 12.0f) / 3.0f;
		const auto i = static_cast<std::size_t>(q) % 4;
		return std::lerp(SEASON[i], SEASON[(i + 1) % 4], q - std::floor(q));
	}

	/** @brief Snow's receptivity in a_month's season (0 Morning Star .. 11 Evening Star; winter Evening Star to Sun's Dawn). */
	inline float SnowShare(std::uint32_t a_month) { return SNOW_SHARE * SNOW_SEASON[((a_month + 1) % 12) / 3]; }

	/** @brief 5l13: the sun's drying by the hour, 0 to 1: rising after the night's end (SUN_FROM to SUN_FULL), gone over the
	 * sunset (a_dayEnd to a_sunsetPeak); the caller times it by the weather's sun. */
	inline float SunDay(float a_hour, float a_nightEnd, float a_dayEnd, float a_sunsetPeak)
	{
		return Smooth(a_nightEnd + SUN_FROM, a_nightEnd + SUN_FULL, a_hour) * (1.0f - Smooth(a_dayEnd, a_sunsetPeak, a_hour));
	}

	/** @brief How much the wind (0 to 1) thins it. */
	inline float WindThin(float a_wind) { return WIND_THIN * Smooth(THIN_FROM, THIN_FULL, a_wind); }

	/** @brief The fogginess: the hour's, or in a fog weather 1 thinned only a little at midday; times the season's and the
	 * wind's. Exactly 0 at a clear midday. */
	inline float Combine(float a_hour, float a_weather, float a_season, float a_windThin)
	{
		const float midday = 1.0f - std::min(a_hour / NIGHT, 1.0f);
		return std::clamp(std::lerp(a_hour, 1.0f - FOG_NOON * midday, a_weather) * a_season * (1.0f - a_windThin), 0.0f, 1.0f);
	}
}
