// The one pass that puts a picture or a frame on screen or into a file: placed, its light and colour changed, dithered.
// VsMain is the corner-to-corner triangle every pass here draws with. Built into fx_grade.h and fx_full.h.
#include "fx_math.h"

Texture3D<float4> tableTex : register(t2); // what to add to each colour
Texture2D<float2> baseTex : register(t3); // the filter's two numbers, from the small copy

float4 VsMain(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((float)((id << 1) & 2), (float)(id & 2));
    return float4(t.x * 2 - 1, 1 - t.y * 2, 0, 1);
}

float3 Changed(float3 e) {
    e = Held(p, e);
    float3 s = TableAt(p, e);
    float3 i = min(floor(s), p.last - 1), one, two; // the last cell takes its own far edge
    float3 f = s - i;
    Corners(f, one, two);
    float4 w = Weights(f);
    int3 at = (int3)i;
    return e + tableTex.Load(int4(at, 0)).rgb * w.x + tableTex.Load(int4(at + (int3)one, 0)).rgb * w.y + tableTex.Load(int4(at + (int3)two, 0)).rgb * w.z +
           tableTex.Load(int4(at + 1, 0)).rgb * w.w;
}

float4 main(float4 at : SV_Position) : SV_Target {
    float2 px = SourceAt(p, at.xy), f = at.xy + p.frameFrom;
    float cover = Cover(p, px);
    float4 c = ReadSource(px);
    float3 e = c.rgb;
    [branch] if (p.graded) {
        [branch] if (p.local) e = Local(p, e, baseTex.SampleLevel(lineSamp, (px + p.origin) * p.wholeInv, 0));
        e = Changed(e);
        e = After(p, e, f);
    }
    e = saturate(e);
    float a = c.a * cover;
    if (p.bars) e *= a, a = 1; // laid on black
    if (p.straight) return float4(e, a);
    return float4(Settled(p, e, f) * a, a);
}
