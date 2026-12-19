// Places the registered lights relative to the camera and finds those that reach into the view.

#include "LightLimitFix/ClusterGrid.hlsli"

StructuredBuffer<Light> RegisteredLights : register(t0);  // positionWS is absolute

RWStructuredBuffer<Light> Lights : register(u0);
RWStructuredBuffer<float4> LightBounds : register(u1);  // View space centre and squared radius, -1 when out of view
RWStructuredBuffer<uint> ClusterCounters : register(u2);

#define GROUP_SIZE 64

groupshared uint groupVisible;

bool ReachesView(float3 position, float radius)
{
	const float2 rayA = GetViewRay(0.0);
	const float2 rayB = GetViewRay(1.0);
	const float2 lowRay = min(rayA, rayB);
	const float2 highRay = max(rayA, rayB);
	const float2 lowDistance = (position.xy - lowRay * position.z) * rsqrt(1.0 + lowRay * lowRay);
	const float2 highDistance = (highRay * position.z - position.xy) * rsqrt(1.0 + highRay * highRay);
	return all(min(lowDistance, highDistance) >= -radius) && position.z + radius >= LightsNear && position.z - radius <= LightsFar;
}

[numthreads(GROUP_SIZE, 1, 1)] void main(uint index : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0)
		groupVisible = 0;
	GroupMemoryBarrierWithGroupSync();

	if (index < LightCount) {
		Light light = RegisteredLights[index];
		light.positionWS.xyz -= EyePosition;
		Lights[index] = light;

		const float3 positionVS = FrameBuffer::WorldToView(light.positionWS.xyz);
		// A unit of slack covers rounding at the edges of the view
		const bool visible = light.radius > 0.0 && ReachesView(positionVS, light.radius + 1.0);
		LightBounds[index] = float4(positionVS, visible ? light.radius * light.radius : -1.0);
		if (visible)
			InterlockedAdd(groupVisible, 1);
	}

	GroupMemoryBarrierWithGroupSync();
	if (groupIndex == 0 && groupVisible > 0)
		InterlockedAdd(ClusterCounters[COUNTER_VISIBLE_LIGHTS], groupVisible);
}
