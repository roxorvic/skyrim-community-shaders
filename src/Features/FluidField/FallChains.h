#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so a console driver can run SelfTest() with `cl /std:c++20`.

#include "WaterSurfaces.h"

#include <algorithm>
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
	 * own brink). The brink must drain another water body, higher than the one the landing lands in. Every body counts, so
	 * a landing merged from bodies under two brinks takes both. Pairs that share a landing or a brink form one group: all
	 * its brinks drain into one counter, its lowest brink's, which all its landings pour.
	 * @param a_landingBrink Per landing, its group's counter brink, or SPRING.
	 * @param a_brinkCounter Per brink, its group's counter brink, or OUTFLOW.
	 */
	inline void Link(std::span<const Body> a_bodies, std::size_t a_landings, std::size_t a_brinks, std::vector<int>& a_landingBrink, std::vector<int>& a_brinkCounter)
	{
		std::vector<int> pairedBrink(a_landings, SPRING);
		std::vector<int> root(a_brinks);
		std::vector<bool> paired(a_brinks, false);
		for (std::size_t b = 0; b < a_brinks; b++)
			root[b] = static_cast<int>(b);
		const auto find = [&](int a_b) {
			while (root[a_b] != a_b)
				a_b = root[a_b] = root[root[a_b]];
			return a_b;
		};
		std::vector<std::size_t> open;
		std::vector<bool> seen;
		for (std::size_t start = 0; start < a_bodies.size(); start++) {
			const Body& from = a_bodies[start];
			if (from.landing < 0)
				continue;
			open.assign(1, start);
			seen.assign(a_bodies.size(), false);
			seen[start] = true;
			// Breadth first: the nearest brink up the chain
			for (std::size_t next = 0; next < open.size(); next++) {
				const Body& body = a_bodies[open[next]];
				if (body.brink >= 0 && body.brinkKey != from.landingKey && body.brinkLevel > from.landingLevel + MIN_DROP) {
					paired[body.brink] = true;
					int& first = pairedBrink[from.landing];
					if (first < 0)
						first = body.brink;
					else if (const int a = find(first), b = find(body.brink); a != b)
						root[std::max(a, b)] = std::min(a, b);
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
		a_landingBrink.assign(a_landings, SPRING);
		for (std::size_t l = 0; l < a_landings; l++)
			if (pairedBrink[l] >= 0)
				a_landingBrink[l] = find(pairedBrink[l]);
		a_brinkCounter.assign(a_brinks, OUTFLOW);
		for (std::size_t b = 0; b < a_brinks; b++)
			if (paired[b])
				a_brinkCounter[b] = find(static_cast<int>(b));
	}

	/**
	 * @brief Gives each falls end a slot it keeps across rescans, so counters and drives indexed by slot follow the end and
	 * not the distance order the ends come in: the slot whose last end shares the most bodies with it, else one that was
	 * empty, else any left.
	 * @param a_ends Each end's bodies (form IDs).
	 * @param a_slots Per slot, its end's bodies at the last scan (empty: unused); updated.
	 * @return Per end its slot, or -1 when none is left.
	 */
	inline std::vector<int> AssignSlots(std::span<const std::vector<uint32_t>> a_ends, std::vector<std::vector<uint32_t>>& a_slots)
	{
		std::vector<int> slotOf(a_ends.size(), -1);
		std::vector<bool> taken(a_slots.size(), false);
		for (std::size_t e = 0; e < a_ends.size(); e++) {
			std::size_t most = 0;
			for (std::size_t s = 0; s < a_slots.size(); s++) {
				std::size_t shared = 0;
				for (const uint32_t id : a_ends[e])
					shared += std::count(a_slots[s].begin(), a_slots[s].end(), id);
				if (!taken[s] && shared > most) {
					most = shared;
					slotOf[e] = static_cast<int>(s);
				}
			}
			if (slotOf[e] >= 0)
				taken[slotOf[e]] = true;
		}
		for (const bool wasEmpty : { true, false })
			for (std::size_t e = 0; e < a_ends.size(); e++)
				for (std::size_t s = 0; s < a_slots.size() && slotOf[e] < 0; s++)
					if (!taken[s] && a_slots[s].empty() == wasEmpty) {
						taken[s] = true;
						slotOf[e] = static_cast<int>(s);
					}
		for (std::size_t s = 0; s < a_slots.size(); s++)
			a_slots[s].clear();
		for (std::size_t e = 0; e < a_ends.size(); e++)
			if (slotOf[e] >= 0)
				a_slots[slotOf[e]] = a_ends[e];
		return slotOf;
	}

	/**
	 * @brief A brink group's whole drain (u³/s) from this level: the counter's rate over the share kept here; where its landings
	 * are all on the other level nothing is kept, and the drain is what that level takes from its bank.
	 */
	inline float GroupFlow(float a_counterRate, float a_share, float a_otherBankRate)
	{
		const float kept = 1.0f - a_share;
		return kept < 1e-3f ? a_otherBankRate : a_counterRate / kept;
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
		check(GroupFlow(0.0f, 1.0f, 5.0f) == 5.0f && GroupFlow(2.0f, 0.5f, 99.0f) == 4.0f && GroupFlow(3.0f, 0.0f, 99.0f) == 3.0f, "a group's drain: the other level's bank where all its landings are there, else counter over kept");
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
		std::vector<int> landingBrink, brinkCounter;
		Link(bodies, 4, 4, landingBrink, brinkCounter);
		check(landingBrink.size() == 4 && landingBrink[0] == 0 && landingBrink[1] == 1, "falls 1 and 2: each landing 1200 u from its brink pairs with it");
		check(landingBrink.size() == 4 && landingBrink[2] == 2, "falls 3: the landing pairs through the phantom body, 1800 u from its brink");
		check(brinkCounter.size() == 4 && brinkCounter[0] == 0 && brinkCounter[1] == 1 && brinkCounter[2] == 2, "each cascade brink is its own landing's counter");
		check(brinkCounter.size() == 4 && brinkCounter[3] == OUTFLOW, "a brink with no landing below is an outflow");
		check(landingBrink.size() == 4 && landingBrink[3] == SPRING, "a landing with no brink loaded is a spring");

		// A chain never runs back past a pool: falls 2's top body without its brink makes falls 2's landing a spring
		bodies[2].brink = -1;
		Link(bodies, 4, 4, landingBrink, brinkCounter);
		check(landingBrink[1] == SPRING && brinkCounter[0] == 0, "a falls whose brink is missing does not take the brink of the falls above its pool");
		// A brink draining the pool it lands in is no falls
		bodies[2] = brink(bodies[2], 1, -1400, 3);
		Link(bodies, 4, 4, landingBrink, brinkCounter);
		check(landingBrink[1] == SPRING && brinkCounter[1] == OUTFLOW, "a brink on the landing's own water body does not feed it");

		// A wide falls of two bodies whose tops stayed two brinks (420 u apart) and whose feet merged into one landing
		const std::vector<Body> wide{
			landing(brink(body(0, 40, 600, -300), 1, 0, 1), 0, -700, 2),
			landing(brink(body(0, 40, 600, -300), 0, 0, 1), 0, -700, 2),
		};
		Link(wide, 1, 2, landingBrink, brinkCounter);
		check(landingBrink[0] == 0 && brinkCounter[0] == 0 && brinkCounter[1] == 0, "two brinks over one merged landing both drain into the counter it pours");

		// Slots: ends keep theirs when the distance order flips, an end gone frees its slot, no slot left gives -1
		std::vector<std::vector<uint32_t>> slots(2);
		const std::vector<std::vector<uint32_t>> nearest{ { 10, 11 }, { 20 } }, flipped{ { 20, 21 }, { 11 } }, three{ { 30 }, { 11 }, { 40 } };
		const auto first = AssignSlots(nearest, slots);
		const auto second = AssignSlots(flipped, slots);
		check(first[0] == second[1] && first[1] == second[0], "a rescan in another distance order keeps each end's slot");
		const auto third = AssignSlots(three, slots);
		check(third[1] == first[0] && third[0] == first[1] && third[2] == -1, "a new end takes a freed slot; past the cap it gets none");
		return pass;
	}
}
