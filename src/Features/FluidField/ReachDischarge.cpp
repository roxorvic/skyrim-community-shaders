#include "ReachDischarge.h"

#include "WaterMapBuilder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <numeric>
#include <unordered_set>

namespace FluidFieldSim
{
	namespace
	{
		constexpr float METRES_PER_UNIT = 0.01428f;
		constexpr float SPACING = WaterMapBuilder::MAP_SPACING;
		constexpr uint32_t CHANNELS = WaterMapBuilder::MAP_CHANNELS;
		constexpr float NO_WATER_HALF = -0.5e8f;  ///< Half ShallowWaterSolver::NO_WATER: surfaces below it are "no water"
		constexpr float WET_THRESHOLD = 1.0f;     ///< Mirrors WaterParams::wetThreshold
		constexpr uint32_t STILL_TEXELS = 10;     ///< Smaller networks are still water (H2: only 1-texel strays)
		constexpr float LACEY = 3.1f;             ///< Lacey's regime perimeter P = 3.1 √Q (SI); P ≈ W for a wide channel
		constexpr float SPLIT_GAP = 70.0f;        ///< World units of dry across a section that split it into two channels
		/// shortcut: from literature/estimate, measured at B14 (part E rev2). Section scatter of ln Q_sec about its link's
		/// median when the window holds fewer than MIN_POOLED sections, or they show none (pool/riffle width ±30 % gives ±0.5
		/// in ln Q)
		constexpr float S_SEC_DEFAULT = 0.4f;
		constexpr uint32_t MIN_POOLED = 8;
		/// Links with fewer sections give no residual to the pool: one section's residual is 0 by construction, two are ±equal
		constexpr std::size_t MIN_LINK_SECTIONS = 3;
		/// Water narrower than this (metres, about 3 map texels) is a sliver, not a channel of its own (swe-physical-v2 B4 risks)
		constexpr float SLIVER_WIDTH = 3.0f;
		/// Map texels a sliver may lie from a channel and still be part of it
		constexpr int SLIVER_REACH = 4;
		/// A link's flowmap gives its direction where the along-link part of its mean flow is at least this share of the mean
		/// speed (below it a still pool: the bed trend decides)
		constexpr double FLOW_DIRECTED = 0.3;
		constexpr double NO_PRIOR = 1e3;       ///< σ of an unknown set by mass alone (swe-physical-v2 §1)
		constexpr double INFLOW_SIGMA = 1e-3;  ///< σ of a lone landing's inflow: held, so its pool's node balance falls to the links
		/// A lone landing pours the smallest river-link estimate downstream on its chain, as an estimate (not held); false: the
		/// width rule at its sheet's width, held
		constexpr bool SPRING_FROM_LINKS = true;
		constexpr float MANNING_N = 0.032f;        ///< Mirrors MANNING_N in WaterCommon.hlsli
		constexpr float FALL_LEVEL_MATCH = 64.0f;  ///< Mirrors FALL_LEVEL_MATCH in WaterCommon.hlsli
		constexpr int FALL_SNAP = 2;               ///< Texels a fall's end may sit beside its water (H2: landings on a dry texel)
		/// Window texels the mask is extended by (replicating its edge) before thinning, so the skeleton's end forks fall
		/// outside the window and links cross its edge cleanly; wider than the widest channel's half-width
		constexpr int PAD = 32;
		/// Spurs shorter than this times the junction's distance to the bank are bank notches, not channels
		constexpr float SPUR = 1.5f;
		constexpr int MAX_ITERATIONS = 8;
		constexpr double LOG_TOLERANCE = 1e-4;
		constexpr uint64_t LANDING_TAG = 0x9E3779B97F4A7C15ull;

		/** @brief Cache key: a plane key and the 256-unit world tile (4 lattice points) of a lattice point. */
		uint64_t TileKey(uint64_t a_planeKey, int32_t a_lx, int32_t a_ly)
		{
			const auto tx = static_cast<uint32_t>(a_lx >> 2);
			const auto ty = static_cast<uint32_t>(a_ly >> 2);
			uint64_t h = ((static_cast<uint64_t>(tx) << 32) | ty) * 0x9E3779B97F4A7C15ull;
			return a_planeKey ^ h ^ (h >> 29);
		}

		template <class T>
		T Median(std::vector<T> a_values)
		{
			const std::size_t half = a_values.size() / 2;
			std::nth_element(a_values.begin(), a_values.begin() + half, a_values.end());
			const T upper = a_values[half];
			if (a_values.size() % 2)
				return upper;
			return (upper + *std::max_element(a_values.begin(), a_values.begin() + half)) / T(2);
		}

		/** @brief Solves M x = r for a symmetric positive semi-definite M; dependent rows (a closed network) get x = 0. */
		std::vector<double> SolveSemiDefinite(std::vector<double> a_m, std::vector<double> a_r, std::size_t a_n)
		{
			std::vector<std::size_t> pivotColumn;
			double scale = 0.0;
			for (std::size_t i = 0; i < a_n; i++)
				scale = std::max(scale, std::abs(a_m[i * a_n + i]));
			const double tolerance = 1e-12 * std::max(scale, 1e-300);
			std::size_t row = 0;
			for (std::size_t column = 0; column < a_n && row < a_n; column++) {
				std::size_t pivot = row;
				for (std::size_t i = row + 1; i < a_n; i++)
					if (std::abs(a_m[i * a_n + column]) > std::abs(a_m[pivot * a_n + column]))
						pivot = i;
				if (std::abs(a_m[pivot * a_n + column]) <= tolerance)
					continue;
				for (std::size_t k = 0; k < a_n; k++)
					std::swap(a_m[pivot * a_n + k], a_m[row * a_n + k]);
				std::swap(a_r[pivot], a_r[row]);
				const double inverse = 1.0 / a_m[row * a_n + column];
				for (std::size_t k = 0; k < a_n; k++)
					a_m[row * a_n + k] *= inverse;
				a_r[row] *= inverse;
				for (std::size_t i = 0; i < a_n; i++) {
					const double factor = a_m[i * a_n + column];
					if (i == row || factor == 0.0)
						continue;
					for (std::size_t k = 0; k < a_n; k++)
						a_m[i * a_n + k] -= factor * a_m[row * a_n + k];
					a_r[i] -= factor * a_r[row];
				}
				pivotColumn.push_back(column);
				row++;
			}
			std::vector<double> x(a_n, 0.0);
			for (std::size_t i = 0; i < pivotColumn.size(); i++)
				x[pivotColumn[i]] = a_r[i];
			return x;
		}

		/** @brief An unknown discharge of the reconciliation: its prior and where it enters (+) and leaves (−) nodes. */
		struct Column
		{
			double qHat = 1.0;
			double sigma = NO_PRIOR;
			std::vector<std::pair<int, double>> entries;  ///< (node, coefficient)
			int link = -1;
			bool positive = false;  ///< Kept positive even without a prior: a link the flowmap gave its direction
		};

		/**
		 * @brief Mass reconciliation in log space (swe-physical-v2 §1): minimise Σ ((ln Q − ln Q̂) / σ)² subject to A Q = b
		 * (b = 0), by Newton's method on its KKT system in x = ln Q (unknowns without a prior stay linear, unless the flowmap
		 * gave a link its direction). Each step linearises the constraint at the current Q,
		 * B Δx = −A Q with B = A diag(Q), and solves H Δx + Bᵀ μ = −(x − x̂)/σ² in closed form through B H⁻¹ Bᵀ. One last
		 * projection, Q −= D Aᵀ (A D Aᵀ)⁻¹ A Q with D = diag((σ Q)²), makes mass exact.
		 * @return Iterations used.
		 */
		int Reconcile(const std::vector<Column>& a_columns, const std::vector<int>& a_rowOfNode, std::size_t a_rows, std::vector<double>& a_q)
		{
			const std::size_t columns = a_columns.size();
			a_q.resize(columns);
			for (std::size_t c = 0; c < columns; c++)
				a_q[c] = a_columns[c].qHat;
			if (a_rows == 0)
				return 0;
			constexpr double MAX_STEP = 3.0;  // ln Q per iteration, so exp never overflows
			// An unknown without a prior (σ = NO_PRIOR) has no log to anchor: it stays a plain discharge, set by mass (it may even
			// come out negative, which the caller reads as a direction), weighted in absolute terms by σ max(Q̂, 1)
			std::vector<uint8_t> free(columns);
			std::vector<double> prior(columns), x(columns), variance(columns);
			for (std::size_t c = 0; c < columns; c++) {
				free[c] = a_columns[c].sigma >= 0.5 * NO_PRIOR && !a_columns[c].positive;
				prior[c] = free[c] ? a_columns[c].qHat : std::log(std::max(a_columns[c].qHat, 1e-9));
				const double s = a_columns[c].sigma * (free[c] ? std::max(a_columns[c].qHat, 1.0) : 1.0);
				variance[c] = s * s;
			}
			// (A diag(w) Aᵀ) as the dense normal matrix, A v, and (Aᵀ λ)_c, over the constrained rows
			const auto normal = [&](const std::vector<double>& a_weight) {
				std::vector<double> m(a_rows * a_rows, 0.0);
				for (std::size_t c = 0; c < columns; c++)
					for (const auto& [n1, k1] : a_columns[c].entries)
						for (const auto& [n2, k2] : a_columns[c].entries)
							if (a_rowOfNode[n1] >= 0 && a_rowOfNode[n2] >= 0)
								m[a_rowOfNode[n1] * a_rows + a_rowOfNode[n2]] += k1 * a_weight[c] * k2;
				return m;
			};
			const auto times = [&](const std::vector<double>& a_v) {
				std::vector<double> r(a_rows, 0.0);
				for (std::size_t c = 0; c < columns; c++)
					for (const auto& [node, coefficient] : a_columns[c].entries)
						if (const int row = a_rowOfNode[node]; row >= 0)
							r[row] += coefficient * a_v[c];
				return r;
			};
			const auto backTimes = [&](const std::vector<double>& a_lambda, std::size_t c) {
				double sum = 0.0;
				for (const auto& [node, coefficient] : a_columns[c].entries)
					if (const int row = a_rowOfNode[node]; row >= 0)
						sum += coefficient * a_lambda[row];
				return sum;
			};
			std::vector<double> q(columns), slope(columns), weight(columns), offset(columns), curvature(columns), multipliers(a_rows, 0.0);
			// Start from the linear closed form (mass exact, weighted by σ Q̂), so the free unknowns begin where mass puts them
			{
				for (std::size_t c = 0; c < columns; c++) {
					q[c] = a_columns[c].qHat;
					weight[c] = free[c] ? variance[c] : variance[c] * q[c] * q[c];
				}
				const auto lambda = SolveSemiDefinite(normal(weight), times(q), a_rows);
				for (std::size_t c = 0; c < columns; c++) {
					const double start = q[c] - weight[c] * backTimes(lambda, c);
					x[c] = free[c] ? start : std::log(std::max(start, a_columns[c].sigma >= 0.5 * NO_PRIOR ? 0.05 : 1e-3 * q[c]));
				}
			}
			// Newton on the Lagrangian: its Hessian is diag(1/σ² + Q (Aᵀμ)) in the log unknowns (μ the last step's multipliers;
			// the first step is Gauss-Newton), 1/σ² in the free ones
			int iteration = 0;
			while (iteration < MAX_ITERATIONS) {
				iteration++;
				for (std::size_t c = 0; c < columns; c++) {
					q[c] = free[c] ? x[c] : std::exp(x[c]);
					slope[c] = free[c] ? 1.0 : q[c];  // dQ/dx
					const double base = 1.0 / variance[c];
					const double hessian = free[c] ? base : base + q[c] * backTimes(multipliers, c);
					curvature[c] = hessian > 0.1 * base ? hessian : base;
					weight[c] = slope[c] * slope[c] / curvature[c];                  // B H⁻¹ Bᵀ = A diag(slope² / h) Aᵀ
					offset[c] = slope[c] * (x[c] - prior[c]) * base / curvature[c];  // B H⁻¹ g
				}
				auto rhs = times(q);  // A Q − B H⁻¹ g
				const auto gradient = times(offset);
				for (std::size_t r = 0; r < a_rows; r++)
					rhs[r] -= gradient[r];
				multipliers = SolveSemiDefinite(normal(weight), rhs, a_rows);
				double change = 0.0;
				for (std::size_t c = 0; c < columns; c++) {
					const double newton = -((x[c] - prior[c]) / variance[c] + slope[c] * backTimes(multipliers, c)) / curvature[c];
					const double step = free[c] ? newton : std::clamp(newton, -MAX_STEP, MAX_STEP);
					x[c] += step;
					change = std::max(change, free[c] ? std::abs(step) / std::max(std::abs(x[c]), 1e-3) : std::abs(step));
				}
				if (change < LOG_TOLERANCE)
					break;
			}
			for (std::size_t c = 0; c < columns; c++) {
				q[c] = free[c] ? x[c] : std::exp(x[c]);
				weight[c] = free[c] ? variance[c] : variance[c] * q[c] * q[c];
			}
			const auto lambda = SolveSemiDefinite(normal(weight), times(q), a_rows);
			for (std::size_t c = 0; c < columns; c++)
				a_q[c] = q[c] - weight[c] * backTimes(lambda, c);
			return iteration;
		}
	}

	float ReachDischarge::SectionDischarge(std::span<const uint8_t> a_wet, float a_step, float* a_widest)
	{
		float q = 0.0f, widest = 0.0f;
		int start = -1, last = -1;
		const auto close = [&] {
			if (start < 0)
				return;
			const float width = static_cast<float>(last - start + 1) * a_step;
			const float w = width * METRES_PER_UNIT / LACEY;
			q += w * w;
			widest = std::max(widest, width);
		};
		for (int i = 0; i < static_cast<int>(a_wet.size()); i++) {
			if (!a_wet[i])
				continue;
			if (start >= 0 && static_cast<float>(i - last - 1) * a_step > SPLIT_GAP) {
				close();
				start = -1;
			}
			if (start < 0)
				start = i;
			last = i;
		}
		close();
		if (a_widest)
			*a_widest = widest;
		return q;
	}

	void ReachDischarge::FlowmapBox(uint32_t a_res, const int32_t a_origin[2], int32_t a_pad, const int32_t a_flowmapSize[2], const int32_t a_flowmapOffset[2], int32_t a_box[4])
	{
		// SampleRiverFlow at lattice point (lx, ly) = world (64 lx, 64 ly) averages flowmap texels x = lx + 64 offX - 1 (+1)
		// and y = H - ly - 64 offY - 1 (+1), rows running south from the north edge
		const int32_t lx0 = a_origin[0] - a_pad, lx1 = a_origin[0] + static_cast<int32_t>(a_res) + a_pad - 1;
		const int32_t ly0 = a_origin[1] - a_pad, ly1 = a_origin[1] + static_cast<int32_t>(a_res) + a_pad - 1;
		a_box[0] = std::clamp(lx0 + 64 * a_flowmapOffset[0] - 1, 0, a_flowmapSize[0]);
		a_box[2] = std::clamp(lx1 + 64 * a_flowmapOffset[0] + 1, 0, a_flowmapSize[0] - 1) + 1;
		a_box[1] = std::clamp(a_flowmapSize[1] - ly1 - 64 * a_flowmapOffset[1] - 1, 0, a_flowmapSize[1]);
		a_box[3] = std::clamp(a_flowmapSize[1] - ly0 - 64 * a_flowmapOffset[1], 0, a_flowmapSize[1] - 1) + 1;
	}

