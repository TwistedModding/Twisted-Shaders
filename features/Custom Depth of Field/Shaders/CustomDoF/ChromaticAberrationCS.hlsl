// Chromatic aberration pass — full resolution. Optional final pass that fringes the
// bokeh borders by shifting the R/B channels along the local luminance gradient
// (ADOF PS_DoF_ChromaticAberration). Writes straight back into kMAIN.

#include "CustomDoF/Common.hlsli"

Texture2D<float4> CompositeTex : register(t0);
Texture2D<float> CoCTex : register(t1);  // full-res signed CoC (drives fringe width)
RWTexture2D<float4> ColorOut : register(u0);  // kMAIN

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= ActiveWidth || dtid.y >= ActiveHeight)
		return;

	int3 p = int3(dtid.xy, 0);
	float4 c0 = CompositeTex.Load(p);
	float4 cL = CompositeTex.Load(p - int3(1, 0, 0));
	float4 cT = CompositeTex.Load(p - int3(0, 1, 0));
	float4 cR = CompositeTex.Load(p + int3(1, 0, 0));
	float4 cB = CompositeTex.Load(p + int3(0, 1, 0));

	float coc = abs(CoCTex.Load(p));
	float2 bokehRadius = CoC2BlurRadius(coc);  // UV

	float4 gradTwo = float4(
		dot(c0.rgb - cL.rgb, 1.0),
		dot(c0.rgb - cT.rgb, 1.0),
		dot(cR.rgb - c0.rgb, 1.0),
		dot(cB.rgb - c0.rgb, 1.0));

	float2 grad = min(gradTwo.xy, gradTwo.zw);
	float gradLen = sqrt(dot(grad, grad)) + 1e-6;
	// ADOF: normalise, ramp by gradient strength, scale by disc radius (UV) and amount.
	grad = grad / gradLen * saturate(gradLen * 32.0) * bokehRadius * 0.125 * ChromaAmount;

	float2 uv = (dtid.xy + 0.5) * RcpFullRes;
	float3 chroma0 = c0.rgb;
	float3 chromaP = CompositeTex.SampleLevel(LinearClampSampler, ClampUV(uv + grad), 0).rgb;
	float3 chromaN = CompositeTex.SampleLevel(LinearClampSampler, ClampUV(uv - grad), 0).rgb;

	float3 chroma[3] = { chroma0, chromaP, chromaN };
	uint3 mode = (uint3(0, 1, 2) + ChromaMode.xxx) % 3;

	float3 result = float3(chroma[mode.x].r, chroma[mode.y].g, chroma[mode.z].b);

	ColorOut[dtid.xy] = float4(result, 1.0);
}
