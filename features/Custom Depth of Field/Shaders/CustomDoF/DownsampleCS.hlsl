// Prefilter / downsample pass — produces the half-resolution working buffer for the
// bokeh gather. Color is linearly downsampled from kMAIN; the signed CoC is packed
// into alpha. To limit foreground colour bleeding into sharp background (a classic
// gather-DoF artifact), the CoC with the largest magnitude in the 2x2 footprint is
// kept so near geometry expands its own blur rather than the background's.

#include "CustomDoF/Common.hlsli"

Texture2D<float4> ColorTex : register(t0);
Texture2D<float> CoCTex : register(t1);
RWTexture2D<float4> HalfColorOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= HalfActiveWidth || dtid.y >= HalfActiveHeight)
		return;

	float2 uv = (dtid.xy + 0.5) * RcpHalfRes;
	uv = ClampUV(uv);

	// 2x2 average of the full-res scene colour (linear sampler at half-res center).
	float3 color = ColorTex.SampleLevel(LinearClampSampler, uv, 0).rgb;

	// CoC: keep the most aggressive (largest |value|) of the 2x2 footprint.
	float2 o = 0.5 * RcpFullRes;
	float c0 = CoCTex.SampleLevel(PointClampSampler, ClampUV(uv + float2(o.x, o.y)), 0);
	float c1 = CoCTex.SampleLevel(PointClampSampler, ClampUV(uv + float2(o.x, -o.y)), 0);
	float c2 = CoCTex.SampleLevel(PointClampSampler, ClampUV(uv + float2(-o.x, o.y)), 0);
	float c3 = CoCTex.SampleLevel(PointClampSampler, ClampUV(uv + float2(-o.x, -o.y)), 0);

	float coc = c0;
	coc = (abs(c1) > abs(coc)) ? c1 : coc;
	coc = (abs(c2) > abs(coc)) ? c2 : coc;
	coc = (abs(c3) > abs(coc)) ? c3 : coc;

	HalfColorOut[dtid.xy] = float4(color, coc);
}
