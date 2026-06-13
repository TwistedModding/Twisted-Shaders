// Bokeh gather pass — blur resolution. Faithful compute port of ADOF PS_DoF_Main: a
// polygonal disc gather whose ring count scales with the circle of confusion. Samples
// only contribute when their own |CoC| is at least the centre's per-ring CoC, which keeps
// sharp foreground edges from bleeding into the background. The gather is HDR and the
// max-blend (BokehIntensity) restores bright bokeh highlights — the ADOF signature look.

#include "CustomDoF/Common.hlsli"

Texture2D<float4> HalfColorTex : register(t0);
RWTexture2D<float4> BokehOut : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (dtid.x >= HalfActiveWidth || dtid.y >= HalfActiveHeight)
		return;

	float2 uv = (dtid.xy + 0.5) * RcpHalfRes;

	float4 center = HalfColorTex.SampleLevel(LinearClampSampler, ClampUV(uv), 0);
	float4 bokehSum = center;
	float4 bokehMax = center;
	float weightSum = 1.0;

	float coc = abs(center.a);
	float2 bokehRadius = CoC2BlurRadius(coc);  // UV-space disc radius (anamorph/aspect baked in)

	// Skip pixels with a negligible disc — they stay sharp (ADOF: radius < 0.25/width).
	if (bokehRadius.x < 0.25 * RcpFullRes.x) {
		BokehOut[dtid.xy] = center;
		return;
	}

	// Spatial-only ring dither (static checkerboard) breaks up banding between quality
	// steps without changing frame-to-frame (no temporal resolve here to absorb it).
	float jitter = fmod((float)(dtid.x + dtid.y), 2.0) * 0.5;
	float nRings = lerp(1.0, (float)ShapeQuality, saturate(coc)) + jitter;
	nRings = max(nRings, 1.0);

	bokehRadius /= nRings;
	coc /= nRings;

	[loop] for (int v = 0; v < ShapeVertices; v++)
	{
		float2 vA = ShapeVertex(v);
		float2 vB = ShapeVertex(v + 1);

		[loop] for (float ring = 1.0; ring <= nRings; ring += 1.0)
		{
			[loop] for (float s = 0.0; s < ring; s += 1.0)
			{
				float2 offset = lerp(vA, vB, s / ring);
				offset = ApplyRoundness(offset);

				float2 sampleUV = uv + offset * (bokehRadius * ring);
				float4 tap = HalfColorTex.SampleLevel(LinearClampSampler, ClampUV(sampleUV), 0);

				// Only gather from samples at least as blurred as this ring expects.
				float w = saturate(1e6 * (abs(tap.a) - coc * ring) + 1.0);

				tap.rgb *= w;
				weightSum += w;
				bokehSum += tap;
				bokehMax = max(bokehMax, tap);
			}
		}
	}

	float4 result = lerp(bokehSum / weightSum, bokehMax, BokehIntensity * saturate(coc * nRings * 4.0));
	result.a = center.a;  // carry signed CoC for the gaussian + composite passes

	BokehOut[dtid.xy] = result;
}