	void ReachDischarge::FlowFromFlowmap(const uint8_t* a_bgra, std::size_t a_rowPitch, const int32_t a_box[4], const int32_t a_flowmapSize[2], const int32_t a_flowmapOffset[2],
		uint32_t a_res, const int32_t a_origin[2], std::vector<float>& a_flow)
	{
		a_flow.assign(static_cast<std::size_t>(a_res) * a_res * 2, 0.0f);
		// LoadRiverFlow: (RG * 2 - 1) * A, the texel clamped to the flowmap; the copy holds only the box
		const auto load = [&](int32_t x, int32_t y, float& a_x, float& a_y) {
			x = std::clamp(x, 0, a_flowmapSize[0] - 1);
			y = std::clamp(y, 0, a_flowmapSize[1] - 1);
			if (x < a_box[0] || y < a_box[1] || x >= a_box[2] || y >= a_box[3])
				return false;
			const uint8_t* texel = a_bgra + static_cast<std::size_t>(y - a_box[1]) * a_rowPitch + static_cast<std::size_t>(x - a_box[0]) * 4;
			const float alpha = texel[3] / 255.0f;
			a_x += (texel[2] / 255.0f * 2.0f - 1.0f) * alpha;
			a_y += (texel[1] / 255.0f * 2.0f - 1.0f) * alpha;
			return true;
		};
		for (uint32_t j = 0; j < a_res; j++)
			for (uint32_t i = 0; i < a_res; i++) {
				const int32_t lx = a_origin[0] + static_cast<int32_t>(i), ly = a_origin[1] + static_cast<int32_t>(j);
				const int32_t x0 = lx + 64 * a_flowmapOffset[0] - 1, y0 = a_flowmapSize[1] - ly - 64 * a_flowmapOffset[1] - 1;
				float fx = 0.0f, fy = 0.0f;
				bool all = true;
				for (int k = 0; k < 4; k++)
					all = load(x0 + (k & 1), y0 + (k >> 1), fx, fy) && all;
				if (!all)
					continue;
				const std::size_t t = static_cast<std::size_t>(static_cast<uint32_t>(ly) & (a_res - 1)) * a_res + (static_cast<uint32_t>(lx) & (a_res - 1));
				a_flow[2 * t] = 0.25f * fx;
				a_flow[2 * t + 1] = 0.25f * fy;
			}
	}

	void ReachDischarge::Clear()
	{
		reaches.clear();
		stations.clear();
		targets.clear();
		easeTime.clear();
		baseTargets.clear();
		reachNetwork.clear();
		supplyLandings.clear();
		supplyByFalls.clear();
		fallDischarge.clear();
		links.clear();
		stats = {};
		stationMap.clear();
		mapRes = 0;
		built = false;
		builtVersion = 0;
		cache.clear();
		tileReach.clear();
	}

	bool ReachDischarge::Update(std::span<const float> a_map, std::span<const uint64_t> a_keys, std::span<const float> a_flow, uint32_t a_res,
		const int32_t a_origin[2], std::span<const FallEnds> a_falls, uint64_t a_inputVersion, float a_deltaTime)
	{
		bool changed = false;
		if (!built || a_inputVersion != builtVersion) {
			if (a_res < 4 || (a_res & (a_res - 1)) || a_map.size() < static_cast<std::size_t>(a_res) * a_res * CHANNELS)
				return false;
			Rebuild(a_map, a_keys, a_flow, a_res, a_origin, a_falls);
			built = true;
			builtVersion = a_inputVersion;
			rebuildCount++;
			changed = true;
		}
		for (std::size_t r = 0; r < reaches.size(); r++) {
			auto& discharge = reaches[r].discharge;
			if (reaches[r].kind != 0 || discharge == targets[r])
				continue;
			// Kinematic-wave easing (Lighthill & Whitham 1955): a discharge change travels as the river carries it
			const float blend = easeTime[r] > 0.0f ? 1.0f - std::exp(-std::max(a_deltaTime, 0.0f) / easeTime[r]) : 1.0f;
			discharge += (targets[r] - discharge) * blend;
			if (std::abs(targets[r] - discharge) <= 1e-6f * targets[r])
				discharge = targets[r];
			changed = changed || blend > 0.0f;
		}
		changeCount += changed;
		return changed;
	}

	bool ReachDischarge::SetSupply(std::span<const float> a_pour)
	{
		bool changed = false;
		std::vector<float> scale(supplyLandings.size(), 1.0f);
		for (std::size_t n = 0; n < supplyLandings.size(); n++) {
			if (std::find(reachNetwork.begin(), reachNetwork.end(), static_cast<int>(n)) == reachNetwork.end())
				continue;
			double estimate = 0.0, measured = 0.0;
			for (const auto f : supplyLandings[n]) {
				estimate += f < fallDischarge.size() ? fallDischarge[f] : 0.0f;
				measured += f < a_pour.size() ? std::max(a_pour[f], 0.0f) : 0.0f;
			}
			const float raw = supplyLandings[n].empty() || !(estimate > 1e-9) ? 0.0f : static_cast<float>(measured / estimate);
			const bool pureByFalls = n < supplyByFalls.size() && supplyByFalls[n] != 0;
			scale[n] = pureByFalls ? raw : std::max(raw, 0.25f);
		}
		for (std::size_t r = 1; r < targets.size() && r < baseTargets.size() && r < reachNetwork.size(); r++) {
			if (reachNetwork[r] < 0)
				continue;
			const float target = baseTargets[r] * scale[reachNetwork[r]];
			if (std::abs(target - targets[r]) > 1e-4f * std::max(target, 1e-3f)) {
				targets[r] = target;
				changed = true;
			}
		}
		return changed;
	}

	void ReachDischarge::Index(uint32_t a_res, const int32_t a_origin[2], std::vector<uint16_t>& a_out) const
	{
		a_out.assign(static_cast<std::size_t>(a_res) * a_res, 0);
		if (!built || stationMap.empty())
			return;
		const auto n = static_cast<int32_t>(mapRes);
		for (int32_t j = 0; j < static_cast<int32_t>(a_res); j++) {
			const int32_t ly = a_origin[1] + j;
			const int32_t sj = ly - mapOrigin[1];
			if (sj < 0 || sj >= n)
				continue;
			for (int32_t i = 0; i < static_cast<int32_t>(a_res); i++) {
				const int32_t lx = a_origin[0] + i;
				const int32_t si = lx - mapOrigin[0];
				if (si < 0 || si >= n)
					continue;
				a_out[static_cast<std::size_t>(static_cast<uint32_t>(ly) & (a_res - 1)) * a_res + (static_cast<uint32_t>(lx) & (a_res - 1))] =
					stationMap[static_cast<std::size_t>(sj) * n + si];
			}
		}
	}

