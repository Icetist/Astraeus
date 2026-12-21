// Sharpening, after everything else and only when it's on: brightness alone, so colours don't fringe. Built into fx_sharpen.h.
#include "fx_math.h"

float Light(float2 px) { return Luma(picTex.SampleLevel(lineSamp, px * p.texel, 0).rgb); }

float4 main(float4 at : SV_Position) : SV_Target {
    float2 px = at.xy + p.from;
    float4 c = picTex.SampleLevel(lineSamp, px * p.texel, 0);
    float4 around = float4(Light(px - float2(p.reach, 0)), Light(px + float2(p.reach, 0)), Light(px - float2(0, p.reach)), Light(px + float2(0, p.reach)));
    float3 e = c.rgb + Crisp(p, Luma(c.rgb), around);
    return float4(Settled(p, e, at.xy + p.frameFrom) * c.a, c.a);
}
