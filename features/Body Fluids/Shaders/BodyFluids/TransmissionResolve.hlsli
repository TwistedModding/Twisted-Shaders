#ifndef BODY_FLUIDS_TRANSMISSION_RESOLVE_HLSLI
#define BODY_FLUIDS_TRANSMISSION_RESOLVE_HLSLI

Texture2D<float4> SceneColor : register(t0);
Texture2D<float4> FluidRadiance : register(t1);
Texture2D<float4> FluidRayMotion : register(t2);
Texture2D<float> FluidDepth : register(t3);
Texture2D<float> OpaqueDepth : register(t4);

RWTexture2D<float4> CompositeColor : register(u0);
RWTexture2D<float2> CompositeMotion : register(u1);

cbuffer FluidTransmissionConstants : register(b0)
{
	uint2 Resolution;
	uint ReverseZ;
	uint WriteMotion;
};

bool FluidIsVisible(float fluidDepth, float opaqueDepth)
{
	return ReverseZ != 0 ? fluidDepth >= opaqueDepth : fluidDepth <= opaqueDepth;
}

float3 RefractBackground(uint2 pixel, float2 offset, float depth, float3 fallback)
{
	float2 position = float2(pixel) + clamp(offset * Resolution, -12.0, 12.0);
	int2 low = int2(floor(position));
	float2 share = frac(position);
	float3 color = 0.0;
	float total = 0.0;
	[unroll] for (int y = 0; y < 2; ++y) {
		[unroll] for (int x = 0; x < 2; ++x) {
			int2 tap = clamp(low + int2(x, y), int2(0, 0), int2(Resolution) - 1);
			float weight = (x == 0 ? 1.0 - share.x : share.x) * (y == 0 ? 1.0 - share.y : share.y);
			if (weight > 0.0 && FluidIsVisible(depth, OpaqueDepth[tap])) {
				color += weight * DecodeFluidScene(SceneColor[tap].rgb);
				total += weight;
			}
		}
	}
	// Keep the straight-through sample where the shifted footprint hits a foreground surface.
	return color + (1.0 - total) * fallback;
}

[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
	if (any(pixel >= Resolution))
		return;
	float4 fluid = FluidRadiance[pixel];
	if (fluid.a < 0.0)
		return;
	float depth = FluidDepth[pixel];
	if (!FluidIsVisible(depth, OpaqueDepth[pixel]))
		return;
	float4 background = SceneColor[pixel];
	float4 rayMotion = FluidRayMotion[pixel];
	float3 behind = RefractBackground(pixel, rayMotion.xy, depth, DecodeFluidScene(background.rgb));
	float3 color = DecodeFluidRadiance(fluid.rgb) + fluid.a * behind;
	CompositeColor[pixel] = float4(EncodeFluidScene(color), background.a);
	if (WriteMotion != 0 && fluid.a < 0.5)
		CompositeMotion[pixel] = rayMotion.zw;
}

#endif