	void ReachDischarge::Rebuild(std::span<const float> a_map, std::span<const uint64_t> a_keys, std::span<const float> a_flow, uint32_t a_res, const int32_t a_origin[2],
		std::span<const FallEnds> a_falls)
	{
		const int n = static_cast<int>(a_res);
		const std::size_t texels = static_cast<std::size_t>(n) * n;
		const int32_t ox = a_origin[0], oy = a_origin[1];
		const auto index = [n](int i, int j) { return static_cast<std::size_t>(j) * n + i; };
		const auto inside = [n](int i, int j) { return i >= 0 && j >= 0 && i < n && j < n; };
		const auto onBorder = [n](int i, int j) { return i == 0 || j == 0 || i == n - 1 || j == n - 1; };
		stats = {};

		// Window texels, row-major from the origin
		std::vector<float> level(texels), bed(texels), flow(texels);
		std::vector<uint8_t> wet(texels), land(texels);
		std::vector<uint64_t> key(texels, 0);
		std::vector<float> flowX(texels, 0.0f), flowY(texels, 0.0f);  // The flowmap's flow (direction × strength)
		for (int j = 0; j < n; j++) {
			for (int i = 0; i < n; i++) {
				const std::size_t t = static_cast<std::size_t>(static_cast<uint32_t>(oy + j) & (a_res - 1)) * a_res + (static_cast<uint32_t>(ox + i) & (a_res - 1));
				const std::size_t w = index(i, j);
				bed[w] = a_map[t * CHANNELS];
				level[w] = a_map[t * CHANNELS + 1];
				flow[w] = a_map[t * CHANNELS + 2];
				land[w] = a_map[t * CHANNELS + 3] > 0.0f;
				key[w] = t < a_keys.size() ? a_keys[t] : 0;
				if (2 * t + 1 < a_flow.size()) {
					flowX[w] = a_flow[2 * t];
					flowY[w] = a_flow[2 * t + 1];
				}
				wet[w] = level[w] > NO_WATER_HALF && level[w] - bed[w] > WET_THRESHOLD;
			}
		}

		// 1. Networks: wet texels of one plane key, 4-connected
		struct Network
		{
			uint64_t key = 0;
			uint32_t size = 0;
			bool river = false;
			bool byFalls = false;            ///< River only because a falls end stands on it (SetSupply)
			bool openUpstream = false;       ///< At least one source link enters from an open grid/data edge
			std::vector<uint32_t> landings;  ///< Update falls landing in it
			bool still = false;
			bool merged = false;  ///< A sliver that joined the channel beside it
			int lakeNode = -1;
		};
		std::vector<Network> networks;
		std::vector<int> net(texels, -1);
		std::vector<std::size_t> queue;
		for (std::size_t seed = 0; seed < texels; seed++) {
			if (!wet[seed] || net[seed] >= 0)
				continue;
			const int id = static_cast<int>(networks.size());
			Network network{ .key = key[seed] };
			queue.assign(1, seed);
			net[seed] = id;
			for (std::size_t head = 0; head < queue.size(); head++) {
				const std::size_t w = queue[head];
				network.size++;
				network.river = network.river || flow[w] > 0.0f;
				const int i = static_cast<int>(w % n), j = static_cast<int>(w / n);
				const int di[4] = { 1, -1, 0, 0 }, dj[4] = { 0, 0, 1, -1 };
				for (int k = 0; k < 4; k++) {
					if (!inside(i + di[k], j + dj[k]))
						continue;
					const std::size_t q = index(i + di[k], j + dj[k]);
					if (wet[q] && net[q] < 0 && key[q] == network.key) {
						net[q] = id;
						queue.push_back(q);
					}
				}
			}
			network.still = network.size < STILL_TEXELS;
			networks.push_back(network);
		}
		// A body a falls end stands on is a river, flowmap water type or not
		for (std::size_t f = 0; f < a_falls.size(); f++)
			for (const bool landing : { false, true }) {
				const auto& fall = a_falls[f];
				if (!(landing ? fall.hasLanding : fall.hasBrink))
					continue;
				const auto& pos = landing ? fall.landing : fall.brink;
				const float endLevel = landing ? fall.landingLevel : fall.brinkLevel;
				const int ci = static_cast<int>(std::lround(pos[0] / SPACING)) - ox, cj = static_cast<int>(std::lround(pos[1] / SPACING)) - oy;
				for (int dj = -FALL_SNAP; dj <= FALL_SNAP; dj++)
					for (int di = -FALL_SNAP; di <= FALL_SNAP; di++)
						if (inside(ci + di, cj + dj)) {
							const std::size_t w = index(ci + di, cj + dj);
							if (wet[w] && net[w] >= 0 && std::abs(level[w] - endLevel) <= FALL_LEVEL_MATCH) {
								auto& network = networks[net[w]];
								if (!network.river)
									network.byFalls = true;
								network.river = true;
								if (landing && std::find(network.landings.begin(), network.landings.end(), f) == network.landings.end())
									network.landings.push_back(static_cast<uint32_t>(f));
							}
						}
			}
		const auto isRiver = [&](int a_net) { return a_net >= 0 && networks[a_net].river && !networks[a_net].still; };

		// 2. Links. The mask closes one-texel dry gaps (64 units < SPLIT_GAP), so a rock inside a channel makes no island
		std::vector<int> label(texels, -1);
		for (std::size_t w = 0; w < texels; w++)
			if (isRiver(net[w]))
				label[w] = net[w];
		{
			auto closed = label;
			for (int j = 1; j < n - 1; j++)
				for (int i = 1; i < n - 1; i++) {
					const std::size_t w = index(i, j);
					if (wet[w])
						continue;
					if (label[w - 1] >= 0 && label[w - 1] == label[w + 1])
						closed[w] = label[w - 1];
					else if (label[w - n] >= 0 && label[w - n] == label[w + n])
						closed[w] = label[w - n];
				}
			label.swap(closed);
		}

		const int m = n + 2 * PAD;
		const std::size_t padded = static_cast<std::size_t>(m) * m;
		std::vector<int> padLabel(padded);
		for (int y = 0; y < m; y++)
			for (int x = 0; x < m; x++)
				padLabel[static_cast<std::size_t>(y) * m + x] = label[index(std::clamp(x - PAD, 0, n - 1), std::clamp(y - PAD, 0, n - 1))];

		// Distance to the bank (chamfer 1, √2), in texels: a channel w texels wide reads about (w + 1) / 2 at its centre
		std::vector<float> bank(padded);
		{
			constexpr float FAR_AWAY = 1e9f;
			for (int y = 0; y < m; y++)
				for (int x = 0; x < m; x++) {
					const std::size_t p = static_cast<std::size_t>(y) * m + x;
					const int own = padLabel[p];
					if (own < 0) {
						bank[p] = 0.0f;
						continue;
					}
					bool edge = false;
					const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
					for (int k = 0; k < 4; k++) {
						const int qx = x + dx[k], qy = y + dy[k];
						edge = edge || (qx >= 0 && qy >= 0 && qx < m && qy < m && padLabel[static_cast<std::size_t>(qy) * m + qx] != own);
					}
					bank[p] = edge ? 1.0f : FAR_AWAY;
				}
			const auto relax = [&](int x, int y, int qx, int qy, float step) {
				if (qx < 0 || qy < 0 || qx >= m || qy >= m)
					return;
				float& d = bank[static_cast<std::size_t>(y) * m + x];
				d = std::min(d, bank[static_cast<std::size_t>(qy) * m + qx] + step);
			};
			constexpr float DIAGONAL = 1.41421356f;
			for (int y = 0; y < m; y++)
				for (int x = 0; x < m; x++) {
					relax(x, y, x - 1, y, 1.0f);
					relax(x, y, x - 1, y - 1, DIAGONAL);
					relax(x, y, x, y - 1, 1.0f);
					relax(x, y, x + 1, y - 1, DIAGONAL);
				}
			for (int y = m - 1; y >= 0; y--)
				for (int x = m - 1; x >= 0; x--) {
					relax(x, y, x + 1, y, 1.0f);
					relax(x, y, x + 1, y + 1, DIAGONAL);
					relax(x, y, x, y + 1, 1.0f);
					relax(x, y, x - 1, y + 1, DIAGONAL);
				}
		}

		// Zhang-Suen thinning (Zhang & Suen 1984, CACM 27), then simple-point removal (Yokoi connectivity number) so the
		// skeleton is 8-connected and one texel thin: every path texel then has exactly two neighbours
		std::vector<uint8_t> thin(padded);
		for (std::size_t p = 0; p < padded; p++)
			thin[p] = padLabel[p] >= 0;
		const auto ring = [&](int x, int y, int (&v)[8]) {
			// N, NE, E, SE, S, SW, W, NW
			const int dx[8] = { 0, 1, 1, 1, 0, -1, -1, -1 }, dy[8] = { 1, 1, 0, -1, -1, -1, 0, 1 };
			const int own = padLabel[static_cast<std::size_t>(y) * m + x];
			for (int k = 0; k < 8; k++) {
				const int qx = x + dx[k], qy = y + dy[k];
				const std::size_t q = static_cast<std::size_t>(qy) * m + qx;
				v[k] = qx >= 0 && qy >= 0 && qx < m && qy < m && thin[q] && padLabel[q] == own;
			}
		};
		for (bool changed = true; changed;) {
			changed = false;
			for (int pass = 0; pass < 2; pass++) {
				std::vector<std::size_t> remove;
				for (int y = 0; y < m; y++)
					for (int x = 0; x < m; x++) {
						const std::size_t p = static_cast<std::size_t>(y) * m + x;
						if (!thin[p])
							continue;
						int v[8];
						ring(x, y, v);
						const int b = std::accumulate(v, v + 8, 0);
						int a = 0;
						for (int k = 0; k < 8; k++)
							a += !v[k] && v[(k + 1) % 8];
						const int north = v[0], east = v[2], south = v[4], west = v[6];
						const bool sides = pass == 0 ? (north * east * south == 0 && east * south * west == 0) : (north * east * west == 0 && north * south * west == 0);
						if (b >= 2 && b <= 6 && a == 1 && sides)
							remove.push_back(p);
					}
				for (const auto p : remove)
					thin[p] = 0;
				changed = changed || !remove.empty();
			}
		}
		for (bool changed = true; changed;) {
			changed = false;
			for (int y = 0; y < m; y++)
				for (int x = 0; x < m; x++) {
					const std::size_t p = static_cast<std::size_t>(y) * m + x;
					if (!thin[p])
						continue;
					int v[8];
					ring(x, y, v);
					if (std::accumulate(v, v + 8, 0) < 2)
						continue;
					// Yokoi's 8-connectivity number over x1..x8 = E, NE, N, NW, W, SW, S, SE
					const int xs[9] = { v[2], v[1], v[0], v[7], v[6], v[5], v[4], v[3], v[2] };
					int connectivity = 0;
					for (int k = 0; k < 8; k += 2)
						connectivity += (1 - xs[k]) - (1 - xs[k]) * (1 - xs[k + 1]) * (1 - xs[(k + 2) % 8]);
					if (connectivity == 1) {
						thin[p] = 0;
						changed = true;
					}
				}
		}

		std::vector<uint8_t> skeleton(texels);
		for (int j = 0; j < n; j++)
			for (int i = 0; i < n; i++)
				skeleton[index(i, j)] = thin[static_cast<std::size_t>(j + PAD) * m + i + PAD];
		const auto bankAt = [&](std::size_t w) { return bank[static_cast<std::size_t>(w / n + PAD) * m + w % n + PAD]; };
		const auto neighbours = [&](std::size_t w, std::size_t (&out)[8]) {
			const int i = static_cast<int>(w % n), j = static_cast<int>(w / n);
			int count = 0;
			for (int dj = -1; dj <= 1; dj++)
				for (int di = -1; di <= 1; di++) {
					if ((di || dj) && inside(i + di, j + dj)) {
						const std::size_t q = index(i + di, j + dj);
						if (skeleton[q] && label[q] == label[w])
							out[count++] = q;
					}
				}
			return count;
		};

		// Prune spurs: bank notches give short branches off the centre line
		for (int pass = 0; pass < 8; pass++) {
			bool pruned = false;
			for (std::size_t w = 0; w < texels; w++) {
				std::size_t around[8];
				if (!skeleton[w] || neighbours(w, around) != 1 || onBorder(static_cast<int>(w % n), static_cast<int>(w / n)))
					continue;
				std::vector<std::size_t> spur{ w };
				std::size_t previous = w, current = around[0];
				int count = 0;
				while ((count = neighbours(current, around)) == 2 && !onBorder(static_cast<int>(current % n), static_cast<int>(current / n))) {
					spur.push_back(current);
					const std::size_t next = around[0] == previous ? around[1] : around[0];
					previous = current;
					current = next;
				}
				if (count >= 3 && static_cast<float>(spur.size()) < SPUR * bankAt(current)) {
					for (const auto s : spur)
						skeleton[s] = 0;
					pruned = true;
				}
			}
			if (!pruned)
				break;
		}

		// Nodes: ends and junction texels, adjacent ones merged
		std::vector<int> nodeOf(texels, -1);
		std::vector<std::vector<std::size_t>> clusters;
		const auto isNodeTexel = [&](std::size_t w) {
			std::size_t around[8];
			return skeleton[w] && (neighbours(w, around) != 2 || onBorder(static_cast<int>(w % n), static_cast<int>(w / n)));
		};
		const auto makeCluster = [&](std::size_t seed) {
			const int id = static_cast<int>(clusters.size());
			clusters.emplace_back(1, seed);
			nodeOf[seed] = id;
			for (std::size_t head = 0; head < clusters[id].size(); head++) {
				std::size_t around[8];
				const int count = neighbours(clusters[id][head], around);
				for (int k = 0; k < count; k++)
					if (nodeOf[around[k]] < 0 && isNodeTexel(around[k])) {
						nodeOf[around[k]] = id;
						clusters[id].push_back(around[k]);
					}
			}
		};
		for (std::size_t w = 0; w < texels; w++)
			if (nodeOf[w] < 0 && isNodeTexel(w))
				makeCluster(w);

		struct Link
		{
			int network = -1;
			std::vector<std::size_t> path;
			std::vector<float> arc;  ///< Texels along the path
			int node[2]{};
			bool forward = true;  ///< Flow runs from path front to back
			std::vector<float> stationArc;
			std::vector<uint32_t> stationTexels;
			std::vector<std::vector<float>> stationBeds;
			std::vector<float> sectionQ;
			double qHat = 0.0, sigma = NO_PRIOR;
			double qOwn = 0.0, sigmaOwn = NO_PRIOR;  ///< From this window's sections alone
			uint32_t texelCount = 0;
			double depthSum = 0.0, conveyanceSum = 0.0;
			float bedSlope = 0.0f;
			uint64_t key = 0;
			float axis[2]{ 1.0f, 0.0f };  ///< Downstream direction
			bool dead = false;            ///< Merged into a neighbour (a sliver): no stations, no unknown
			bool sliver = false;          ///< A whole sliver network: one link along its principal axis
			float sliverWidth = 0.0f;     ///< Its mean width, texels
			bool directed = false;        ///< The flowmap gave its direction
			bool axisForward = true;      ///< `forward` when the axis was set (the reconciliation may flip it later)
			bool axisFromFlow = false;    ///< The axis is the flowmap's mean direction (its flow is coherent over the link)
		};
		std::vector<Link> linkList;
		std::vector<uint8_t> used(texels);
		const auto trace = [&](std::size_t a_start, std::size_t a_first) {
			Link link;
			link.path = { a_start };
			std::size_t previous = a_start, current = a_first;
			while (nodeOf[current] < 0) {
				used[current] = 1;
				link.path.push_back(current);
				std::size_t around[8];
				const int count = neighbours(current, around);
				std::size_t next = current;
				for (int k = 0; k < count; k++)
					if (around[k] != previous && !used[around[k]]) {
						next = around[k];
						break;
					}
				if (next == current)
					break;
				previous = current;
				current = next;
			}
			if (nodeOf[current] < 0)
				return;  // an unterminated walk (cannot happen on a cleaned skeleton)
			link.path.push_back(current);
			// A texel hugging its own cluster is part of that junction, not a link
			if (link.path.size() == 3 && nodeOf[current] == nodeOf[a_start])
				return;
			link.node[0] = nodeOf[a_start];
			link.node[1] = nodeOf[current];
			link.network = label[a_start];
			linkList.push_back(std::move(link));
		};
		for (std::size_t c = 0; c < clusters.size(); c++)
			for (std::size_t k = 0; k < clusters[c].size(); k++) {
				std::size_t around[8];
				const int count = neighbours(clusters[c][k], around);
				for (int a = 0; a < count; a++)
					if (nodeOf[around[a]] < 0 && !used[around[a]])
						trace(clusters[c][k], around[a]);
			}
		// Rings without a junction (an island's shore inside one plane): any texel becomes their node
		for (std::size_t w = 0; w < texels; w++) {
			if (!skeleton[w] || nodeOf[w] >= 0 || used[w])
				continue;
			makeCluster(w);
			std::size_t around[8];
			if (neighbours(w, around) > 0)
				trace(w, around[0]);
		}
		// A network whose skeleton is one cluster: one link through it
		{
			std::vector<uint8_t> linked(clusters.size());
			for (const auto& link : linkList)
				linked[link.node[0]] = linked[link.node[1]] = 1;
			for (std::size_t c = 0; c < clusters.size(); c++) {
				if (linked[c])
					continue;
				Link link;
				link.path = { clusters[c].front() };
				link.node[0] = link.node[1] = static_cast<int>(c);
				link.network = label[clusters[c].front()];
				linkList.push_back(std::move(link));
			}
		}
		for (auto& link : linkList) {
			link.arc.assign(1, 0.0f);
			for (std::size_t k = 1; k < link.path.size(); k++) {
				const bool diagonal = link.path[k] % n != link.path[k - 1] % n && link.path[k] / n != link.path[k - 1] / n;
				link.arc.push_back(link.arc.back() + (diagonal ? 1.41421356f : 1.0f));
			}
			link.key = networks[link.network].key;
		}

		// Each wet texel to its nearest link: multi-source BFS from the skeleton inside the network, so it never crosses a bank
		std::vector<int> sourceLink(texels, -1);
		std::vector<float> sourceArc(texels, 0.0f);
		queue.clear();
		for (std::size_t l = 0; l < linkList.size(); l++)
			for (std::size_t k = 0; k < linkList[l].path.size(); k++) {
				const std::size_t w = linkList[l].path[k];
				if (sourceLink[w] < 0) {
					sourceLink[w] = static_cast<int>(l);
					sourceArc[w] = linkList[l].arc[k];
					queue.push_back(w);
				}
			}
		for (std::size_t head = 0; head < queue.size(); head++) {
			const std::size_t w = queue[head];
			const int i = static_cast<int>(w % n), j = static_cast<int>(w / n);
			const int di[4] = { 1, -1, 0, 0 }, dj[4] = { 0, 0, 1, -1 };
			for (int k = 0; k < 4; k++) {
				if (!inside(i + di[k], j + dj[k]))
					continue;
				const std::size_t q = index(i + di[k], j + dj[k]);
				if (label[q] == label[w] && sourceLink[q] < 0) {
					sourceLink[q] = sourceLink[w];
					sourceArc[q] = sourceArc[w];
					queue.push_back(q);
				}
			}
		}

		// Slivers (swe-physical-v2 B4 risks): water narrower than SLIVER_WIDTH is no channel of its own. A narrow link off a
		// wide one (a bank notch's stub, a thin side strip) joins the widest link it meets; a network that is all sliver joins
		// the channel beside it (within SLIVER_REACH), or else is one link along its principal axis
		{
			std::vector<float> linkWidth(linkList.size());
			std::vector<uint8_t> wideNetwork(networks.size());
			for (std::size_t l = 0; l < linkList.size(); l++) {
				std::vector<float> widths;
				for (const auto w : linkList[l].path)
					widths.push_back(std::max(2.0f * bankAt(w) - 1.0f, 1.0f));
				linkWidth[l] = Median(widths) * SPACING * METRES_PER_UNIT;
				if (linkWidth[l] >= SLIVER_WIDTH)
					wideNetwork[linkList[l].network] = 1;
			}
			const auto reassign = [&](int a_from, int a_to, float a_arc) {
				for (std::size_t w = 0; w < texels; w++)
					if (sourceLink[w] == a_from) {
						sourceLink[w] = a_to;
						sourceArc[w] = a_arc;
					}
				linkList[a_from].dead = true;
			};
			for (std::size_t l = 0; l < linkList.size(); l++) {
				auto& link = linkList[l];
				if (linkWidth[l] >= SLIVER_WIDTH || !wideNetwork[link.network])
					continue;
				int best = -1;
				for (std::size_t o = 0; o < linkList.size(); o++) {
					const auto& other = linkList[o];
					const bool meets = other.node[0] == link.node[0] || other.node[0] == link.node[1] || other.node[1] == link.node[0] || other.node[1] == link.node[1];
					if (o != l && !other.dead && meets && linkWidth[o] >= SLIVER_WIDTH && (best < 0 || linkWidth[o] > linkWidth[best]))
						best = static_cast<int>(o);
				}
				if (best >= 0) {
					const auto& other = linkList[best];
					reassign(static_cast<int>(l), best, other.node[0] == link.node[0] || other.node[0] == link.node[1] ? 0.0f : other.arc.back());
				}
			}

			// A junction left with two links (its stub merged) is no junction: the two become one link
			for (bool joined = true; joined;) {
				joined = false;
				std::vector<std::vector<int>> at(clusters.size());
				for (std::size_t l = 0; l < linkList.size(); l++)
					if (!linkList[l].dead && linkList[l].node[0] != linkList[l].node[1]) {
						at[linkList[l].node[0]].push_back(static_cast<int>(l));
						at[linkList[l].node[1]].push_back(static_cast<int>(l));
					}
				for (std::size_t c = 0; c < clusters.size() && !joined; c++) {
					if (at[c].size() != 2 || at[c][0] == at[c][1])
						continue;
					auto& a = linkList[at[c][0]];
					auto& b = linkList[at[c][1]];
					if (a.network != b.network || std::max(linkWidth[at[c][0]], linkWidth[at[c][1]]) < SLIVER_WIDTH)
						continue;
					// a runs into the junction, b out of it
					const bool flipA = a.node[0] == static_cast<int>(c), flipB = b.node[1] == static_cast<int>(c);
					const float lengthA = a.arc.back(), lengthB = b.arc.back();
					for (std::size_t w = 0; w < texels; w++) {
						if (sourceLink[w] == at[c][0] && flipA)
							sourceArc[w] = lengthA - sourceArc[w];
						else if (sourceLink[w] == at[c][1]) {
							sourceLink[w] = at[c][0];
							sourceArc[w] = lengthA + (flipB ? lengthB - sourceArc[w] : sourceArc[w]);
						}
					}
					if (flipA) {
						std::reverse(a.path.begin(), a.path.end());
						std::swap(a.node[0], a.node[1]);
					}
					if (flipB) {
						std::reverse(b.path.begin(), b.path.end());
						std::swap(b.node[0], b.node[1]);
					}
					a.path.insert(a.path.end(), b.path.begin() + 1, b.path.end());
					a.node[1] = b.node[1];
					a.arc.assign(1, 0.0f);
					for (std::size_t k = 1; k < a.path.size(); k++) {
						const bool diagonal = a.path[k] % n != a.path[k - 1] % n && a.path[k] / n != a.path[k - 1] / n;
						a.arc.push_back(a.arc.back() + (diagonal ? 1.41421356f : 1.0f));
					}
					linkWidth[at[c][0]] = std::max(linkWidth[at[c][0]], linkWidth[at[c][1]]);
					b.dead = true;
					joined = true;
				}
			}

			// Channels' reach over any texel, for the sliver networks beside them
			std::vector<int> nearLink(texels, -1), nearStep(texels, -1);
			std::vector<float> nearArc(texels, 0.0f);
			queue.clear();
			for (std::size_t w = 0; w < texels; w++)
				if (sourceLink[w] >= 0 && wideNetwork[linkList[sourceLink[w]].network]) {
					nearLink[w] = sourceLink[w];
					nearArc[w] = sourceArc[w];
					nearStep[w] = 0;
					queue.push_back(w);
				}
			for (std::size_t head = 0; head < queue.size(); head++) {
				const std::size_t w = queue[head];
				if (nearStep[w] >= SLIVER_REACH)
					continue;
				const int i = static_cast<int>(w % n), j = static_cast<int>(w / n);
				const int di[4] = { 1, -1, 0, 0 }, dj[4] = { 0, 0, 1, -1 };
				for (int k = 0; k < 4; k++) {
					if (!inside(i + di[k], j + dj[k]))
						continue;
					const std::size_t q = index(i + di[k], j + dj[k]);
					if (nearStep[q] < 0) {
						nearLink[q] = nearLink[w];
						nearArc[q] = nearArc[w];
						nearStep[q] = nearStep[w] + 1;
						queue.push_back(q);
					}
				}
			}
			for (std::size_t k = 0; k < networks.size(); k++) {
				if (!isRiver(static_cast<int>(k)) || wideNetwork[k])
					continue;
				std::size_t count = 0, reached = 0;
				double cx = 0, cy = 0;
				for (std::size_t w = 0; w < texels; w++)
					if (net[w] == static_cast<int>(k)) {
						count++;
						reached += nearLink[w] >= 0;
						cx += static_cast<double>(w % n);
						cy += static_cast<double>(w / n);
					}
				int longest = -1;
				for (std::size_t l = 0; l < linkList.size(); l++)
					if (linkList[l].network == static_cast<int>(k) && !linkList[l].dead && (longest < 0 || linkList[l].arc.back() > linkList[longest].arc.back()))
						longest = static_cast<int>(l);
				if (2 * reached >= count) {
					networks[k].merged = true;
					for (std::size_t w = 0; w < texels; w++)
						if (net[w] == static_cast<int>(k)) {
							sourceLink[w] = nearLink[w];
							sourceArc[w] = nearArc[w];
						}
					for (auto& link : linkList)
						if (link.network == static_cast<int>(k))
							link.dead = true;
					continue;
				}
				if (longest < 0)
					continue;
				// One link along the principal axis of its texels (its covariance's major eigenvector)
				cx /= static_cast<double>(count);
				cy /= static_cast<double>(count);
				double sxx = 0, syy = 0, sxy = 0;
				for (std::size_t w = 0; w < texels; w++)
					if (net[w] == static_cast<int>(k)) {
						const double dx = static_cast<double>(w % n) - cx, dy = static_cast<double>(w / n) - cy;
						sxx += dx * dx;
						syy += dy * dy;
						sxy += dx * dy;
					}
				const double angle = 0.5 * std::atan2(2.0 * sxy, sxx - syy);
				double ex = std::cos(angle), ey = std::sin(angle);
				auto& link = linkList[longest];
				const double chordX = static_cast<double>(link.path.back() % n) - static_cast<double>(link.path.front() % n);
				const double chordY = static_cast<double>(link.path.back() / n) - static_cast<double>(link.path.front() / n);
				if (ex * chordX + ey * chordY < 0.0) {
					ex = -ex;
					ey = -ey;
				}
				double lo = 1e30, hi = -1e30;
				for (std::size_t w = 0; w < texels; w++)
					if (net[w] == static_cast<int>(k)) {
						const double t = (static_cast<double>(w % n) - cx) * ex + (static_cast<double>(w / n) - cy) * ey;
						lo = std::min(lo, t);
						hi = std::max(hi, t);
					}
				link.sliver = true;
				link.axis[0] = static_cast<float>(ex);
				link.axis[1] = static_cast<float>(ey);
				std::size_t wetCount = 0;
				for (std::size_t w = 0; w < texels; w++)
					if (net[w] == static_cast<int>(k)) {
						sourceLink[w] = longest;
						sourceArc[w] = 0.5f * link.arc.back();
						wetCount += wet[w];
					}
				link.sliverWidth = static_cast<float>(wetCount) / static_cast<float>(hi - lo + 1.0);
				for (std::size_t l = 0; l < linkList.size(); l++)
					if (linkList[l].network == static_cast<int>(k) && static_cast<int>(l) != longest)
						linkList[l].dead = true;
			}
		}
		for (auto& link : linkList)
			if (link.dead) {
				stats.mergedLinks++;
			} else if (link.sliver)
				stats.sliverLinks++;

		// 3. Sections every width along each link, perpendicular to the flowmap's direction (the skeleton's without one)
		const auto position = [](const Link& a_link, float a_arc, int a_n, float& a_x, float& a_y) {
			const auto& arc = a_link.arc;
			const std::size_t k = std::min<std::size_t>(std::upper_bound(arc.begin(), arc.end(), a_arc) - arc.begin(), arc.size() - 1);
			const std::size_t k0 = k > 0 ? k - 1 : 0;
			const float span = arc[k] - arc[k0];
			const float t = span > 0.0f ? std::clamp((a_arc - arc[k0]) / span, 0.0f, 1.0f) : 0.0f;
			a_x = static_cast<float>(a_link.path[k0] % a_n) * (1.0f - t) + static_cast<float>(a_link.path[k] % a_n) * t;
			a_y = static_cast<float>(a_link.path[k0] / a_n) * (1.0f - t) + static_cast<float>(a_link.path[k] / a_n) * t;
		};
		// The skeleton's unit tangent at an arc (a sliver: its principal axis)
		const auto tangent = [&](const Link& a_link, float a_arc, float& a_tx, float& a_ty) {
			if (a_link.sliver) {
				a_tx = a_link.axis[0];
				a_ty = a_link.axis[1];
				return;
			}
			float x0, y0, x1, y1;
			position(a_link, std::max(a_arc - 2.0f, 0.0f), n, x0, y0);
			position(a_link, std::min(a_arc + 2.0f, a_link.arc.back()), n, x1, y1);
			const float norm = std::hypot(x1 - x0, y1 - y0);
			a_tx = norm > 0.0f ? (x1 - x0) / norm : 1.0f;
			a_ty = norm > 0.0f ? (y1 - y0) / norm : 0.0f;
		};
		std::vector<int> junctionDegree(clusters.size());
		for (const auto& link : linkList) {
			if (link.dead)
				continue;
			junctionDegree[link.node[0]]++;
			junctionDegree[link.node[1]]++;
		}
		std::vector<double> residuals;
		for (std::size_t l = 0; l < linkList.size(); l++) {
			auto& link = linkList[l];
			if (link.dead)
				continue;
			const float length = link.arc.back();
			if (link.sliver) {
				// One section: its mean width
				link.stationArc.assign(1, 0.5f * length);
				link.stationTexels.assign(1, 0);
				link.stationBeds.resize(1);
				const float w = link.sliverWidth * SPACING * METRES_PER_UNIT / LACEY;
				link.sectionQ.assign(1, w * w);
				link.qHat = link.qOwn = w * w;
				continue;
			}
			// A section inside a confluence reads the joined width: none within the junction's distance to the bank
			const float clearStart = junctionDegree[link.node[0]] >= 3 ? bankAt(link.path.front()) : 0.0f;
			const float clearEnd = junctionDegree[link.node[1]] >= 3 ? length - bankAt(link.path.back()) : length;
			// Returns the section's Lacey discharge (0: cut by the window) and its width in texels
			const auto section = [&](float a_arc, float& a_width) {
				float cx, cy, x0, y0, x1, y1;
				position(link, a_arc, n, cx, cy);
				const std::size_t nearest = link.path[std::min<std::size_t>(std::lower_bound(link.arc.begin(), link.arc.end(), a_arc) - link.arc.begin(), link.path.size() - 1)];
				const float halfWidth = bankAt(nearest);
				const float reach = std::max(2.0f, halfWidth);
				position(link, std::max(a_arc - reach, 0.0f), n, x0, y0);
				position(link, std::min(a_arc + reach, length), n, x1, y1);
				float tx = x1 - x0, ty = y1 - y0;
				// The flowmap's direction where it has one (it agrees with the flow; the skeleton bends at bank notches)
				float fx = 0.0f, fy = 0.0f;
				for (int dj = -1; dj <= 1; dj++)
					for (int di = -1; di <= 1; di++) {
						const int i = static_cast<int>(std::lround(cx)) + di, j = static_cast<int>(std::lround(cy)) + dj;
						if (inside(i, j) && sourceLink[index(i, j)] == static_cast<int>(l)) {
							fx += flowX[index(i, j)];
							fy += flowY[index(i, j)];
						}
					}
				if (fx * fx + fy * fy > 1e-6f) {
					tx = fx;
					ty = fy;
				}
				const float norm = std::hypot(tx, ty);
				if (norm > 0.0f) {
					tx /= norm;
					ty /= norm;
				} else {
					tx = 1.0f;
					ty = 0.0f;
				}
				const int extent = static_cast<int>(std::ceil(2.0f * halfWidth + 3.0f));
				std::vector<uint8_t> samples(2 * extent + 1);
				std::vector<uint8_t> cut(2 * extent + 1);
				for (int s = -extent; s <= extent; s++) {
					const int i = static_cast<int>(std::lround(cx - ty * s)), j = static_cast<int>(std::lround(cy + tx * s));
					if (!inside(i, j)) {
						cut[s + extent] = 1;
						continue;
					}
					const std::size_t w = index(i, j);
					samples[s + extent] = wet[w] && sourceLink[w] == static_cast<int>(l);
				}
				float widest = 0.0f;
				const float q = SectionDischarge(samples, SPACING, &widest);
				a_width = widest > 0.0f ? widest / SPACING : std::max(2.0f * halfWidth - 1.0f, 1.0f);
				const auto first = std::find(samples.begin(), samples.end(), 1);
				const auto last = std::find(samples.rbegin(), samples.rend(), 1);
				if (first == samples.end())
					return 0.0f;
				const auto lo = std::max<std::ptrdiff_t>(first - samples.begin() - 1, 0);
				const auto hi = std::min<std::ptrdiff_t>(samples.rend() - last, static_cast<std::ptrdiff_t>(samples.size()) - 1);
				for (auto s = lo; s <= hi; s++)
					if (cut[s])
						return 0.0f;
				return q;
			};
			float width = 0.0f;
			section(0.0f, width);
			if (length >= width) {
				for (float a = 0.5f * width; a <= length;) {
					const float q = section(a, width);
					link.stationArc.push_back(a);
					if (q > 0.0f && a >= clearStart && a <= clearEnd)
						link.sectionQ.push_back(q);
					a += std::max(width, 1.0f);
				}
			}
			if (link.stationArc.empty())
				link.stationArc.push_back(0.5f * length);
			link.stationTexels.assign(link.stationArc.size(), 0);
			link.stationBeds.resize(link.stationArc.size());
			if (!link.sectionQ.empty()) {
				std::vector<double> logs;
				for (const float q : link.sectionQ)
					logs.push_back(std::log(q));
				const double median = Median(logs);
				link.qHat = link.qOwn = std::exp(median);
				if (logs.size() >= MIN_LINK_SECTIONS)
					for (const double v : logs)
						residuals.push_back(v - median);
			}
		}

		// Station of every wet texel, and the link's area, depth and bed per station
		std::vector<int> stationOf(texels, -1);
		for (std::size_t w = 0; w < texels; w++) {
			if (!wet[w] || sourceLink[w] < 0)
				continue;
			auto& link = linkList[sourceLink[w]];
			const auto& arcs = link.stationArc;
			std::size_t s = std::lower_bound(arcs.begin(), arcs.end(), sourceArc[w]) - arcs.begin();
			if (s == arcs.size() || (s > 0 && sourceArc[w] - arcs[s - 1] < arcs[s] - sourceArc[w]))
				s = s > 0 ? s - 1 : 0;
			stationOf[w] = static_cast<int>(s);
			link.stationTexels[s]++;
			link.stationBeds[s].push_back(bed[w]);
			link.texelCount++;
			const double depth = (level[w] - bed[w]) * METRES_PER_UNIT;
			link.depthSum += depth;
			link.conveyanceSum += std::pow(depth, 5.0 / 3.0);
		}

		stats.pooledSections = static_cast<uint32_t>(residuals.size());
		double sSec = S_SEC_DEFAULT;
		if (residuals.size() >= MIN_POOLED) {
			const double centre = Median(residuals);
			for (auto& r : residuals)
				r = std::abs(r - centre);
			if (const double measured = 1.4826 * Median(residuals); measured > 0.0)
				sSec = measured;  // Identical sections (a uniform channel) measure no scatter: the default stands
		}
		stats.sSec = static_cast<float>(sSec);

		// Direction from the flowmap: the along-link part of its flow over the link's texels. Where that is weak (a still pool,
		// no flowmap), from the thalweg (the vanilla planes are flat): lower-quartile bed per station against the arc
		std::vector<double> along(linkList.size()), flowSpeed(linkList.size()), meanX(linkList.size()), meanY(linkList.size());
		for (std::size_t w = 0; w < texels; w++) {
			if (!wet[w] || sourceLink[w] < 0)
				continue;
			const auto l = static_cast<std::size_t>(sourceLink[w]);
			float tx, ty;
			tangent(linkList[l], sourceArc[w], tx, ty);
			along[l] += flowX[w] * tx + flowY[w] * ty;
			flowSpeed[l] += std::hypot(flowX[w], flowY[w]);
			meanX[l] += flowX[w];
			meanY[l] += flowY[w];
		}
		for (auto& link : linkList) {
			if (link.dead)
				continue;
			link.sigmaOwn = link.sectionQ.empty() ? NO_PRIOR : sSec / std::sqrt(static_cast<double>(link.sectionQ.size()));
			double sx = 0, sy = 0, sxx = 0, sxy = 0, count = 0;
			const auto add = [&](double x, double y) {
				sx += x;
				sy += y;
				sxx += x * x;
				sxy += x * y;
				count += 1;
			};
			for (std::size_t s = 0; s < link.stationArc.size(); s++) {
				auto beds = link.stationBeds[s];
				if (beds.empty())
					continue;
				const std::size_t quartile = beds.size() / 4;
				std::nth_element(beds.begin(), beds.begin() + quartile, beds.end());
				add(link.stationArc[s], beds[quartile]);
			}
			if (count < 2) {
				sx = sy = sxx = sxy = count = 0;
				for (std::size_t w = 0; w < texels; w++)
					if (wet[w] && sourceLink[w] >= 0 && &linkList[sourceLink[w]] == &link)
						add(sourceArc[w], bed[w]);
			}
			const double denominator = count * sxx - sx * sx;
			const double rise = count >= 2 && denominator > 1e-9 ? (count * sxy - sx * sy) / denominator : 0.0;
			link.bedSlope = static_cast<float>(-rise / SPACING);
			const std::size_t l = &link - linkList.data();
			const bool directed = flowSpeed[l] > 0.0 && std::abs(along[l]) >= FLOW_DIRECTED * flowSpeed[l];
			link.forward = directed ? along[l] > 0.0 : link.bedSlope >= 0.0f;
			link.directed = directed;
			link.axisForward = link.forward;
			stats.flowDirected += directed;
			// The axis is the flowmap's mean direction wherever that is coherent, even across a skeleton that runs athwart
			// the flow (a short wide link): Forces falls back on it only where the flowmap has no direction
			const double flowNorm = std::hypot(meanX[l], meanY[l]);
			link.axisFromFlow = flowSpeed[l] > 0.0 && flowNorm >= FLOW_DIRECTED * flowSpeed[l];
			if (link.axisFromFlow) {
				link.axis[0] = static_cast<float>(meanX[l] / flowNorm);
				link.axis[1] = static_cast<float>(meanY[l] / flowNorm);
			} else {
				float tx = 1.0f, ty = 0.0f;
				if (!link.sliver) {
					const float dx = static_cast<float>(static_cast<int>(link.path.back() % n) - static_cast<int>(link.path.front() % n));
					const float dy = static_cast<float>(static_cast<int>(link.path.back() / n) - static_cast<int>(link.path.front() / n));
					const float norm = std::hypot(dx, dy);
					tx = norm > 0.0f ? dx / norm : 1.0f;
					ty = norm > 0.0f ? dy / norm : 0.0f;
				} else {
					tx = link.axis[0];
					ty = link.axis[1];
				}
				link.axis[0] = link.forward ? tx : -tx;
				link.axis[1] = link.forward ? ty : -ty;
			}
		}

		// 4. Graph: skeleton clusters, then one node per lake
		const int clusterCount = static_cast<int>(clusters.size());
		int nodeCount = clusterCount;
		for (std::size_t k = 0; k < networks.size(); k++)
			if (!networks[k].river && !networks[k].still)
				networks[k].lakeNode = nodeCount++;
		std::vector<uint8_t> open(nodeCount), attached(nodeCount);
		std::vector<int> degree(nodeCount);
		for (int c = 0; c < clusterCount; c++)
			for (const auto w : clusters[c]) {
				const int i = static_cast<int>(w % n), j = static_cast<int>(w / n);
				for (int dj = -2; dj <= 2 && !open[c]; dj++)
					for (int di = -2; di <= 2; di++)
						if (!inside(i + di, j + dj) || !land[index(i + di, j + dj)])
							open[c] = 1;  // the window's or the landscape data's edge: flow passes unseen
			}
		for (const auto& link : linkList) {
			if (link.dead)
				continue;
			degree[link.node[0]]++;
			degree[link.node[1]]++;
		}
		const auto nearestEnd = [&](int a_link, std::size_t a_texel) {
			const auto& link = linkList[a_link];
			const auto distance = [&](std::size_t a, std::size_t b) {
				const double dx = static_cast<double>(a % n) - static_cast<double>(b % n), dy = static_cast<double>(a / n) - static_cast<double>(b / n);
				return dx * dx + dy * dy;
			};
			return distance(link.path.front(), a_texel) <= distance(link.path.back(), a_texel) ? link.node[0] : link.node[1];
		};
		const auto nodeAt = [&](std::size_t a_texel) {
			const int k = net[a_texel];
			if (k < 0 || networks[k].still)
				return -1;
			if (!networks[k].river)
				return networks[k].lakeNode;
			return sourceLink[a_texel] >= 0 ? nearestEnd(sourceLink[a_texel], a_texel) : -1;
		};

		// Cache read: a link partly out of view keeps the better estimate from when it was whole (median over its tiles)
		for (auto& link : linkList) {
			link.qHat = link.sectionQ.empty() ? 1.0 : link.qHat;
			link.sigma = link.sigmaOwn;
			std::vector<std::pair<double, double>> hits;
			for (const auto w : link.path)
				if (const auto it = cache.find(TileKey(link.key, ox + static_cast<int32_t>(w % n), oy + static_cast<int32_t>(w / n))); it != cache.end())
					hits.emplace_back(std::log(it->second.q), it->second.sigma);
			if (hits.empty())
				continue;
			std::sort(hits.begin(), hits.end());
			// The better estimate wins outright: merging would count the sections both views share twice
			const auto [cachedLog, cachedSigma] = hits[hits.size() / 2];
			if (cachedSigma < link.sigma) {
				link.qHat = std::exp(cachedLog);
				link.sigma = cachedSigma;
			}
		}

		std::vector<Column> columns;
		for (std::size_t l = 0; l < linkList.size(); l++) {
			const auto& link = linkList[l];
			Column column{ .qHat = link.qHat, .sigma = link.sigma, .link = static_cast<int>(l), .positive = link.directed };
			if (!link.dead)
				column.entries = { { link.node[link.forward ? 0 : 1], -1.0 }, { link.node[link.forward ? 1 : 0], 1.0 } };
			columns.push_back(std::move(column));
		}

		// Falls: one unknown per group of falls whose brinks sit on one link, no prior, split by width-rule shares
		struct FallPlace
		{
			int group = -1;  ///< Column index
			double share = 0.0;
			int brinkLink = -1;
			int32_t landing[2]{};
		};
		std::vector<FallPlace> fallPlaces(a_falls.size());
		std::vector<std::size_t> loneLandings;  ///< SPRING_FROM_LINKS: falls whose column waits for every link, fall and contact
		{
			const auto findWater = [&](const float (&a_pos)[2], float a_level) -> std::ptrdiff_t {
				const int ci = static_cast<int>(std::lround(a_pos[0] / SPACING)) - ox, cj = static_cast<int>(std::lround(a_pos[1] / SPACING)) - oy;
				std::ptrdiff_t best = -1;
				int bestDistance = std::numeric_limits<int>::max();
				for (int dj = -FALL_SNAP; dj <= FALL_SNAP; dj++)
					for (int di = -FALL_SNAP; di <= FALL_SNAP; di++) {
						if (!inside(ci + di, cj + dj))
							continue;
						const std::size_t w = index(ci + di, cj + dj);
						if (wet[w] && nodeAt(w) >= 0 && std::abs(level[w] - a_level) <= FALL_LEVEL_MATCH && di * di + dj * dj < bestDistance) {
							bestDistance = di * di + dj * dj;
							best = static_cast<std::ptrdiff_t>(w);
						}
					}
				return best;
			};
			std::unordered_map<int, int> groupOfBrink;
			std::unordered_map<int, double> shareSum;
			for (std::size_t f = 0; f < a_falls.size(); f++) {
				const auto& fall = a_falls[f];
				const std::ptrdiff_t brink = fall.hasBrink ? findWater(fall.brink, fall.brinkLevel) : -1;
				const std::ptrdiff_t landing = fall.hasLanding ? findWater(fall.landing, fall.landingLevel) : -1;
				auto& place = fallPlaces[f];
				if (landing >= 0) {
					place.landing[0] = ox + static_cast<int32_t>(landing % n);
					place.landing[1] = oy + static_cast<int32_t>(landing / n);
				}
				if (brink >= 0) {
					const int brinkNode = nodeAt(brink);
					const int groupKey = sourceLink[brink] >= 0 && networks[net[brink]].river ? sourceLink[brink] : static_cast<int>(linkList.size()) + brinkNode;
					auto [it, fresh] = groupOfBrink.try_emplace(groupKey, static_cast<int>(columns.size()));
					if (fresh)
						columns.push_back({});
					place.group = it->second;
					place.brinkLink = networks[net[brink]].river ? sourceLink[brink] : -1;
					place.share = static_cast<double>(fall.halfWidth) * fall.halfWidth;  // ∝ the width rule's Q̂ at 2·HalfWidth
					shareSum[place.group] += place.share;
					columns[place.group].entries.emplace_back(brinkNode, -place.share);
					attached[brinkNode] = 1;
					if (landing >= 0) {
						columns[place.group].entries.emplace_back(nodeAt(landing), place.share);
						attached[nodeAt(landing)] = 1;
					}
				} else if (landing >= 0) {
					// A lone landing is a boundary inflow: what it carried while its brink was loaded (cached), else the width rule
					// at its width, held. It never takes up a node's balance (a wide pool's reach estimate is no measure of its
					// inflow), and alone on a link's end it adds no row: that pool's own outlet settles it
					Column column;
					column.entries = { { nodeAt(landing), 1.0 } };
					if constexpr (SPRING_FROM_LINKS)
						loneLandings.push_back(f);
					else {
						const double w = 2.0 * fall.halfWidth * METRES_PER_UNIT / LACEY;
						column.qHat = w * w;
						column.sigma = INFLOW_SIGMA;
						if (const auto it = cache.find(LANDING_TAG ^ TileKey(0, place.landing[0], place.landing[1])); it != cache.end())
							column.qHat = it->second.q;
					}
					place.group = static_cast<int>(columns.size());
					place.share = 1.0;
					columns.push_back(std::move(column));
				}
			}
			for (auto& place : fallPlaces)
				if (place.group >= 0 && shareSum.count(place.group))
					place.share /= shareSum[place.group];
			for (const auto& [group, total] : shareSum)
				for (auto& entry : columns[group].entries)
					entry.second /= total;
		}

		// Inter-plane contacts: wet-to-wet adjacency of two networks, an unknown from the upper's node to the lower's
		{
			std::unordered_set<uint64_t> seen;
			for (int j = 0; j < n; j++)
				for (int i = 0; i < n; i++) {
					const std::size_t w = index(i, j);
					for (int k = 0; k < 2; k++) {
						if (!inside(i + 1 - k, j + k))
							continue;
						const std::size_t q = index(i + 1 - k, j + k);
						if (net[w] < 0 || net[q] < 0 || net[w] == net[q] || networks[net[w]].merged || networks[net[q]].merged || nodeAt(w) < 0 || nodeAt(q) < 0)
							continue;
						const auto pair = (static_cast<uint64_t>(std::min(net[w], net[q])) << 32) | static_cast<uint32_t>(std::max(net[w], net[q]));
						if (!seen.insert(pair).second)
							continue;
						const std::size_t upper = level[w] >= level[q] ? w : q, lower = upper == w ? q : w;
						Column column;
						column.entries = { { nodeAt(upper), -1.0 }, { nodeAt(lower), 1.0 } };
						attached[nodeAt(upper)] = attached[nodeAt(lower)] = 1;
						columns.push_back(std::move(column));
					}
				}
		}

		// A lone landing pours the smaller of its own sheet's width rule and the flow leaving its node: the river-link estimates
		// of the first links downstream (parallel branches summed, slivers and links with no section left out), with the
		// σ of the largest, so the reconciliation still weighs it against the other inflows. The sheet alone says nothing of the
		// river it feeds (a wide pool's estimate gave a 5 m falls 18 m³/s), the river alone gives a wide falls a trickle through
		// a stub. None downstream: it pours nothing
		springPicks.clear();
		if (!loneLandings.empty()) {
			std::vector<std::vector<std::size_t>> leaving(nodeCount);
			for (std::size_t c = 0; c < columns.size(); c++)
				for (const auto& [node, coefficient] : columns[c].entries)
					if (coefficient < 0.0)
						leaving[node].push_back(c);
			for (const auto f : loneLandings) {
				auto& column = columns[fallPlaces[f].group];
				std::vector<uint8_t> seen(nodeCount);
				std::vector<int> frontier{ column.entries[0].first };
				seen[frontier[0]] = 1;
				SpringPick pick{ .fall = static_cast<uint32_t>(f) };
				double largest = 0.0, pickSigma = NO_PRIOR;
				// Generation by generation: the first links met on the chain (through falls and contacts, which are not links)
				while (!frontier.empty() && pick.links.empty()) {
					std::vector<int> next;
					for (const int node : frontier)
						for (const auto c : leaving[node]) {
							const auto& col = columns[c];
							if (col.link >= 0 && !linkList[col.link].sliver && !linkList[col.link].dead && col.sigma < 0.5 * NO_PRIOR) {
								pick.links.push_back(static_cast<uint32_t>(col.link));
								pick.flow += col.qHat;
								if (col.qHat > largest) {
									largest = col.qHat;
									pickSigma = col.sigma;
									const auto w = linkList[col.link].path.empty() ? std::size_t(0) : linkList[col.link].path.front();
									pick.at[0] = static_cast<float>(ox + static_cast<int32_t>(w % n)) * SPACING;
									pick.at[1] = static_cast<float>(oy + static_cast<int32_t>(w / n)) * SPACING;
								}
								continue;
							}
							for (const auto& [to, coefficient] : col.entries)
								if (coefficient > 0.0 && !seen[to]) {
									seen[to] = 1;
									next.push_back(to);
								}
						}
					frontier = std::move(next);
				}
				if (!pick.links.empty()) {
					const double sheet = std::pow(2.0 * a_falls[f].halfWidth * METRES_PER_UNIT / LACEY, 2.0);
					pick.sheet = sheet;
					column.qHat = std::min(sheet, pick.flow);
					column.sigma = pick.flow > sheet ? INFLOW_SIGMA : pickSigma;
					springPicks.push_back(std::move(pick));
				} else {
					column.entries.clear();
					fallPlaces[f].group = -1;
					stats.dryLandings++;
				}
			}
		}

		// 5. Reconcile: a row per node that conserves mass (not open, not a lake, a junction or with something attached)
		std::vector<int> rowOfNode(nodeCount, -1);
		std::size_t rows = 0;
		for (int node = 0; node < clusterCount; node++)
			if (!open[node] && (degree[node] >= 2 || attached[node]))
				rowOfNode[node] = static_cast<int>(rows++);
		std::vector<double> q;
		for (int round = 0; round < 3; round++) {
			stats.iterations = static_cast<uint32_t>(Reconcile(columns, rowOfNode, rows, q));
			bool flipped = false;
			for (auto& column : columns)
				if (column.link >= 0 && q[&column - columns.data()] < 0.0) {
					// A still pool link's direction comes from the reconciliation
					auto& link = linkList[column.link];
					link.forward = !link.forward;
					for (auto& entry : column.entries)
						entry.second = -entry.second;
					stats.flips++;
					flipped = true;
				}
			if (!flipped)
				break;
		}
		{
			double worst = 0.0, largest = 1e-12;
			std::vector<double> balance(rows, 0.0);
			for (std::size_t c = 0; c < columns.size(); c++) {
				largest = std::max(largest, std::abs(q[c]));
				for (const auto& [node, coefficient] : columns[c].entries)
					if (rowOfNode[node] >= 0)
						balance[rowOfNode[node]] += coefficient * q[c];
			}
			for (const double b : balance)
				worst = std::max(worst, std::abs(b));
			stats.massResidual = worst / largest;
		}

		// A link far under its estimate is a direction error: that network falls back to topological propagation
		// (sources take Q̂, downstream links the sum of what flows in, split by Q̂ at a fork)
		for (std::size_t k = 0; k < networks.size(); k++) {
			bool suspect = false;
			for (std::size_t l = 0; l < linkList.size(); l++)
				suspect = suspect || (linkList[l].network == static_cast<int>(k) && !linkList[l].sectionQ.empty() && q[l] < 0.1 * linkList[l].qHat);
			if (!suspect)
				continue;
			stats.fallbacks++;
			std::vector<int> pending(nodeCount, 0);
			std::vector<double> inflow(nodeCount, 0.0), outShare(nodeCount, 0.0);
			std::vector<std::size_t> members;
			for (std::size_t l = 0; l < linkList.size(); l++)
				if (linkList[l].network == static_cast<int>(k) && !linkList[l].dead) {
					members.push_back(l);
					const auto& link = linkList[l];
					pending[link.node[link.forward ? 1 : 0]]++;
					outShare[link.node[link.forward ? 0 : 1]] += link.qHat;
				}
			std::vector<uint8_t> done(linkList.size());
			for (bool progress = true; progress;) {
				progress = false;
				for (const auto l : members) {
					const auto& link = linkList[l];
					const int from = link.node[link.forward ? 0 : 1], to = link.node[link.forward ? 1 : 0];
					if (done[l] || pending[from] > 0)
						continue;
					q[l] = inflow[from] > 0.0 ? inflow[from] * link.qHat / outShare[from] : link.qHat;
					inflow[to] += q[l];
					pending[to]--;
					done[l] = 1;
					progress = true;
				}
			}
			for (const auto l : members)
				if (!done[l])
					q[l] = linkList[l].qHat;  // inside a loop the propagation cannot order
		}
		{
			std::vector<uint8_t> hasIncoming(nodeCount, 0);
			for (const auto& link : linkList) {
				if (!link.dead)
					hasIncoming[link.node[link.forward ? 1 : 0]] = 1;
			}
			for (const auto& link : linkList) {
				if (link.dead || link.network < 0)
					continue;
				const int from = link.node[link.forward ? 0 : 1];
				if (from >= 0 && open[from] && !hasIncoming[from])
					networks[link.network].openUpstream = true;
			}
		}

		// Discharge of each fall, and the cache: a tile keeps the smallest-σ estimate seen. Links store their own sections'
		// estimate, not the reconciled Q, so a cached value read back is not reconciled a second time
		fallDischarge.assign(a_falls.size(), 0.0f);
		for (std::size_t f = 0; f < a_falls.size(); f++) {
			const auto& place = fallPlaces[f];
			if (place.group < 0)
				continue;
			fallDischarge[f] = static_cast<float>(std::abs(q[place.group]) * place.share);
			if (std::find(loneLandings.begin(), loneLandings.end(), f) != loneLandings.end()) {
				const float sheetQ = static_cast<float>(std::pow(2.0 * a_falls[f].halfWidth * METRES_PER_UNIT / LACEY, 2.0));
				fallDischarge[f] = std::min(fallDischarge[f], sheetQ);
			}
			if (place.brinkLink >= 0 && a_falls[f].hasLanding) {
				auto& cached = cache[LANDING_TAG ^ TileKey(0, place.landing[0], place.landing[1])];
				const float sigma = static_cast<float>(linkList[place.brinkLink].sigmaOwn);
				if (cached.sigma == 0.0f || sigma < cached.sigma)
					cached = { fallDischarge[f], sigma };
			}
		}
		for (std::size_t l = 0; l < linkList.size(); l++) {
			const auto& link = linkList[l];
			if (link.sectionQ.empty())
				continue;
			for (const auto w : link.path) {
				auto& cached = cache[TileKey(link.key, ox + static_cast<int32_t>(w % n), oy + static_cast<int32_t>(w / n))];
				if (cached.sigma == 0.0f || link.sigmaOwn < cached.sigma)
					cached = { static_cast<float>(link.qOwn), static_cast<float>(link.sigmaOwn) };
			}
		}

		// Reaches nearest the window centre first; index 0 is still water, which also takes any overflow
		const auto previousReaches = reaches;
		auto previousTiles = std::move(tileReach);
		tileReach.clear();
		reaches.assign(1, WaterReach{});
		targets.assign(1, 0.0f);
		easeTime.assign(1, 0.0f);
		reachNetwork.assign(1, -1);
		supplyLandings.clear();
		supplyByFalls.clear();
		for (const auto& network : networks) {
			const bool fallsFed = network.byFalls || (!network.landings.empty() && !network.openUpstream);
			supplyLandings.push_back(fallsFed ? network.landings : std::vector<uint32_t>{});
			supplyByFalls.push_back(network.byFalls ? 1 : 0);
		}
		stations.assign(1, WaterStation{});
		links.clear();

		struct Entry
		{
			double distance;
			int link;  ///< Or −1 for a lake
			int network;
		};
		std::vector<Entry> order;
		const auto centreDistance = [&](std::size_t w) {
			const double dx = static_cast<double>(w % n) - 0.5 * n, dy = static_cast<double>(w / n) - 0.5 * n;
			return dx * dx + dy * dy;
		};
		for (std::size_t l = 0; l < linkList.size(); l++)
			if (!linkList[l].dead)
				order.push_back({ centreDistance(linkList[l].path[linkList[l].path.size() / 2]), static_cast<int>(l), linkList[l].network });
		{
			std::vector<std::size_t> firstTexel(networks.size(), texels);
			for (std::size_t w = 0; w < texels; w++)
				if (net[w] >= 0 && firstTexel[net[w]] == texels)
					firstTexel[net[w]] = w;
			for (std::size_t k = 0; k < networks.size(); k++)
				if (networks[k].lakeNode >= 0)
					order.push_back({ centreDistance(firstTexel[k]), -1, static_cast<int>(k) });
		}
		std::stable_sort(order.begin(), order.end(), [](const Entry& a, const Entry& b) { return a.distance < b.distance; });

		std::vector<int> reachOfLink(linkList.size(), 0);
		std::vector<uint32_t> firstStation(linkList.size(), 0);
		std::vector<uint32_t> lakeStation(networks.size(), 0);
		const double unitMetres = SPACING * METRES_PER_UNIT;
		for (const auto& entry : order) {
			if (reaches.size() >= MAX_REACHES) {
				stats.droppedReaches++;
				continue;
			}
			const auto r = static_cast<uint32_t>(reaches.size());
			WaterReach reach;
			LinkInfo info;
			info.reach = r;
			if (entry.link < 0) {
				const auto& network = networks[entry.network];
				double outlet = 0.0;
				for (std::size_t c = 0; c < columns.size(); c++)
					for (const auto& [node, coefficient] : columns[c].entries)
						if (node == network.lakeNode)
							outlet += coefficient * q[c];
				reach.kind = 1;
				reach.outletRate = static_cast<float>(outlet);
				info.kind = 1;
				info.q = reach.outletRate;
				info.stations = 1;
				if (stations.size() < MAX_STATIONS) {
					lakeStation[entry.network] = static_cast<uint32_t>(stations.size());
					stations.push_back({ .reach = r, .length = 1.0f, .neighbours = static_cast<uint32_t>(stations.size()) * 0x10001u, .mapTexels = static_cast<float>(network.size) });
				} else
					stats.droppedStations++;
				reaches.push_back(reach);
				targets.push_back(0.0f);
				easeTime.push_back(0.0f);
				reachNetwork.push_back(-1);
				links.push_back(std::move(info));
				stats.lakes++;
				continue;
			}
			const auto& link = linkList[entry.link];
			const double lengthTexels = std::max<double>(link.arc.back(), 1.0);
			const double width = link.texelCount / lengthTexels * unitMetres;
			const double depth = link.texelCount ? link.depthSum / link.texelCount : 0.0;
			const double discharge = std::max(q[entry.link], 0.0);
			reach.kind = 0;
			reach.width = static_cast<float>(width);
			if (link.axisFromFlow || link.sliver) {
				// The flowmap's mean direction, or a sliver's principal axis (flipped with the link by the reconciliation)
				const float sign = link.axisFromFlow || link.forward == link.axisForward ? 1.0f : -1.0f;
				reach.axis[0] = sign * link.axis[0];
				reach.axis[1] = sign * link.axis[1];
			} else {
				const std::size_t from = link.forward ? link.path.front() : link.path.back(), to = link.forward ? link.path.back() : link.path.front();
				const float dx = static_cast<float>(static_cast<int>(to % n) - static_cast<int>(from % n));
				const float dy = static_cast<float>(static_cast<int>(to / n) - static_cast<int>(from / n));
				const float norm = std::hypot(dx, dy);
				reach.axis[0] = norm > 0.0f ? dx / norm : 1.0f;
				reach.axis[1] = norm > 0.0f ? dy / norm : 0.0f;
			}
			// Carry the eased discharge over from the reach that last held these tiles
			std::vector<float> carried;
			for (const auto w : link.path) {
				const uint64_t tile = TileKey(link.key, ox + static_cast<int32_t>(w % n), oy + static_cast<int32_t>(w / n));
				if (const auto it = previousTiles.find(tile); it != previousTiles.end() && it->second < previousReaches.size())
					carried.push_back(previousReaches[it->second].discharge);
				tileReach[tile] = r;
			}
			reach.discharge = carried.empty() ? static_cast<float>(discharge) : Median(carried);
			// τ_Q = L_r / c_k with L_r = 6 W (pool-riffle spacing) and c_k = 5/3 U, U = Q / (W h̄)
			const double speed = width > 0.0 && depth > 0.0 ? discharge / (width * depth) : 0.0;
			easeTime.push_back(speed > 0.0 ? static_cast<float>(6.0 * width / (5.0 / 3.0 * speed)) : 0.0f);
			targets.push_back(static_cast<float>(discharge));
			const auto& netInfo = networks[link.network];
			const bool fallsFed = netInfo.byFalls || (!netInfo.landings.empty() && !netInfo.openUpstream);
			reachNetwork.push_back(fallsFed ? link.network : -1);
			reaches.push_back(reach);
			reachOfLink[entry.link] = static_cast<int>(r);

			const std::size_t count = link.stationArc.size();
			if (stations.size() + count <= MAX_STATIONS) {
				firstStation[entry.link] = static_cast<uint32_t>(stations.size());
				for (std::size_t k = 0; k < count; k++) {
					// Downstream order: path order when the link flows forward
					const std::size_t s = link.forward ? k : count - 1 - k;
					const float lo = s == 0 ? 0.0f : 0.5f * (link.stationArc[s - 1] + link.stationArc[s]);
					const float hi = s + 1 == count ? link.arc.back() : 0.5f * (link.stationArc[s] + link.stationArc[s + 1]);
					const auto self = static_cast<uint32_t>(stations.size());
					const uint32_t up = k == 0 ? self : self - 1, down = k + 1 == count ? self : self + 1;
					stations.push_back({ .reach = r,
						.length = static_cast<float>(std::max<double>(hi - lo, 1.0) * unitMetres),
						.neighbours = up | (down << 16),
						.mapTexels = static_cast<float>(link.stationTexels[s]) });
				}
			} else
				stats.droppedStations += static_cast<uint32_t>(count);

			info.kind = 0;
			info.sections = static_cast<uint32_t>(link.sectionQ.size());
			info.stations = static_cast<uint32_t>(count);
			info.qHat = static_cast<float>(link.sectionQ.empty() && link.sigma >= NO_PRIOR ? 0.0 : link.qHat);
			info.sigma = static_cast<float>(link.sigma);
			info.q = static_cast<float>(discharge);
			info.width = static_cast<float>(width);
			info.length = static_cast<float>(lengthTexels * unitMetres);
			info.bedSlope = std::abs(link.bedSlope);
			// Manning cross-check (Chow 1959 §6): K_map = (1/n) Σ h^{5/3} · texel area / L, never used
			info.manning = static_cast<float>(link.conveyanceSum * unitMetres * unitMetres / (MANNING_N * lengthTexels * unitMetres) * std::sqrt(info.bedSlope));
			info.stationArc = link.stationArc;
			links.push_back(std::move(info));
			stats.links++;
		}

		baseTargets = targets;

		// The station map, world-anchored at this window
		mapRes = a_res;
		mapOrigin[0] = ox;
		mapOrigin[1] = oy;
		stationMap.assign(texels, 0);
		for (std::size_t w = 0; w < texels; w++) {
			if (!wet[w] || net[w] < 0)
				continue;
			if (!networks[net[w]].river) {
				stationMap[w] = static_cast<uint16_t>(lakeStation[net[w]]);
				continue;
			}
			const int l = sourceLink[w];
			if (l < 0 || stationOf[w] < 0 || reachOfLink[l] == 0 || firstStation[l] == 0)
				continue;
			const auto& link = linkList[l];
			const std::size_t count = link.stationArc.size();
			const auto s = static_cast<std::size_t>(stationOf[w]);
			stationMap[w] = static_cast<uint16_t>(firstStation[l] + (link.forward ? s : count - 1 - s));
		}

		stats.constrainedNodes = static_cast<uint32_t>(rows);
		stats.unknowns = static_cast<uint32_t>(columns.size());
	}

