#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define LinearSampler defaultSampler
SamplerState defaultSampler : register(s0);

// DrawVolumetricRays binds Deferred's trilinear clamp sampler at s0.
#define PS_LINEAR_SHADOW_SAMPLER
#include "Common/ShadowSampling.hlsli"
#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif

struct VS_OUTPUT_POST
{
	float4 pos: SV_POSITION;
	float2 txcoord0: TEXCOORD0;
};

struct PS_OUTPUT
{
	float Scattering: SV_Target0;
	// Linear depth this texel raymarched with; the bilateral blur + upsample weight against it.
	float Depth: SV_Target1;
};

// Rays march no further than this (game units); a full-length ray reaches a visibility of 1
static const float MaxRayLength = 154117.64;
// Samples fade out with distance from the sun axis through the camera, reaching 0 at this radius
static const float RcpShadowCoverageRadiusSq = 1.0 / (262000.0 * 262000.0);

/** @brief Lit fraction of the view ray up to the pixel, scaled by how much of MaxRayLength it covers. */
float GetVolumetricRaysScattering(float3 positionMS, float noise, float3 cameraOffset)
{
	float pixelDistance = length(positionMS);
	float3 rayDirection = positionMS / max(pixelDistance, 1e-4);
	float rayLength = min(pixelDistance, MaxRayLength);
	float alongSun = dot(rayDirection, SharedData::SunDirection.xyz);
	float radialScale = max(dot(rayDirection, rayDirection) - alongSun * alongSun, 0.0) * RcpShadowCoverageRadiusSq;

	const uint sampleCount = SharedData::enbSettings.VolumetricRaysSampleCount;
	const float rcpSampleCount = 1.0 / float(sampleCount);

	float visibility = 0.0;

	[loop] for (uint i = 0; i < sampleCount; i++)
	{
		float distanceAlongRay = (float(i) + noise) * rcpSampleCount * rayLength;
		float3 samplePos = rayDirection * distanceAlongRay;

		float shadow = ShadowSampling::GetWorldShadow(samplePos, cameraOffset);
#ifdef PHYSICAL_SKY
		if (SharedData::physSkyData.enableVolumetricClouds)
			shadow *= PhysSky::GetDirlightTransmittance(samplePos + cameraOffset, LinearSampler, true).x;
#endif

		visibility += shadow * saturate(1.0 - distanceAlongRay * distanceAlongRay * radialScale);
	}

	return saturate(visibility * rcpSampleCount * rayLength / MaxRayLength);
}

PS_OUTPUT main(VS_OUTPUT_POST input)
{
	float2 uv = input.txcoord0;

	float depth = SharedData::GetDepth(uv);
	float4 positionCS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	float4 positionMS = mul(FrameBuffer::CameraViewProjInverse, positionCS);
	positionMS.xyz /= positionMS.w;

	float noise = Random::InterleavedGradientNoise(input.pos.xy, SharedData::FrameCount);
	float3 cameraOffset = FrameBuffer::CameraPosAdjust.xyz;

	PS_OUTPUT output;
	output.Scattering = GetVolumetricRaysScattering(positionMS.xyz, noise, cameraOffset);
	output.Depth = SharedData::GetScreenDepth(depth);
	return output;
}
