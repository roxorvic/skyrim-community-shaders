#pragma once

// Free of plugin headers (no PCH, globals or CommonLib) so a console driver can run SelfTest() with `cl /std:c++20`.

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace FluidFieldSim
{
	/** @brief One link of the river network (or a lake), matching `Reach` in FluidField/Reach.hlsli (32 bytes). */
	struct WaterReach
	{
		float discharge = 0.0f;   ///< m³/s, the link's reconciled Lacey discharge, eased (τ_Q); 0 for a lake or still water
		float width = 0.0f;       ///< m, the link's mean wetted width A_link / L_link
		float axis[2]{};          ///< Downstream unit direction of the link (world x east, y north)
		float outletRate = 0.0f;  ///< Lakes: m³/s that leaves the lake uniformly (Σ in − Σ out); 0 otherwise
		uint32_t kind = 2;        ///< 0 river link, 1 lake, 2 still (no discharge known)
		float pad[2]{};
	};
	static_assert(sizeof(WaterReach) == 32);

	/** @brief One cross-section station of a link, matching `Station` in FluidField/Reach.hlsli (16 bytes). */
	struct WaterStation
	{
		uint32_t reach = 0;       ///< Its link (index into the reaches)
		float length = 0.0f;      ///< m, the arc length of link it covers (midpoint to midpoint); 0: unused slot
		uint32_t neighbours = 0;  ///< Upstream station (low 16 bits) and downstream (high 16) on the same link; itself at an end
		float mapTexels = 0.0f;   ///< Its wet map texels; a level's grid holds (MapSpacing / CellSize)² cells per texel
	};
	static_assert(sizeof(WaterStation) == 16);

	/**
	 * @brief The river's discharge per link of its network, from vanilla data only (swe-physical-v2 B4.1).
	 *
	 * Wet map texels (vanilla level − bed > WET_THRESHOLD) are grouped by plane key into networks; a river network is
	 * thinned to a skeleton whose junctions and ends are the nodes and whose paths are the links. Each link's discharge is
	 * Lacey's regime width rule Q = (W / 4.75)² (Lacey 1930; P ≈ W for a wide channel), measured on cross-sections every
	 * width along it, then reconciled for exact mass at junctions and falls by weighted least squares in log space
	 * (Gauss-Newton on the KKT closed form). Sections double as stations, each with its own conveyance on the GPU
	 * (WaterReachSolveCS). Main thread.
	 */
	class ReachDischarge
	{
	public:
		static constexpr uint32_t MAX_REACHES = 256;    ///< Mirrors MAX_REACHES in Reach.hlsli; index 0 is still water
		static constexpr uint32_t MAX_STATIONS = 4096;  ///< Mirrors MAX_STATIONS in Reach.hlsli; index 0 is none

		/** @brief A waterfall's two ends (WaterfallSources), world units; an end outside the window is flagged off. */
		struct FallEnds
		{
			float brink[2]{};
			float brinkLevel = 0.0f;  ///< The water surface it leaves
			float landing[2]{};
			float landingLevel = 0.0f;  ///< The water surface it lands on
			float halfWidth = 0.0f;
			bool hasBrink = false;
			bool hasLanding = false;
		};

		/** @brief One link or lake as last rebuilt, for the log and the self-test. */
		struct LinkInfo
		{
			uint32_t reach = 0;             ///< Index into GetReaches(), 0 if it overflowed MAX_REACHES
			uint32_t kind = 0;              ///< As WaterReach::kind
			uint32_t sections = 0;          ///< Cross-sections that gave a width (complete inside the window)
			uint32_t stations = 0;          ///< Stations, ≥ 1
			float qHat = 0.0f;              ///< m³/s, the Lacey estimate exp(median ln Q_sec), merged with the cache
			float sigma = 0.0f;             ///< Relative error of qHat
			float q = 0.0f;                 ///< m³/s, reconciled (the eased discharge's target)
			float width = 0.0f;             ///< m
			float length = 0.0f;            ///< m, along the skeleton
			float bedSlope = 0.0f;          ///< Thalweg trend (cross-check only)
			float manning = 0.0f;           ///< m³/s, K_map √S_bed (cross-check only, never used)
			std::vector<float> stationArc;  ///< Map texels along the skeleton, in path order
		};

		/** @brief A lone landing's pour at the last rebuild: its own sheet's width rule and the flow leaving its node. */
		struct SpringPick
		{
			uint32_t fall = 0;            ///< Index in the Update falls
			std::vector<uint32_t> links;  ///< Network link indices of the links it took (parallel branches)
			float at[2]{};                ///< World position of the start of the largest of them
			double flow = 0.0;            ///< m³/s, their estimates summed
			double sheet = 0.0;           ///< m³/s, its sheet's Lacey estimate; it pours the smaller of the two
		};

		/** @brief Counters of the last rebuild. */
		struct Stats
		{
			uint32_t links = 0, lakes = 0, constrainedNodes = 0, unknowns = 0;
			uint32_t iterations = 0;  ///< Gauss-Newton iterations of the reconciliation
			uint32_t flips = 0;       ///< Links whose direction the reconciliation reversed
			uint32_t fallbacks = 0;   ///< Networks solved by topological propagation instead
			uint32_t droppedReaches = 0, droppedStations = 0;
			uint32_t pooledSections = 0;
			uint32_t flowDirected = 0;  ///< Links whose direction the flowmap gave (the rest: the bed trend)
			uint32_t mergedLinks = 0;   ///< Links merged away: slivers into a neighbouring channel, links joined at a former junction
			uint32_t sliverLinks = 0;   ///< Sliver networks kept as one link along their principal axis
			uint32_t dryLandings = 0;   ///< Lone landings with no river-link estimate downstream: they pour nothing
			float sSec = 0.0f;          ///< Pooled section scatter used
			double massResidual = 0.0;  ///< max |A Q − b| / max Q after the reconciliation
		};

		/**
		 * @brief Rebuilds networks, links, graph and discharges when a_inputVersion changed; every call eases the
		 * published discharges toward their targets over τ_Q = L_r / (5/3 U).
		 * @param a_map WaterMapBuilder::GetData(): MAP_CHANNELS floats per texel, toroidal.
		 * @param a_keys WaterMapBuilder::GetPlaneKeys(), same indexing.
		 * @param a_flow The flowmap's flow, 2 floats per texel, same indexing (FlowFromFlowmap); empty: none (bed trend).
		 * @param a_origin South-west lattice point of the map window.
		 * @return True when the reaches or stations changed (upload them).
		 */
		bool Update(std::span<const float> a_map, std::span<const uint64_t> a_keys, std::span<const float> a_flow, uint32_t a_res,
			const int32_t a_origin[2], std::span<const FallEnds> a_falls, uint64_t a_inputVersion, float a_deltaTime);

		/**
		 * @brief The texel box of Unified Water's flowmap (x0, y0, x1, y1; end exclusive, clamped to it) that the map window
		 * a_res² at a_origin, widened by a_pad lattice points, reads.
		 * @param a_flowmapSize The flowmap's texels (its cells × 64); a_flowmapOffset its cell offset (WaterCB's).
		 */
		static void FlowmapBox(uint32_t a_res, const int32_t a_origin[2], int32_t a_pad, const int32_t a_flowmapSize[2], const int32_t a_flowmapOffset[2], int32_t a_box[4]);
		/**
		 * @brief The flow at every lattice point of the map window, as WaterCommon's SampleRiverFlow reads it (bilinear, without
		 * RiverSpeed), from a B8G8R8A8 copy of a flowmap box; 2 floats per texel, toroidal like the map; 0 outside the box.
		 */
		static void FlowFromFlowmap(const uint8_t* a_bgra, std::size_t a_rowPitch, const int32_t a_box[4], const int32_t a_flowmapSize[2], const int32_t a_flowmapOffset[2],
			uint32_t a_res, const int32_t a_origin[2], std::vector<float>& a_flow);

		/**
		 * @brief The station index (0 none) of every texel of a map window of a_res² at a_origin, toroidal like the map
		 * (lattice (x, y) at texel (x mod res, y mod res)). Texels outside the last rebuild's window get 0.
		 */
		void Index(uint32_t a_res, const int32_t a_origin[2], std::vector<uint16_t>& a_out) const;

		std::span<const WaterReach> GetReaches() const { return reaches; }
		std::span<const WaterStation> GetStations() const { return stations; }
		/** @brief m³/s per Update fall (reconciled; 0 where its ends matched no water): B4.5's fall discharge. */
		std::span<const float> GetFallDischarges() const { return fallDischarge; }
		/** @brief Fall a_end's discharge; a_rule only for one the solve never saw (0 is a real value: a dry landing pours nothing). */
		static float PourOr(std::span<const float> a_fallQ, std::size_t a_end, float a_rule) { return a_end < a_fallQ.size() ? a_fallQ[a_end] : a_rule; }
		/**
		 * @brief The measured supply of the bodies a falls end made rivers: a_pour is each Update fall's landing pour (m³/s, the
		 * sim's own, same order as the falls; negative: not measured). A body such a landing feeds takes its links' discharge
		 * scaled by measured / estimated pour (no supply, no push: a link's discharge is what drives the slope S = (Q/K)²); a
		 * body with a falls end and no landing in it has none. Rivers by the water type's flag are untouched.
		 * @return True when a link's target changed.
		 */
		bool SetSupply(std::span<const float> a_pour);
		const std::vector<LinkInfo>& GetLinks() const { return links; }
		const std::vector<SpringPick>& GetSpringPicks() const { return springPicks; }
		const Stats& GetStats() const { return stats; }
		/** @brief Counts rebuilds (the station map changed: re-index) and Update calls that changed the reaches (re-upload). */
		uint64_t GetRebuildCount() const { return rebuildCount; }
		uint64_t GetChangeCount() const { return changeCount; }
		/** @brief A rebuild ran since the last Clear. */
		bool IsBuilt() const { return built; }

		/** @brief One line per link: Q, Q̂, σ, sections, W, S_bed and Q_M/Q, for LogProbe. */
		std::string DescribeReaches() const;

		/** @brief Forgets everything, the cache too (a worldspace change). */
		void Clear();

		/** @brief Synthetic maps: straight channel, Y junction, island, braids, falls, still pond, cache. Appends a table. */
		static bool SelfTest(std::string& a_report);

	private:
		struct Cached
		{
			float q = 0.0f;
			float sigma = 0.0f;
		};

		void Rebuild(std::span<const float> a_map, std::span<const uint64_t> a_keys, std::span<const float> a_flow, uint32_t a_res, const int32_t a_origin[2],
			std::span<const FallEnds> a_falls);
		/** @brief Lacey discharge of one transect's samples (1 wet): runs split at dry gaps over SPLIT_GAP world units. */
		static float SectionDischarge(std::span<const uint8_t> a_wet, float a_step, float* a_widest = nullptr);

		std::vector<WaterReach> reaches;
		std::vector<WaterStation> stations;
		std::vector<float> targets;   ///< Reconciled discharge per reach, which `reaches` eases toward
		std::vector<float> easeTime;  ///< τ_Q per reach, seconds
		std::vector<float> fallDischarge;
		std::vector<LinkInfo> links;
		std::vector<SpringPick> springPicks;
		std::vector<float> baseTargets;                     ///< `targets` as reconciled, before SetSupply scaled the falls-fed ones
		std::vector<int> reachNetwork;                      ///< Per reach, its falls-fed river's index in supplyLandings, or -1
		std::vector<std::vector<uint32_t>> supplyLandings;  ///< Per falls-fed river, the Update falls landing in it
		std::vector<uint8_t> supplyByFalls;                 ///< 1 when the network became a river solely due to falls (0 floor allowed)
		Stats stats;

		std::vector<uint16_t> stationMap;  ///< Window texels (row-major from the origin), station per texel
		uint32_t mapRes = 0;
		int32_t mapOrigin[2]{};
		uint64_t builtVersion = 0;
		bool built = false;
		uint64_t rebuildCount = 0, changeCount = 0;

		std::unordered_map<uint64_t, Cached> cache;        ///< Keyed by plane key ^ world tile
		std::unordered_map<uint64_t, uint32_t> tileReach;  ///< Last rebuild's reach per tile, to carry its eased discharge over
	};
}