	std::string ReachDischarge::DescribeReaches() const
	{
		std::string text;
		char line[256];
		std::snprintf(line, sizeof(line), "%u links, %u lakes, %u nodes, %u unknowns, GN %u it, %u flips, %u fallbacks, s_sec %.3f over %u sections, mass %.2e, dropped %u reaches %u stations, %u dry landings\n",
			stats.links, stats.lakes, stats.constrainedNodes, stats.unknowns, stats.iterations, stats.flips, stats.fallbacks, stats.sSec, stats.pooledSections,
			stats.massResidual, stats.droppedReaches, stats.droppedStations, stats.dryLandings);
		text += line;
		for (const auto& link : links) {
			if (link.kind == 1)
				std::snprintf(line, sizeof(line), "  reach %u lake: outlet %.3f m3/s\n", link.reach, link.q);
			else
				std::snprintf(line, sizeof(line), "  reach %u: Q %.3f (Qhat %.3f, sigma %.3f, %u sections, %u stations), W %.1f m, L %.0f m, S_bed %.4f, Q_M/Q %.2f\n",
					link.reach, link.q, link.qHat, link.sigma, link.sections, link.stations, link.width, link.length, link.bedSlope, link.q > 0.0f ? link.manning / link.q : 0.0f);
			text += line;
		}
		return text;
	}
}

