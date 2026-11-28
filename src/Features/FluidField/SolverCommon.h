#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so tests/FluidField can run the solver on a WARP device.

#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace FluidFieldSim
{
	/**
	 * @brief D193: something moving through the fog, matching `Mover` in FogCommon.hlsli: a segment (a point when both ends
	 * match) with a Gaussian falloff.
	 * World units throughout.
	 */
	struct Mover
	{
		float from[2];      ///< Segment start, world xy
		float to[2];        ///< Segment end, world xy
		float radius;       ///< Gaussian falloff radius
		float shove;        ///< World units per second it shoves the fog aside at its edge
		float velocity[2];  ///< Push, world units per second
		float cut;          ///< Share of the fog it clears outright where it passes (0 to 1)
		float bottom, top;  ///< The heights it spans, world units
		float pad;          ///< 4z6: its shedding, -1 to 1 (Shed): the side whose shove weakens (FogSplatCS)
	};
	static_assert(sizeof(Mover) == 48);

	/**
	 * @brief 4z6: a wake's shedding, -1 to 1: lobes that alternate sides, each of a random strength (0.5 to 1) and length
	 * (its ends wander by up to 0.4 of a lobe), blended smoothly. Stateless.
	 * @param a_lobes How far along, in lobes (two a shedding cycle).
	 * @param a_seed Per source, so no two shed alike.
	 */
	inline float Shed(float a_lobes, uint32_t a_seed)
	{
		constexpr float JITTER = 0.8f;
		const auto hash = [&](int32_t a_k) {
			uint32_t h = (static_cast<uint32_t>(a_k) ^ (a_seed * 0x9E3779B9u)) * 2654435761u;
			h ^= h >> 15;
			h *= 2246822519u;
			h ^= h >> 13;
			return static_cast<float>(h & 0xFFFF) / 65535.0f;
		};
		const auto start = [&](int32_t a_k) { return static_cast<float>(a_k) + JITTER * (hash(2 * a_k + 1) - 0.5f); };
		const auto lobe = [&](int32_t a_k) { return ((a_k & 1) ? -1.0f : 1.0f) * (0.5f + 0.5f * hash(2 * a_k)); };
		int32_t k = static_cast<int32_t>(std::floor(a_lobes));
		if (a_lobes < start(k))
			k--;
		else if (a_lobes >= start(k + 1))
			k++;
		const float u = std::clamp((a_lobes - start(k)) / (start(k + 1) - start(k)), 0.0f, 1.0f);
		return lobe(k) + (lobe(k + 1) - lobe(k)) * u * u * (3.0f - 2.0f * u);
	}

	/**
	 * @brief 5k2: a spell's response by its element (AirSources): the share of the fog it clears a step (a mover's cut) and how
	 * hard it shoves the fog aside (its sideways spread), fire, shock, frost. Fire clears 1.5x the old cut's (0.3, shove 200),
	 * shock 0.75x at half fire's spread, frost 0.5x with none (holes only), as fog destroyed by a still stream in 2 s
	 * (SolverTest 20; tools/fog-issues/steps-5k/cutsweep.txt). Blasts against the old blast (0.6, 900) alike, except fire: a cut
	 * of 1 clears 1.31x at most (blastsweep.txt).
	 */
	struct SpellResponse
	{
		float cut, shove;
	};
	inline constexpr SpellResponse SPELL_RESPONSE[3] = { { 0.9f, 200.0f }, { 0.1f, 100.0f }, { 0.02f, 0.0f } };
	inline constexpr SpellResponse BLAST_RESPONSE[3] = { { 1.0f, 900.0f }, { 0.33f, 450.0f }, { 0.12f, 0.0f } };
	/** @brief 5n1: a concentration stream's (Flames, Sparks, Frostbite) by its element: every one shoves as fire does (frost
	 * too: it parts the fog more than it clears it); shock clears 0.74x fire's fog in 2 s, frost 0.05x (SolverTest 22). */
	inline constexpr SpellResponse STREAM_RESPONSE[3] = { { 0.9f, 200.0f }, { 0.4f, 200.0f }, { 0.02f, 200.0f } };
	/** @brief 5n2: a bolt's beam (fire and forget: Lightning Bolt) lives a few frames; AirSources holds it this long, fading,
	 * so it clears as much at any frame rate (SolverTest 22: twice a frame's; longer adds little, steps-5n-plan). */
	inline constexpr float BOLT_SECONDS = 0.3f;

	/** @brief 5n3: an explosion's shockwave: a ring of pushers growing from a quarter of its radius to 1.5 radii over
	 * ShockSeconds, pushing outward, fading; no cut or shove (it moves the fog, destroys none). Chords up to SHOCK_CHORD long
	 * (12 to 32), within FogSplatCS's footprint; none for a blast narrower than the ring (Chain Lightning's 10 u). */
	inline constexpr float SHOCK_PUSH = 900.0f, SHOCK_WIDTH = 48.0f, SHOCK_CHORD = 300.0f;
	inline float ShockSeconds(float a_radius) { return std::clamp(0.6f * std::sqrt(a_radius / 320.0f), 0.4f, 1.2f); }
	inline void ShockRing(float a_x, float a_y, float a_bottom, float a_top, float a_radius, float a_age, float a_strength, std::vector<Mover>& a_out)
	{
		const float seconds = ShockSeconds(a_radius);
		if (a_radius < SHOCK_WIDTH || a_age >= seconds)
			return;
		const float s = a_age / seconds, ring = a_radius * (0.25f + 1.25f * (1.0f - (1.0f - s) * (1.0f - s))), push = SHOCK_PUSH * (1.0f - s) * a_strength;
		const int count = std::clamp(static_cast<int>(std::ceil(6.2831853f * 1.5f * a_radius / SHOCK_CHORD)), 12, 32);
		for (int k = 0; k < count; k++) {
			const float a0 = 6.2831853f * k / count, a1 = 6.2831853f * (k + 1) / count, am = 0.5f * (a0 + a1);
			a_out.push_back({ .from = { a_x + ring * std::cos(a0), a_y + ring * std::sin(a0) }, .to = { a_x + ring * std::cos(a1), a_y + ring * std::sin(a1) }, .radius = SHOCK_WIDTH, .shove = 0.0f, .velocity = { push * std::cos(am), push * std::sin(am) }, .cut = 0.0f, .bottom = a_bottom, .top = a_top, .pad = 0.0f });
		}
	}

	/** @brief A fire the fog clears round (its heat dries the air): where, and how far round. */
	struct HeatSource
	{
		float x, y, z, radius;
	};

	/** @brief The solver's grid placement and step. */
	struct StepParams
	{
		std::int32_t gridMin[2]{};  ///< World cell of logical texel (0, 0)
		float cellSize = 16.0f;     ///< World units per texel
		float deltaTime = 0.0f;     ///< Seconds to simulate
	};

	/** @brief Names a D3D11 object for RenderDoc. */
	using NameFn = std::function<void(ID3D11DeviceChild*, const char*)>;
	/** @brief Compiles a compute shader from a file under the FluidField shader folder; returns an owned reference or null. */
	using CompileFn = std::function<ID3D11ComputeShader*(const wchar_t* fileName)>;
}
