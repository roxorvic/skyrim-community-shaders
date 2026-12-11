#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so a console driver can run SelfTest() with `cl /std:c++20`.

#include "WaterSurfaces.h"

#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace FluidFieldSim::FallChains
{
	/** @brief A landing whose brink is not loaded: its water enters here. */
	inline constexpr int SPRING = -1;
	/** @brief A brink that feeds no loaded landing: its water leaves here. */
	inline constexpr int OUTFLOW = -2;
	/** @brief How far a body's top may hang below the foot of the body it continues, world units (WaterfallSources' BRINK_MATCH). */
	inline constexpr float CHAIN_GAP = 128.0f;
	/** @brief A falls drops at least this far between its two water bodies (WaterfallSources' MIN_DROP). */
	inline constexpr float MIN_DROP = 64.0f;

	/** @brief One falls body mesh's two ends, and the falls ends it makes. */
	struct Body
	{
		float foot[3]{};  ///< Centre of its lowest band; z is its lowest point
		float footWidth = 0.0f;
		float top[3]{};  ///< Centre of its top band; z is its highest point
		float topWidth = 0.0f;
		int landing = -1;  ///< Index of the merged landing it makes, or -1
		int brink = -1;    ///< Index of the merged brink it makes, or -1
		float landingLevel = 0.0f;
		float brinkLevel = 0.0f;
		uint64_t landingKey = 0;  ///< Water body it lands in (WaterSurfaces::SampleHeight's plane key)
		uint64_t brinkKey = 0;    ///< Water body it drains
	};

	/** @brief Water can stand on this ground: it lies under the body's level + BODY_REACH (unknown ground counts, as in the water map). */
	inline bool Flowable(float a_ground, float a_level) { return !(a_ground >= a_level + WaterSurfaces::BODY_REACH); }

	/** @brief a_lower carries on a_upper's falls: its top hangs at a_upper's foot and it reaches further down. */
	inline bool Continues(const Body& a_upper, const Body& a_lower)
	{
		return a_lower.top[2] < a_upper.top[2] && a_lower.foot[2] < a_upper.foot[2] && a_lower.top[2] > a_upper.foot[2] - CHAIN_GAP &&
		       std::hypot(a_lower.top[0] - a_upper.foot[0], a_lower.top[1] - a_upper.foot[1]) <= 0.5f * (a_upper.footWidth + a_lower.topWidth) + CHAIN_GAP;
	}

	/**
	 * @brief Pairs each landing with the brink at the top of its chain of bodies, at any distance: up from the landing's
	 * bodies through the ones they continue, never past a body that lands itself (its falls ended in a pool, which has its
	 * own brink). The brink must drain another water body, higher than the one the landing lands in.
	 * @param a_landingBrink Per landing, the brink feeding it, or SPRING.
	 * @param a_brinkLanding Per brink, the first landing it feeds, or OUTFLOW.
	 */
	inline void Link(std::span<const Body> a_bodies, std::size_t a_landings, std::size_t a_brinks, std::vector<int>& a_landingBrink, std::vector<int>& a_brinkLanding)
	{
		a_landingBrink.assign(a_landings, SPRING);
		a_brinkLanding.assign(a_brinks, OUTFLOW);
		std::vector<std::size_t> open;
		std::vector<bool> seen;
		for (std::size_t start = 0; start < a_bodies.size(); start++) {
			const Body& from = a_bodies[start];
			if (from.landing < 0 || a_landingBrink[from.landing] != SPRING)
				continue;
			open.assign(1, start);
			seen.assign(a_bodies.size(), false);
			seen[start] = true;
			// Breadth first: the nearest brink up the chain
			for (std::size_t next = 0; next < open.size(); next++) {
				const Body& body = a_bodies[open[next]];
				if (body.brink >= 0 && body.brinkKey != from.landingKey && body.brinkLevel > from.landingLevel + MIN_DROP) {
					a_landingBrink[from.landing] = body.brink;
					if (a_brinkLanding[body.brink] == OUTFLOW)
						a_brinkLanding[body.brink] = from.landing;
					break;
				}
				for (std::size_t up = 0; up < a_bodies.size(); up++) {
					if (!seen[up] && a_bodies[up].landing < 0 && Continues(a_bodies[up], body)) {
						seen[up] = true;
						open.push_back(up);
					}
				}
			}
		}
	}

	/** @brief Synthetic cascades for each case the pairing must handle; appends PASS/FAIL lines. */
	inline bool SelfTest(std::string& a_report)
	{
		bool pass = true;
		const auto check = [&](bool a_ok, const char* a_what) {
			a_report += a_ok ? "    PASS " : "    FAIL ";
			a_report += a_what;
			a_report += '\n';
			pass = pass && a_ok;
		};
		// A body from (x0, top z) to (x1, foot z) along +x, 200 wide
		const auto body = [](float a_x0, float a_topZ, float a_x1, float a_footZ) {
			Body b;
			b.top[0] = a_x0;
			b.top[2] = a_topZ;
			b.foot[0] = a_x1;
			b.foot[2] = a_footZ;
			b.topWidth = b.footWidth = 200.0f;
			return b;
		};
		const auto brink = [](Body a_b, int a_index, float a_level, uint64_t a_key) {
			a_b.brink = a_index;
			a_b.brinkLevel = a_level;
			a_b.brinkKey = a_key;
			return a_b;
		};
		const auto landing = [](Body a_b, int a_index, float a_level, uint64_t a_key) {
			a_b.landing = a_index;
			a_b.landingLevel = a_level;
			a_b.landingKey = a_key;
			return a_b;
		};

		// Pools 1..4 at 0, -700, -1400, -2100. Each falls is a chain of bodies 600 u long, 1200-1800 u from brink to landing;
		// falls 3's middle body reads pool 4's plane hidden under land 500 u over it: a phantom, so it makes no landing
		const float phantomGround = -1600.0f, phantomLevel = -2100.0f;
		const bool phantomDropped = !Flowable(phantomGround, phantomLevel);
		std::vector<Body> bodies{
			brink(body(0, 40, 600, -300), 0, 0, 1),
			landing(body(600, -280, 1200, -750), 0, -700, 2),
			brink(body(1400, -660, 2000, -1000), 1, -700, 2),
			landing(body(2000, -980, 2600, -1450), 1, -1400, 3),
			brink(body(2800, -1360, 3400, -1700), 2, -1400, 3),
			phantomDropped ? body(3400, -1680, 4000, -1900) : landing(body(3400, -1680, 4000, -1900), 3, phantomLevel, 4),
			landing(body(4000, -1880, 4600, -2150), phantomDropped ? 2 : 4, -2100, 4),
			// Brink only: its body leads nowhere loaded
			brink(body(9000, 500, 9600, 100), 3, 500, 5),
			// Landing only: its top hangs in the air (the brink above is not loaded)
			landing(body(12000, 900, 12600, 200), phantomDropped ? 3 : 5, 200, 6),
		};
		check(phantomDropped, "a landing on ground 500 u over its plane is not flowable");
		check(Flowable(-2080.0f, -2100.0f) && Flowable(std::nanf(""), -2100.0f), "a landing on ground under level + 64 (or unknown ground) is flowable");
		std::vector<int> landingBrink, brinkLanding;
		Link(bodies, 4, 4, landingBrink, brinkLanding);
		check(landingBrink.size() == 4 && landingBrink[0] == 0 && landingBrink[1] == 1, "falls 1 and 2: each landing 1200 u from its brink pairs with it");
		check(landingBrink.size() == 4 && landingBrink[2] == 2, "falls 3: the landing pairs through the phantom body, 1800 u from its brink");
		check(brinkLanding.size() == 4 && brinkLanding[0] == 0 && brinkLanding[1] == 1 && brinkLanding[2] == 2, "each cascade brink feeds its own landing");
		check(brinkLanding.size() == 4 && brinkLanding[3] == OUTFLOW, "a brink with no landing below is an outflow");
		check(landingBrink.size() == 4 && landingBrink[3] == SPRING, "a landing with no brink loaded is a spring");

		// A chain never runs back past a pool: falls 2's top body without its brink makes falls 2's landing a spring
		bodies[2].brink = -1;
		Link(bodies, 4, 4, landingBrink, brinkLanding);
		check(landingBrink[1] == SPRING && brinkLanding[0] == 0, "a falls whose brink is missing does not take the brink of the falls above its pool");
		// A brink draining the pool it lands in is no falls
		bodies[2] = brink(bodies[2], 1, -1400, 3);
		Link(bodies, 4, 4, landingBrink, brinkLanding);
		check(landingBrink[1] == SPRING && brinkLanding[1] == OUTFLOW, "a brink on the landing's own water body does not feed it");
		return pass;
	}
}