namespace FluidFieldSim
{
	namespace
	{
		/** @brief A synthetic map window: a_paint(lx, ly, level, bed, flowScale, key) sets each lattice point's water. */
		template <class Paint>
		void Synthesize(uint32_t a_res, const int32_t a_origin[2], Paint&& a_paint, std::vector<float>& a_map, std::vector<uint64_t>& a_keys)
		{
			a_map.assign(static_cast<std::size_t>(a_res) * a_res * CHANNELS, 0.0f);
			a_keys.assign(static_cast<std::size_t>(a_res) * a_res, 0);
			for (uint32_t j = 0; j < a_res; j++)
				for (uint32_t i = 0; i < a_res; i++) {
					const int32_t lx = a_origin[0] + static_cast<int32_t>(i), ly = a_origin[1] + static_cast<int32_t>(j);
					float level = -1.0e8f, bed = 0.0f, flow = 0.0f;
					uint64_t key = 0;
					a_paint(lx, ly, level, bed, flow, key);
					const std::size_t t = static_cast<std::size_t>(static_cast<uint32_t>(ly) & (a_res - 1)) * a_res + (static_cast<uint32_t>(lx) & (a_res - 1));
					a_map[t * CHANNELS] = bed;
					a_map[t * CHANNELS + 1] = level;
					a_map[t * CHANNELS + 2] = flow;
					a_map[t * CHANNELS + 3] = 1.0f;
					a_keys[t] = key;
				}
		}

