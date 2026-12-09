// Shallow water reach passes 2 and 3 of 3, one thread per station (swe-physical-v2 B4.3).
// Pass 2 (REACH_SMOOTH 0): the station's section conveyance K_s = (1/n) ∫ h^{5/3} dy, averaged over its length, and its
// energy slope S_s = (Q/K_s)² (Chow 1959 §6), so at vanilla depth every station carries exactly its link's Q. Where this
// level's grid holds under COVERAGE of the station, the link's form W_l · mean h^{5/3} / n stands in.
// Pass 3 (REACH_SMOOTH 1, WaterReachSmoothCS): S_f = exp(¼ ln S_up + ½ ln S + ¼ ln S_down) along the link, which
// removes the body force's step at station boundaries; a pool-riffle (5-7 W) spans 5-7 stations and stays resolved.

#include "FluidField/Reach.hlsli"
#include "FluidField/WaterCommon.hlsli"

#ifndef REACH_SMOOTH
#	define REACH_SMOOTH 0
#endif

RWByteAddressBuffer ReachSums : register(u3);  // WaterReachSumCS
RWStructuredBuffer<float4> ReachStateOut : register(u4);
RWByteAddressBuffer StationLogSlope : register(u5);  // ln S_s per station: pass 2 writes it, pass 3 reads it

static const float SUM_SCALE = 256.0;  // WaterReachSumCS
static const float COVERAGE = 0.9;
static const float NO_SLOPE = -100.0;  // ln S of a station without a slope (no discharge or no conveyance)

[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
	const uint p = id.x;
#if REACH_SMOOTH
	if (p < MAX_REACHES)
		ReachSums.Store2((MAX_STATIONS + p) * 8, uint2(0, 0));  // The link sums pass 2 read
	if (p == 0 || p >= MAX_STATIONS || Stations[p].Length <= 0.0)
		return;
	const float own = asfloat(StationLogSlope.Load(p * 4));
	if (own <= NO_SLOPE)
		return;
	const uint neighbours = Stations[p].Neighbours;
	float up = asfloat(StationLogSlope.Load((neighbours & 0xFFFF) * 4));
	float down = asfloat(StationLogSlope.Load((neighbours >> 16) * 4));
	up = up > NO_SLOPE ? up : own;  // a station without a slope (partly outside every grid) does not drag its neighbour
	down = down > NO_SLOPE ? down : own;
	ReachStateOut[p].x = exp(0.25 * up + 0.5 * own + 0.25 * down);
#else
	if (p >= MAX_STATIONS)
		return;
	// Read and clear in one atomic each: fxc moved a plain Store2 clear above the Load2 of the same address
	uint2 sums;
	ReachSums.InterlockedExchange(p * 8, 0, sums.x);
	ReachSums.InterlockedExchange(p * 8 + 4, 0, sums.y);
	const Station station = Stations[p];
	if (p == 0 || station.Length <= 0.0) {
		StationLogSlope.Store(p * 4, asuint(NO_SLOPE));
		ReachStateOut[p] = 0.0;
		return;
	}
	const Reach reach = Reaches[station.ReachIndex];
	const float count = float(sums.y);
	const float cellMetres = CellSize * METRES_PER_UNIT;
	const float cellArea = cellMetres * cellMetres;
	const float expected = station.MapTexels * (MapSpacing / CellSize) * (MapSpacing / CellSize);

	float conveyance;
	if (count >= COVERAGE * expected)
		conveyance = float(sums.x) / SUM_SCALE * cellArea / (MANNING_N * station.Length);
	else {
		const uint2 link = ReachSums.Load2((MAX_STATIONS + station.ReachIndex) * 8);
		conveyance = link.y > 0 ? reach.Width * (float(link.x) / SUM_SCALE / float(link.y)) / MANNING_N : 0.0;
	}
	const float logSlope = reach.Discharge > 0.0 && conveyance > 0.0 ? 2.0 * log(reach.Discharge / conveyance) : NO_SLOPE;
	StationLogSlope.Store(p * 4, asuint(logSlope));
	// A lake loses its outlet's discharge uniformly over its cells: m/s of depth, in units/s
	const float lakeRate = reach.Kind == 1 && count > 0.0 ? -reach.OutletRate / (count * cellArea) / METRES_PER_UNIT : 0.0;
	ReachStateOut[p] = float4(logSlope > NO_SLOPE ? exp(logSlope) : 0.0, conveyance, count, lakeRate);
#endif
}
