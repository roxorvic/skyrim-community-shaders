// 5j: how much fog a place holds, from how foggy it is (the including CB's Fogginess, FluidFieldGroundFog::UpdateFogginess)
// and how receptive the place is (Bed.y, FogBedCS Receptivity): receptive places (hollows, valleys) fill first and clear
// last; at Fogginess 0 none holds any, at 1 all hold their full share. Shared by the Fog*CS passes and GroundFogCS.

/** The least receptivity (a flat plain still gets its layer); the share of the fogginess between the most and the least
 * receptive places starting to form. */
static const float R_BASE = 0.3, ORDER_SPREAD = 0.5;

/** The share of Ground Thickness (and of Pool Depth) a place of receptivity r holds at this fogginess. */
float FogShare(float r)
{
	return r > 0.0 ? saturate((Fogginess - (1.0 - r) * ORDER_SPREAD) / (1.0 - ORDER_SPREAD)) : 0.0;
}

/** A level's (Bed; z its kind, FogCommon.hlsli: 0 ground, 2 closed): x the share of Ground Thickness its fog forms toward, y
 * the share of Pool Depth it holds (the rest evaporates). Ground by its receptivity; rock and water form none and hold as
 * the least receptive ground. */
float2 FogShares(float4 bed)
{
	if (bed.z == 0.0)
		return float2(FogShare(bed.y), FogShare(max(bed.y, R_BASE)));
	return float2(0.0, bed.z == 2.0 ? 0.0 : FogShare(R_BASE));
}

/** A ground level's forming share (of its texels, those fog may form on) where it is least receptive: Bed.y is that share
 * times the receptivity (FogBedCS), so 1 wherever all of it may form. */
float Forming(float4 bed)
{
	return bed.y >= R_BASE ? 1.0 : bed.y / R_BASE;
}