		float Lacey(float a_texels)
		{
			const float w = a_texels * SPACING * METRES_PER_UNIT / LACEY;
			return w * w;
		}

		/** @brief The link (LinkInfo) whose station holds a world lattice point, or nullptr. */
		const ReachDischarge::LinkInfo* LinkAt(const ReachDischarge& a_reaches, uint32_t a_res, const int32_t a_origin[2], int32_t a_lx, int32_t a_ly)
		{
			std::vector<uint16_t> index;
			a_reaches.Index(a_res, a_origin, index);
			const uint16_t station = index[static_cast<std::size_t>(static_cast<uint32_t>(a_ly) & (a_res - 1)) * a_res + (static_cast<uint32_t>(a_lx) & (a_res - 1))];
			if (!station)
				return nullptr;
			const uint32_t reach = a_reaches.GetStations()[station].reach;
			for (const auto& link : a_reaches.GetLinks())
				if (link.reach == reach)
					return &link;
			return nullptr;
		}

		// The Y junction of cases 2 and 7, in world lattice points: tributary A (6 wide) from the west, B (8 wide) from the
		// north, joining into C (12 wide) running east. Beds fall along the flow
		void PaintJunction(int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key)
		{
			const bool a = lx < 70 && ly >= 61 && ly <= 66;
			const bool c = lx >= 70 && lx <= 120 && ly >= 58 && ly <= 69;
			const bool b = lx >= 70 && lx <= 77 && ly >= 70;
			if (!a && !b && !c)
				return;
			level = 0.0f;
			flow = 1.0f;
			key = 1;
			bed = b && !c ? -137.0f + 0.5f * static_cast<float>(ly - 64) : -100.0f - 0.5f * static_cast<float>(lx);
		}
	}

