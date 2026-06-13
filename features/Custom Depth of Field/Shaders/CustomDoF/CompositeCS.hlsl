// Composite pass — full resolution. Blends the original sharp scene with the upscaled
// half-res bokeh result, weighted by the circle of confusion (ADOF PS_DoF_Combine).
// The debug view replaces the scene with a CoC visualisation (blue = near field,
// red = far field, grey = in focus).

#include "CustomDoF/Common.hlsli"

Texture2D<float4> ColorTex : register(t0);    // original kMAIN scene colour
Texture2D<float4> BlurredTex : register(t1);  // half-res bokeh result
Texture2D<float> CoCTex : register(t2);       // full-res signed CoC
Texture2D<float> DepthTex : register(t3);     // kMAIN depth (calibration view only)
Texture2D<float> FocusTex : register(t4);     // 1x1 focus (calibration view only)
RWTexture2D<float4> CompositeOut : register(u0);

// ADOF DISCRADIUS_RESOLUTION_BOUNDARY_* : blend the blurred layer in once the disc
// exceeds ~0.25px, fully by ~1px, with a sqrt curve.
#define DISCRADIUS_LOWER 0.25
#define DISCRADIUS_UPPER 1.0
#define DISCRADIUS_CURVE 0.5
#define GAUSSIAN_BUILDUP_MULT 4.0

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= ActiveWidth || dtid.y >= ActiveHeight)
		return;

	float2 uv = (dtid.xy + 0.5) * RcpFullRes;
	float2 sampleUV = ClampUV(uv);

	float signedCoC = CoCTex.SampleLevel(PointClampSampler, sampleUV, 0);

	if (DebugView == 1) {
		// Circle-of-confusion view: blue = near field, red = far field, grey = in focus.
		float3 dbg = float3(0.2, 0.2, 0.2);
		if (signedCoC > 0.0)
			dbg = lerp(float3(0.2, 0.2, 0.2), float3(1.0, 0.1, 0.1), saturate(signedCoC));  // far
		else
			dbg = lerp(float3(0.2, 0.2, 0.2), float3(0.1, 0.3, 1.0), saturate(-signedCoC));  // near
		CompositeOut[dtid.xy] = float4(dbg, 1.0);
		return;
	} else if (DebugView == 2) {
		// Calibration view: ADOF-normalised scene depth as a log-scaled heatmap, with the
		// focus plane (white iso-line) and hyperfocal distance (black iso-line) marked. Use
		// this to read what near/mid/far/sky map to so the focus band can be set from real
		// numbers instead of guesses.
		float n = LinearizeDepth(DepthTex.SampleLevel(PointClampSampler, DepthUV(uv), 0));
		float focusLin = FocusTex.Load(int3(0, 0, 0));
		CompositeOut[dtid.xy] = float4(DepthHeatmap(n, focusLin), 1.0);
		return;
	}

	float3 original = ColorTex.SampleLevel(PointClampSampler, sampleUV, 0).rgb;
	float3 blurred = BlurredTex.SampleLevel(LinearClampSampler, sampleUV, 0).rgb;

	// Stabilise the focus boundary. The depth (and thus the CoC) reflects the jittered
	// camera each frame, so at geometry silhouettes the sharp<->blur boundary crawls by
	// ~1px frame-to-frame under TAA/DLSS (the colour is already resolved, but the CoC is
	// not). Point-sampling the CoC makes that a hard, shimmering edge. We instead gather
	// |CoC| with a gaussian over a small radius so the boundary becomes a soft gradient:
	// a sub-pixel crawl inside a multi-pixel ramp is imperceptible, while in-focus regions
	// (CoC 0) stay 0 and sharp. Radius scales with the disc so big blur => softer edge.
	float coc;
	{
		// 7x7 taps at ~2px spacing -> softens the boundary over ~+-6px. The gentler
		// gaussian falloff (0.25) spreads weight across the wider kernel rather than
		// collapsing back to the centre. Linear sampling fills between taps.
		const float spacingPx = 2.0;
		float cocSum = 0.0;
		float wSum = 0.0;
		[unroll] for (int y = -3; y <= 3; ++y)
		{
			[unroll] for (int x = -3; x <= 3; ++x)
			{
				float2 off = float2(x, y) * spacingPx * RcpFullRes;
				float w = exp2(-(float)(x * x + y * y) * 0.25);
				cocSum += abs(CoCTex.SampleLevel(LinearClampSampler, ClampUV(uv + off), 0)) * w;
				wSum += w;
			}
		}
		coc = cocSum / wSum;
	}

	// ADOF blend: disc radius in full-res pixels -> linearstep(0.25, 1.0)^0.5.
	float radiusPx = abs(CoC2BlurRadius(coc).x * FullRes.x);
	float blend = saturate((radiusPx - DISCRADIUS_LOWER) / (DISCRADIUS_UPPER - DISCRADIUS_LOWER));
	blend = pow(blend, DISCRADIUS_CURVE);

	float3 result = lerp(original, blurred, blend);

	// Alpha carries the gaussian post-blur width (ADOF: saturate(|CoC| * GAUSSIAN_BUILDUP_MULT)).
	CompositeOut[dtid.xy] = float4(result, saturate(coc * GAUSSIAN_BUILDUP_MULT));
}
