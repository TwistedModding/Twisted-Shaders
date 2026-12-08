#ifndef __BODY_FLUIDS_DEBUG_HLSLI__
#define __BODY_FLUIDS_DEBUG_HLSLI__

namespace BodyFluids
{
	static const uint DebugViewShift = 17u;

	float3 DebugColor(uint mode, Layer layer, float rawDepth, float viewDepth, int2 pixel, float2 screenUV, float3 specular)
	{
		float surface = viewDepth;
#	if !defined(BODY_FLUIDS_VOLUME)
		surface += FrameBuffer::WorldToView(layer.Normal, false).z * layer.Thickness;
#	endif
		switch (mode) {
		case 1:
			return float3(0.32, 0.78, 1.0);
		case 2:
			return float3(0.68, 0.81, 0.91) * (0.25 + 0.75 * abs(FrameBuffer::WorldToView(layer.Normal, false).z));
		case 3:
			return rawDepth.xxx;
		case 4:
			return saturate(log2(1.0 + max(surface, 0.0)) / 12.0).xxx;
		case 5:
			return (1.0 - exp(-4.0 * layer.Thickness)).xxx;
		case 6:
			return 0.5 + 0.5 * FrameBuffer::WorldToView(layer.Normal, false);
		case 7:
			return layer.Roughness.xxx;
		case 8:
			return specular;
		case 9:
			return (1.0 - layer.Milky).xxx;
		case 10: {
			float sceneRaw = SharedData::DepthTexture.Load(int3(pixel, 0)).x;
			if (sceneRaw <= 0.0 || sceneRaw >= 1.0)
				return float3(0.5, 0.0, 0.5);
			float2 ndc = screenUV * float2(2.0, -2.0) + float2(-1.0, 1.0);
			float4 scene = mul(FrameBuffer::CameraProjInverse, float4(ndc, sceneRaw, 1.0));
			if (abs(scene.w) < 1e-8 || !all(isfinite(scene)))
				return float3(0.5, 0.0, 0.5);
			float delta = scene.z / scene.w - surface;
			return float3(saturate(-delta), 1.0 - saturate(abs(delta) * 5.0), saturate(delta));
		}
		default:
			return 0.0;
		}
	}

}

#endif