	bool ReachDischarge::SelfTest(std::string& a_report)
	{
		bool pass = true;
		char line[320];
		const auto check = [&](bool a_ok, const char* a_what) {
			std::snprintf(line, sizeof(line), "    %s %s\n", a_ok ? "PASS" : "FAIL", a_what);
			a_report += line;
			pass = pass && a_ok;
		};
		const auto relative = [](double a, double b) { return std::abs(a - b) / std::max(std::abs(b), 1e-12); };
		constexpr uint32_t N = 128;
		const int32_t origin[2] = { 0, 0 };
		std::vector<float> map;
		std::vector<uint64_t> keys;

		// 1 and 6. A straight channel 8 texels (7.31 m) wide, falling east; a 3x3 pond of the same water type beside it
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (ly >= 60 && ly <= 67) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 1.0f;
					key = 1;
				} else if (lx >= 20 && lx <= 22 && ly >= 20 && ly <= 22) {
					level = 0.0f;
					bed = -50.0f;
					flow = 1.0f;
					key = 2;
				} }, map, keys);
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			const auto& links = reaches.GetLinks();
			const double expected = Lacey(8.0f);
			std::snprintf(line, sizeof(line), "1 straight W=8: links %zu, Q %.6f expected %.6f, sections %u, stations %u\n", links.size(),
				links.empty() ? 0.0 : links[0].q, expected, links.empty() ? 0u : links[0].sections, links.empty() ? 0u : links[0].stations);
			a_report += line;
			check(links.size() == 1, "one link");
			if (!links.empty()) {
				check(relative(links[0].q, expected) < 1e-4, "Q = (W/4.75)^2 within 1e-4");
				double worst = 0.0;
				for (std::size_t s = 1; s < links[0].stationArc.size(); s++)
					worst = std::max(worst, std::abs(links[0].stationArc[s] - links[0].stationArc[s - 1] - 8.0));
				std::snprintf(line, sizeof(line), "    station spacing: worst |delta - W| %.3f texels\n", worst);
				a_report += line;
				check(links[0].stationArc.size() > 1 && worst < 0.01, "stations every W");
				const auto& reach = reaches.GetReaches()[links[0].reach];
				check(reach.axis[0] > 0.99f, "axis points downstream (east)");
			}
			const auto* pond = LinkAt(reaches, N, origin, 21, 21);
			std::snprintf(line, sizeof(line), "6 still pond 3x3: station link %s, reach 0 kind %u\n", pond ? "found" : "none", reaches.GetReaches()[0].kind);
			a_report += line;
			check(!pond && reaches.GetReaches()[0].kind == 2, "pond < 10 texels is still (index 0, kind 2)");
		}

		// 2. Y junction
		double junction[3]{}, junctionSigma[3]{};
		{
			Synthesize(N, origin, PaintJunction, map, keys);
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const LinkInfo* found[3] = { LinkAt(reaches, N, origin, 30, 63), LinkAt(reaches, N, origin, 73, 110), LinkAt(reaches, N, origin, 110, 63) };
			std::snprintf(line, sizeof(line), "2 Y junction (A 6, B 8 -> C 12): links %u, nodes %u, GN iterations %u, mass residual %.2e\n", stats.links, stats.constrainedNodes, stats.iterations, stats.massResidual);
			a_report += line;
			for (int k = 0; k < 3; k++)
				if (found[k]) {
					std::snprintf(line, sizeof(line), "    %c: Qhat %.4f (width rule %.4f) sigma %.3f sections %u -> Q %.4f\n", "ABC"[k], found[k]->qHat, Lacey(k == 0 ? 6.0f : k == 1 ? 8.0f :
																																														 12.0f),
						found[k]->sigma, found[k]->sections, found[k]->q);
					a_report += line;
					junction[k] = found[k]->q;
					junctionSigma[k] = found[k]->sigma;
				}
			check(stats.links == 3 && found[0] && found[1] && found[2] && found[0] != found[1] && found[1] != found[2], "three links A, B, C");
			check(stats.constrainedNodes == 1, "one junction row");
			check(relative(junction[0] + junction[1], junction[2]) < 1e-6 && stats.massResidual < 1e-6, "|AQ - b| < 1e-6 relative");
			check(stats.iterations <= 8, "Gauss-Newton converges in <= 8 iterations");
		}

		// 3. An island 4 texels wide splits a 16-texel channel into two 6-texel branches
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				const bool island = ly >= 62 && ly <= 65 && lx >= 40 && lx <= 87;
				if (ly >= 56 && ly <= 71 && !island) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 1.0f;
					key = 1;
				} }, map, keys);
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const LinkInfo* up = LinkAt(reaches, N, origin, 15, 63);
			const LinkInfo* south = LinkAt(reaches, N, origin, 64, 58);
			const LinkInfo* north = LinkAt(reaches, N, origin, 64, 69);
			const LinkInfo* down = LinkAt(reaches, N, origin, 115, 63);
			const bool all = up && south && north && down;
			std::snprintf(line, sizeof(line), "3 island loop: links %u, nodes %u, GN %u, mass %.2e; Q up %.4f, branches %.4f + %.4f, down %.4f (Qhat %.4f / %.4f / %.4f)\n",
				stats.links, stats.constrainedNodes, stats.iterations, stats.massResidual, up ? up->q : 0.0f, south ? south->q : 0.0f, north ? north->q : 0.0f, down ? down->q : 0.0f,
				up ? up->qHat : 0.0f, south ? south->qHat : 0.0f, down ? down->qHat : 0.0f);
			a_report += line;
			check(stats.links == 4 && all && south != north, "four links: upstream, two branches, downstream");
			check(all && relative(south->q + north->q, up->q) < 1e-6 && relative(up->q, down->q) < 1e-6 && stats.massResidual < 1e-6, "mass exact at both junctions");
		}

		// 4. Braids: a section splits only at dry gaps over 70 units
		{
			std::vector<uint8_t> split(18, 1), joined(17, 1);
			split[10] = split[11] = 0;  // 128 units dry
			joined[10] = 0;             // 64 units dry: a rock
			const float qSplit = SectionDischarge(split, SPACING), qJoined = SectionDischarge(joined, SPACING);
			std::snprintf(line, sizeof(line), "4 braids: 10+6 texels, gap 2 -> Q %.5f (expected %.5f); gap 1 -> Q %.5f (expected %.5f, one run of 17)\n",
				qSplit, Lacey(10.0f) + Lacey(6.0f), qJoined, Lacey(17.0f));
			a_report += line;
			check(relative(qSplit, Lacey(10.0f) + Lacey(6.0f)) < 1e-6, "gap > 70 u sums two channels");
			check(relative(qJoined, Lacey(17.0f)) < 1e-6, "gap < 70 u does not split");
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (ly >= 59 && ly <= 68 && !(ly == 63 && lx >= 40 && lx <= 80)) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 1.0f;
					key = 1;
				} }, map, keys);
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			const auto& links = reaches.GetLinks();
			std::snprintf(line, sizeof(line), "    channel 10 wide with a 1-texel rock line: links %zu, Q %.4f (width rule %.4f)\n", links.size(), links.empty() ? 0.0f : links[0].q, Lacey(10.0f));
			a_report += line;
			check(links.size() == 1 && relative(links[0].q, Lacey(10.0f)) < 1e-4, "a rock line makes no island");
		}

		// 5. Two falls between two planes: one group, no prior, set by mass, split by width shares (half widths 128, 64)
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx <= 60 && ly >= 60 && ly <= 67) {
					level = 500.0f;
					bed = 400.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 10;
				} else if (lx >= 70 && ly >= 58 && ly <= 69) {
					level = 0.0f;
					bed = -100.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 11;
				} }, map, keys);
			FallEnds falls[2];
			falls[0] = { .brink = { 60 * SPACING, 62 * SPACING }, .brinkLevel = 500.0f, .landing = { 70 * SPACING, 62 * SPACING }, .landingLevel = 0.0f, .halfWidth = 128.0f, .hasBrink = true, .hasLanding = true };
			falls[1] = { .brink = { 60 * SPACING, 65 * SPACING }, .brinkLevel = 500.0f, .landing = { 70 * SPACING, 66 * SPACING }, .landingLevel = 0.0f, .halfWidth = 64.0f, .hasBrink = true, .hasLanding = true };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const LinkInfo* upper = LinkAt(reaches, N, origin, 30, 63);
			const LinkInfo* lower = LinkAt(reaches, N, origin, 100, 63);
			const auto fallQ = reaches.GetFallDischarges();
			std::snprintf(line, sizeof(line), "5 falls: links %u, nodes %u, unknowns %u, GN %u, mass %.2e; upper Qhat %.4f -> %.4f, lower Qhat %.4f -> %.4f, falls %.4f + %.4f\n",
				stats.links, stats.constrainedNodes, stats.unknowns, stats.iterations, stats.massResidual, upper ? upper->qHat : 0.0f, upper ? upper->q : 0.0f,
				lower ? lower->qHat : 0.0f, lower ? lower->q : 0.0f, fallQ[0], fallQ[1]);
			a_report += line;
			check(upper && lower && stats.constrainedNodes == 2 && stats.unknowns == 3, "two links and one fall group (3 unknowns, 2 rows)");
			check(upper && lower && relative(upper->q, lower->q) < 1e-6 && relative(fallQ[0] + fallQ[1], upper->q) < 1e-6, "the group carries the upper link's Q into the lower");
			check(relative(fallQ[0] / fallQ[1], 4.0) < 1e-4, "split 4:1 by width-rule shares");
			check(upper && lower && upper->q > upper->qHat && lower->q < lower->qHat, "both priors pull, neither is fixed");
		}

		// 7. Cache: shifting the window 68 texels east leaves A a stub inside the confluence (no sections, no prior of its
		// own) while B and C stay whole; link Q stays within σ, where mass alone would set A from B's and C's estimates
		{
			Synthesize(N, origin, PaintJunction, map, keys);
			ReachDischarge cached;
			cached.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			const int32_t shifted[2] = { 68, 0 };
			Synthesize(N, shifted, PaintJunction, map, keys);
			cached.Update(map, keys, {}, N, shifted, {}, 2, 0.0f);
			ReachDischarge fresh;
			fresh.Update(map, keys, {}, N, shifted, {}, 1, 0.0f);
			const int32_t probes[3][2] = { { 69, 63 }, { 73, 110 }, { 110, 63 } };
			bool within = true;
			for (int k = 0; k < 3; k++) {
				const LinkInfo* before = nullptr;
				{
					ReachDischarge first;
					Synthesize(N, origin, PaintJunction, map, keys);
					first.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
					before = LinkAt(first, N, origin, probes[k][0], probes[k][1]);
					junction[k] = before ? before->q : 0.0;
					junctionSigma[k] = before ? before->sigma : 0.0;
				}
				const LinkInfo* after = LinkAt(cached, N, shifted, probes[k][0], probes[k][1]);
				const LinkInfo* none = LinkAt(fresh, N, shifted, probes[k][0], probes[k][1]);
				const double change = after && junction[k] > 0.0 ? std::abs(std::log(after->q / junction[k])) : 1e9;
				std::snprintf(line, sizeof(line), "7 cache %c: Q before %.4f (sigma %.3f), after shift %.4f (|dlnQ| %.4f, %u sections), without cache %.4f (%u sections)\n", "ABC"[k], junction[k],
					junctionSigma[k], after ? after->q : 0.0f, change, after ? after->sections : 0u, none ? none->q : 0.0f, none ? none->sections : 0u);
				a_report += line;
				within = within && change < junctionSigma[k];
			}
			check(within, "every link's Q within its sigma after the shift");
		}

		// Flow fields for cases 8-10: a constant flowmap direction over the whole window (toroidal map order, origin 0)
		const auto flowOf = [&](float a_x, float a_y) { std::vector<float> f(2 * N * N);
			for (std::size_t t = 0; t < N * N; t++) {
				f[2 * t] = a_x;
				f[2 * t + 1] = a_y;
			}
			return f; };

		// 8. A flat pool-like channel (W 10) whose bed is noise with no trend; the flowmap runs east
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (ly >= 59 && ly <= 68) {
					level = 0.0f;
					bed = -100.0f + 60.0f * std::sin(static_cast<float>(lx * 7919 % 113)) * std::cos(static_cast<float>(ly * 31 + lx * 17));
					flow = 1.0f;
					key = 1;
				} }, map, keys);
			const auto flow = flowOf(0.6f, 0.0f);
			ReachDischarge reaches;
			reaches.Update(map, keys, flow, N, origin, {}, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const auto& links = reaches.GetLinks();
			const float ax = links.empty() ? 0.0f : reaches.GetReaches()[links[0].reach].axis[0];
			std::snprintf(line, sizeof(line), "8 flat pool, noisy bed, flowmap east: links %zu, flow-directed %u, axis.x %.3f, flips %u, fallbacks %u\n", links.size(), stats.flowDirected, ax, stats.flips, stats.fallbacks);
			a_report += line;
			check(links.size() == 1 && stats.flowDirected == 1 && ax > 0.99f && stats.flips == 0 && stats.fallbacks == 0, "the flowmap sets the direction, not the bed noise");
		}

		// 9. The Y junction with every bed trend reversed (rising downstream) under a correct flowmap (A, C east; B south)
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				PaintJunction(lx, ly, level, bed, flow, key);
				if (key)
					bed = -300.0f - bed;  // -100 - 0.5 x becomes -200 + 0.5 x: rising east (and north for B... falling, so rising south)
			},
				map, keys);
			std::vector<float> flow(2 * N * N, 0.0f);
			for (uint32_t j = 0; j < N; j++)
				for (uint32_t i = 0; i < N; i++) {
					const bool b = i >= 70 && i <= 77 && j >= 70;
					flow[2 * (j * N + i)] = b ? 0.0f : 0.6f;
					flow[2 * (j * N + i) + 1] = b ? -0.6f : 0.0f;
				}
			ReachDischarge reaches;
			reaches.Update(map, keys, flow, N, origin, {}, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const LinkInfo* found[3] = { LinkAt(reaches, N, origin, 30, 63), LinkAt(reaches, N, origin, 73, 110), LinkAt(reaches, N, origin, 110, 63) };
			const float want[3][2] = { { 1, 0 }, { 0, -1 }, { 1, 0 } };
			int against = 0;
			for (int k = 0; k < 3; k++) {
				const float* axis = found[k] ? reaches.GetReaches()[found[k]->reach].axis : nullptr;
				against += !axis || axis[0] * want[k][0] + axis[1] * want[k][1] < 0.9f;
			}
			std::snprintf(line, sizeof(line), "9 Y junction, beds reversed, flowmap correct: links %u, against the flowmap %d, GN %u, flips %u, fallbacks %u, mass %.2e; Q %.4f + %.4f -> %.4f\n",
				stats.links, against, stats.iterations, stats.flips, stats.fallbacks, stats.massResidual, found[0] ? found[0]->q : 0.0f, found[1] ? found[1]->q : 0.0f, found[2] ? found[2]->q : 0.0f);
			a_report += line;
			check(stats.links == 3 && against == 0 && stats.flips == 0 && stats.fallbacks == 0 && stats.massResidual < 1e-6 && stats.iterations < 8, "every link follows the flowmap; mass exact, no flips or fallbacks");
		}

		// 10. Slivers: a 2-texel (1.8 m) strip of another plane 2 texels beside a 10-wide channel, a 2-wide stub off the
		// channel, and a lone 2-wide strip far from any channel
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				const bool channel = ly >= 59 && ly <= 68;
				const bool stub = lx >= 40 && lx <= 41 && ly >= 69 && ly <= 84;
				const bool beside = ly >= 71 && ly <= 72 && lx >= 60 && lx <= 110;
				const bool lone = ly >= 100 && ly <= 101 && lx >= 20 && lx <= 90;
				if (!channel && !stub && !beside && !lone)
					return;
				flow = 1.0f;
				bed = -100.0f - 0.5f * static_cast<float>(lx);
				level = beside ? 4.0f : lone ? 30.0f : 0.0f;
				key = beside ? 2 : lone ? 3 : 1; }, map, keys);
			const auto flow = flowOf(0.6f, 0.0f);
			ReachDischarge reaches;
			reaches.Update(map, keys, flow, N, origin, {}, 1, 0.0f);
			const auto& stats = reaches.GetStats();
			const LinkInfo* channel = LinkAt(reaches, N, origin, 100, 63);
			const LinkInfo* beside = LinkAt(reaches, N, origin, 90, 71);
			const LinkInfo* stub = LinkAt(reaches, N, origin, 40, 80);
			const LinkInfo* lone = LinkAt(reaches, N, origin, 50, 100);
			std::snprintf(line, sizeof(line), "10 slivers: links %u, merged %u, sliver links %u; beside -> %s, stub -> %s, lone: %u section(s), Q %.4f (width rule at 2 texels %.4f)\n", stats.links,
				stats.mergedLinks, stats.sliverLinks, beside == channel && channel ? "the channel" : "elsewhere", stub == channel && channel ? "the channel" : "elsewhere", lone ? lone->sections : 0u,
				lone ? lone->q : 0.0f, Lacey(2.0f));
			a_report += line;
			check(channel && beside == channel && stub == channel, "the strip beside and the stub join the channel");
			check(lone && lone != channel && lone->sections == 1 && stats.sliverLinks == 1 && relative(lone->q, Lacey(2.0f)) < 0.05, "a lone sliver is one link with one section");
			check(stats.links == 2, "two links in all (the channel, the lone sliver)");
		}

		// 11. A wide pool (26 texels, 24 m) under a narrow river (13 texels) whose falls' brink is not loaded: the lone landing
		// (358 u wide) pours the width rule at its own width, not the pool reach's estimate
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx <= 60 && ly >= 57 && ly <= 69) {
					level = 500.0f;
					bed = 400.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 10;
				} else if (lx >= 70 && ly >= 50 && ly <= 75) {
					level = 0.0f;
					bed = -100.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 11;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 70 * SPACING, 63 * SPACING }, .landingLevel = 0.0f, .halfWidth = 179.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const LinkInfo* pool = LinkAt(reaches, N, origin, 100, 63);
			const auto fallQ = reaches.GetFallDischarges();
			const double expected = Lacey(358.0f / SPACING);
			std::snprintf(line, sizeof(line), "11 lone landing: pool Qhat %.4f -> %.4f, landing %.4f (width rule at 358 u %.4f)\n", pool ? pool->qHat : 0.0f, pool ? pool->q : 0.0f,
				fallQ.empty() ? 0.0f : fallQ[0], expected);
			a_report += line;
			if constexpr (SPRING_FROM_LINKS)
				check(pool && fallQ.size() == 1 && relative(fallQ[0], std::min<double>(expected, pool->qHat)) < 0.01 && fallQ[0] < 0.2f * pool->qHat, "a lone landing pours the smaller of its sheet's rule and the link's estimate (the sheet's here)");
			else
				check(pool && fallQ.size() == 1 && relative(fallQ[0], expected) < 0.01 && pool->qHat > 10.0 * expected, "a lone landing pours the width rule at its width, not its wide pool's estimate");
			check(reaches.GetStats().fallbacks == 0, "and leaves the pool's link alone (no direction fallback)");
		}

		// 12. A 2058 u sheet (c06's L8) lands on a 6 m river (7 texels), its brink not loaded: it pours the river's estimate,
		// not the width rule at its sheet (38 m³/s)
		if constexpr (SPRING_FROM_LINKS) {
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx >= 70 && ly >= 60 && ly <= 66) {
					level = 0.0f;
					bed = -100.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 11;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 70 * SPACING, 63 * SPACING }, .landingLevel = 0.0f, .halfWidth = 1029.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const LinkInfo* river = LinkAt(reaches, N, origin, 80, 63);
			const auto fallQ = reaches.GetFallDischarges();
			const float sheet = Lacey(2058.0f / SPACING);
			std::snprintf(line, sizeof(line), "12 lone landing on a narrow river: river Qhat %.4f, landing %.4f (width rule at 2058 u %.2f), dry %u\n", river ? river->qHat : 0.0f,
				fallQ.empty() ? 0.0f : fallQ[0], sheet, reaches.GetStats().dryLandings);
			a_report += line;
			check(river && fallQ.size() == 1 && relative(fallQ[0], river->qHat) < 0.05 && fallQ[0] < 0.1f * sheet, "it pours the river's estimate, not its sheet's");
		}

		// 13. A landing in the open, on no water: the solve saw it and found it dry, so it pours 0, not a width rule
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx >= 70 && ly >= 60 && ly <= 66) {
					level = 0.0f;
					bed = -100.0f - 0.2f * static_cast<float>(lx);
					flow = 1.0f;
					key = 11;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 20 * SPACING, 20 * SPACING }, .landingLevel = 0.0f, .halfWidth = 500.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const auto fallQ = reaches.GetFallDischarges();
			const float rule = Lacey(1000.0f / SPACING);
			std::snprintf(line, sizeof(line), "13 dry landing: %zu fall(s), Q %.4f, dry %u (width rule %.2f)\n", fallQ.size(), fallQ.empty() ? -1.0f : fallQ[0], reaches.GetStats().dryLandings, rule);
			a_report += line;
			check(fallQ.size() == 1 && fallQ[0] == 0.0f && PourOr(fallQ, 0, rule) == 0.0f, "a dry landing pours 0 through PourOr");
			check(PourOr({}, 0, rule) == rule, "a fall the solve never saw takes the rule");
		}

		// 14. A channel of a water type without the flowmap flag (flow 0) is a lake; a falls landing on it makes it a river (one link)
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx >= 70 && ly >= 60 && ly <= 67) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 0.0f;
					key = 12;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 71 * SPACING, 63 * SPACING }, .landingLevel = 0.0f, .halfWidth = 100.0f, .hasLanding = true } };
			ReachDischarge without, with;
			without.Update(map, keys, {}, N, origin, {}, 1, 0.0f);
			with.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const uint32_t kindWithout = without.GetLinks().empty() ? 9 : without.GetLinks()[0].kind, kindWith = with.GetLinks().empty() ? 9 : with.GetLinks()[0].kind;
			std::snprintf(line, sizeof(line), "14 unflagged body: link kind %u without a falls end (1 lake), %u with one (0 river)\n", kindWithout, kindWith);
			a_report += line;
			check(kindWithout == 1 && kindWith == 0, "a falls end makes an unflagged body a river");
		}

		// 15. A lone landing at the head of an island loop (16 texels split into two 6-texel branches by an island from lx 40): it takes the
		// flow leaving its node, both branches summed, against its sheet's rule (800 u wide: far over the sum); the pick lists both links
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				const bool island = ly >= 62 && ly <= 65 && lx >= 40 && lx <= 87;
				if (lx >= 20 && ly >= 56 && ly <= 71 && !island) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 1.0f;
					key = 1;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 39 * SPACING, 63 * SPACING }, .landingLevel = 0.0f, .halfWidth = 400.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const LinkInfo* south = LinkAt(reaches, N, origin, 64, 58);
			const LinkInfo* north = LinkAt(reaches, N, origin, 64, 69);
			const auto& picks = reaches.GetSpringPicks();
			const double sheet = Lacey(800.0f / SPACING);
			std::snprintf(line, sizeof(line), "15 landing at an island's head: branches %.4f + %.4f, sheet %.4f, pick: %zu links, flow %.4f, sheet %.4f\n", south ? south->qHat : 0.0f, north ? north->qHat : 0.0f, sheet,
				picks.empty() ? 0 : picks[0].links.size(), picks.empty() ? 0.0 : picks[0].flow, picks.empty() ? 0.0 : picks[0].sheet);
			a_report += line;
			check(south && north && picks.size() == 1 && picks[0].links.size() >= 2 && picks[0].flow > south->qHat + north->qHat && picks[0].sheet < picks[0].flow, "a landing takes every link leaving its node, summed, against its sheet's rule");
		}

		// 16. A lone landing on a sliver network (2 texels wide, no channel of its own): no estimate counts, it pours nothing
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (ly >= 100 && ly <= 101 && lx >= 20 && lx <= 90) {
					level = 30.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 1.0f;
					key = 3;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 25 * SPACING, 100.5f * SPACING }, .landingLevel = 30.0f, .halfWidth = 100.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const auto fallQ = reaches.GetFallDischarges();
			std::snprintf(line, sizeof(line), "16 landing on a sliver: landing %.4f, dry %u, sliver links %u\n", fallQ.empty() ? -1.0f : fallQ[0], reaches.GetStats().dryLandings, reaches.GetStats().sliverLinks);
			a_report += line;
			check(fallQ.size() == 1 && fallQ[0] == 0.0f && reaches.GetStats().dryLandings == 1 && reaches.GetSpringPicks().empty(), "a sliver link is no estimate: the landing pours nothing");
		}

		// 17. The body a landing makes a river (unflagged water type): its link carries the measured supply. None measured: nothing; the
		// estimate measured: as reconciled
		{
			Synthesize(N, origin, [](int32_t lx, int32_t ly, float& level, float& bed, float& flow, uint64_t& key) {
				if (lx >= 70 && ly >= 60 && ly <= 67) {
					level = 0.0f;
					bed = -100.0f - 0.5f * static_cast<float>(lx);
					flow = 0.0f;
					key = 12;
				} }, map, keys);
			const FallEnds falls[1] = { { .landing = { 71 * SPACING, 63 * SPACING }, .landingLevel = 0.0f, .halfWidth = 100.0f, .hasLanding = true } };
			ReachDischarge reaches;
			reaches.Update(map, keys, {}, N, origin, falls, 1, 0.0f);
			const LinkInfo* found = LinkAt(reaches, N, origin, 100, 63);
			const uint32_t reach = found ? found->reach : 0;
			const float base = reach ? reaches.GetReaches()[reach].discharge : 0.0f;
			const float estimate = reaches.GetFallDischarges().empty() ? 0.0f : reaches.GetFallDischarges()[0];
			float pour[1] = { 0.0f };
			const auto settle = [&](float a_pour) {
				pour[0] = a_pour;
				reaches.SetSupply(pour);
				for (int k = 0; k < 12; k++)
					reaches.Update(map, keys, {}, N, origin, falls, 1, 1000.0f);
				return reaches.GetReaches()[reach].discharge;
			};
			const float none = settle(0.0f), full = settle(estimate), half = settle(0.5f * estimate);
			std::snprintf(line, sizeof(line), "17 supply: link Q %.4f (landing estimate %.4f); measured 0 -> %.4f, the estimate -> %.4f, half -> %.4f\n", base, estimate, none, full, half);
			a_report += line;
			check(reach && base > 0.0f && none < 1e-4f * base && relative(full, base) < 1e-3 && relative(half, 0.5f * base) < 0.02, "no measured supply: no discharge (no push); the estimate measured: as before; half: half");
		}
		return pass;
	}
}
