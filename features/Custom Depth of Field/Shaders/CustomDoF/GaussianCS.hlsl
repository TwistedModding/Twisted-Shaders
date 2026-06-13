// Separable gaussian post-blur — half resolution, run once per axis (GaussAxis set by
// the CPU between dispatches). Smooths the discrete bokeh rings (ADOF PS_DoF_Gauss).
// The kernel width scales with the local CoC so sharp regions are left untouched.

#include "CustomDoF/Common.hlsli"

Texture2D<float4> InputTex : register(t0);
RWTexture2D<float4> GaussOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= HalfActiveWidth || dtid.y >= HalfActiveHeight)
		return;

	float2 uv = (dtid.xy + 0.5) * RcpHalfRes;
	float4 center = InputTex.SampleLevel(LinearClampSampler, uv, 0);

	float nSteps = abs(center.a) * (GaussianWidth + 1.0);
	float expCoeff = -2.0 * rcp(nSteps * nSteps + 1e-3);
	float2 axisUV = GaussAxis * RcpHalfRes;

	float4 sum = 0.0;
	float sumWeight = 1e-3;

	nSteps = floor(nSteps);

	[loop] for (float i = -nSteps; i <= nSteps; i += 1.0)
	{
		float w = exp(i * i * expCoeff);
		// Sample between texels to double the effective width for free.
		float off = 2.0 * i - 0.5;
		float4 tap = InputTex.SampleLevel(LinearClampSampler, ClampUV(uv + axisUV * off), 0);
		w *= saturate(abs(tap.a) - abs(center.a) * 0.25);

		sum += tap * w;
		sumWeight += w;
	}

	sum /= sumWeight;
	float4 result = lerp(center, sum, saturate(sumWeight));
	result.a = center.a;  // preserve signed CoC

	GaussOut[dtid.xy] = result;
}
