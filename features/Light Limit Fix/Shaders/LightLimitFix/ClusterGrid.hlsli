#ifndef __LLF_CLUSTER_GRID_DEPENDENCY_HLSL__
#define __LLF_CLUSTER_GRID_DEPENDENCY_HLSL__

#include "Common/FrameBuffer.hlsli"
#include "LightLimitFix/Common.hlsli"

// Mirrors LightLimitFix::MAX_LIGHTS
#define MAX_LIGHTS 8192

// Mirrors LightLimitFix::ClusterCB
cbuffer ClusterCB : register(b0)
{
	uint3 ClusterSize;
	uint LightCount;  // Slots in use, empty ones included
	float3 EyePosition;
	float LightsNear;
	float LightsFar;
	uint ClusterLightLimit;  // Most lights listed in one cluster
	uint2 pad0;
}

// Elements of ClusterCounters. Mirrors LightLimitFix::ClusterCounter.
static const uint COUNTER_INDICES = 0;
static const uint COUNTER_VISIBLE_LIGHTS = 1;
static const uint COUNTER_LARGEST_CLUSTER = 2;
static const uint COUNTER_OCCUPIED_CLUSTERS = 3;
static const uint COUNTER_LISTED = 4;

// Where the view ray through a texture coordinate is at view depth 1
float2 GetViewRay(float2 texcoord)
{
	float4 position = mul(FrameBuffer::CameraProjInverse, float4(texcoord.x * 2.0 - 1.0, 1.0 - texcoord.y * 2.0, 1.0, 1.0));
	return position.xy / position.z;
}

float GetSliceDepth(uint slice)
{
	return LightsNear * pow(abs(LightsFar / LightsNear), slice / float(ClusterSize.z));
}

struct ViewBounds
{
	float3 low;
	float3 high;
};

// The view space box around the clusters from first up to, not including, last
ViewBounds GetClusterBounds(uint3 first, uint3 last)
{
	const float2 rayA = GetViewRay(first.xy / float2(ClusterSize.xy));
	const float2 rayB = GetViewRay(last.xy / float2(ClusterSize.xy));
	const float nearDepth = GetSliceDepth(first.z);
	const float farDepth = GetSliceDepth(last.z);
	const float2 lowRay = min(rayA, rayB);
	const float2 highRay = max(rayA, rayB);

	ViewBounds bounds;
	bounds.low = float3(min(lowRay * nearDepth, lowRay * farDepth), nearDepth);
	bounds.high = float3(max(highRay * nearDepth, highRay * farDepth), farDepth);
	return bounds;
}

#endif  //__LLF_CLUSTER_GRID_DEPENDENCY_HLSL__
