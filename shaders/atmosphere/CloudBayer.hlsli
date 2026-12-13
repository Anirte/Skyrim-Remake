// Bayer rank matrix: [0 2; 3 1].
uint2 CloudPhase(uint frame)
{
    uint y=frame&1u;
    return uint2(y^((frame>>1u)&1u),y);
}
