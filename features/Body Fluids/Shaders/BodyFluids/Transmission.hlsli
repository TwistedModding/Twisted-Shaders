#ifndef BODY_FLUIDS_TRANSMISSION_HLSLI
#define BODY_FLUIDS_TRANSMISSION_HLSLI

namespace FluidOptics
{
	static const float RelativeIOR = 1.0 / 1.36;
	static const float Absorption = 0.79;

	float Transmission(float scattering, float depth, float reflectance)
	{
		return (1.0 - saturate(scattering)) * exp(-Absorption * max(depth, 0.0)) * (1.0 - saturate(reflectance));
	}

	float2 RefractionUV(float3 position, float3 incident, float3 normal, float depth, float4x4 viewProjection)
	{
		float3 offset = (refract(incident, normal, RelativeIOR) - incident) * depth;
		float4 start = mul(viewProjection, float4(position, 1.0));
		float4 end = mul(viewProjection, float4(position + offset, 1.0));
		if (min(start.w, end.w) <= 1e-5)
			return 0.0;
		return (end.xy / end.w - start.xy / start.w) * float2(0.5, -0.5);
	}
}

#endif
