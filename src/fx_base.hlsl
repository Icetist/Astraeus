// The small passes behind the base that highlights, shadows and clarity go by: a smaller copy, its brightness, and an
// edge-keeping filter on that. One shader with four jobs, so there is one header to keep. Built into fx_base.h.
#include "fx_math.h"

Texture2D<float2> meanTex : register(t3); // the job before's result

float4 main(float4 at : SV_Position) : SV_Target {
    [branch] if (p.job <= kJobLight) {
        float4 c = ReadSource(SourceAt(p, at.xy));
        [branch] if (p.job == kJobSmall) return float4(c.rgb * c.a, c.a);
        float l = Luma(c.rgb);
        return float4(l, l * l, 0, 0);
    }
    float2 uv = at.xy * p.texel;
    float2 sum = meanTex.SampleLevel(lineSamp, uv, 0);
    [unroll] for (int i = 0; i < kBaseReach / 2; ++i) { // between two pixels: one sample reads both
        float2 o = p.hop * (1.5f + 2 * i);
        sum += 2 * (meanTex.SampleLevel(lineSamp, uv + o, 0) + meanTex.SampleLevel(lineSamp, uv - o, 0));
    }
    sum /= 2 * kBaseReach + 1;
    return float4(p.job == kJobFit ? BaseFit(sum) : sum, 0, 0);
}
