// Circle-of-confusion pass — full resolution. Writes a signed CoC per pixel
// (negative = near field, positive = far field) used by every later pass.
//
// Depth comes from the kMAIN depth that Upscaling::UpscaleDepth has already
// reconstructed to full output resolution (jitter-aware and temporally stable), so a
// straight 1:1 sample gives a crisp, stable focus mask. DepthUV applies the dynamic-res
// scale only on the render-res fallback path.

#include "CustomDoF/Common.hlsli"

Texture2D<float> DepthTex : register(t0);
Texture2D<float> FocusTex : register(t1);
RWTexture2D<float> CoCOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= ActiveWidth || dtid.y >= ActiveHeight)
		return;

	float2 uv = (dtid.xy + 0.5) * RcpFullRes;

	// ADOF "aggressive leak reduction": take the nearest depth in the 2x2 footprint so
	// foreground geometry expands its own CoC rather than the background's, limiting
	// sharp-background bleeding at silhouettes. Depth is monotonic in raw, so min(raw)
	// == min(linearised).
	float2 h = RcpFullRes * 0.5;
	float d0 = DepthTex.SampleLevel(PointClampSampler, DepthUV(uv + float2(-h.x, -h.y)), 0);
	float d1 = DepthTex.SampleLevel(PointClampSampler, DepthUV(uv + float2(h.x, -h.y)), 0);
	float d2 = DepthTex.SampleLevel(PointClampSampler, DepthUV(uv + float2(-h.x, h.y)), 0);
	float d3 = DepthTex.SampleLevel(PointClampSampler, DepthUV(uv + float2(h.x, h.y)), 0);
	float center = DepthTex.SampleLevel(PointClampSampler, DepthUV(uv), 0);
	float raw = lerp(min(min(d0, d1), min(d2, d3)), center, 0.001);

	float depthLin = LinearizeDepth(raw);          // ADOF normalised [0,1]
	float focusLin = FocusTex.Load(int3(0, 0, 0));  // already normalised by FocusCS

	// Base CoC against the (possibly target-racked) focal plane, then fold in any
	// additional split-diopter planes published by the TargetFocusNG broker.
	CoCOut[dtid.xy] = MultiTargetCoC(depthLin, CircleOfConfusion(depthLin, focusLin));
}
