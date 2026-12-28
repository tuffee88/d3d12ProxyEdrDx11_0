struct PSOut
{
    uint coverage : SV_Target0;
};

PSOut main(float4 pos : SV_Position, uint coverage : SV_Coverage)
{
    PSOut o;
    o.coverage = coverage;
    return o;
}
