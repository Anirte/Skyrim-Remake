// 187.5 m horizontal cells, 125 m vertical cells. Positions are in km.
static const float3 FluidSpan = float3(18,18,6);
float3 FluidUV(float3 p)
{
    return (p-float3(Atmosphere.FieldCenterKm,0))/FluidSpan+float3(0.5,0.5,0);
}
