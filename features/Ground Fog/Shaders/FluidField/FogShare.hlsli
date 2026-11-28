// 5j: how much fog a place holds, from how foggy it is (the including CB's Fogginess and WeatherFog,
// FluidFieldGroundFog::UpdateFogginess) and how receptive the place is (Bed.y, FogBedCS Receptivity; on water how still it
// is): receptive places (hollows, valleys, still water) fill first and clear last; at Fogginess 0 none holds any, at 1 all
// hold their full share. Shared by the Fog*CS passes and GroundFogCS.

/** The least receptivity (a flat plain still gets its layer); the share of the fogginess between the most and the least
 * receptive places starting to form; still water's own layer, of Ground Thickness (item 11: about half). */
static const float R_BASE = 0.3, ORDER_SPREAD = 0.5, WATER_SHARE = 0.5;

/** The share of Ground Thickness (and of Pool Depth) a place of receptivity r holds at this fogginess. */
float FogShare(float r)
{
	return r > 0.0 ? saturate((Fogginess - (1.0 - r) * ORDER_SPREAD) / (1.0 - ORDER_SPREAD)) : 0.0;
}

/** A level's (Bed; z its kind, FogCommon.hlsli: 0 ground, 2 closed, 3 water): x the share of Ground Thickness its fog forms
 * toward, y the share of Pool Depth it holds (the rest evaporates). Ground by its receptivity; water its own layer by how
 * still it is (y), or the weather's fog over it as on the least receptive ground where that is thicker, never both, and it
 * holds at least as that ground (no sink: shores do not drain into it); rock forms none and holds as that ground. */
float2 FogShares(float4 bed)
{
	if (bed.z == 0.0)
		return float2(FogShare(bed.y), FogShare(max(bed.y, R_BASE)));
	if (bed.z == 3.0) {
		const float still = bed.y * FogShare(bed.y), weather = WeatherFog * FogShare(R_BASE);
		return float2(max(WATER_SHARE * still, weather), max(still, FogShare(R_BASE)));
	}
	return float2(0.0, bed.z == 2.0 ? 0.0 : FogShare(R_BASE));
}

/** A ground level's forming share (of its texels, those fog may form on) where it is least receptive: Bed.y is that share
 * times the receptivity (FogBedCS), so 1 wherever all of it may form. */
float Forming(float4 bed)
{
	return bed.y >= R_BASE ? 1.0 : bed.y / R_BASE;
}
