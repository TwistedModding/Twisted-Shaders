// Lists the lights that touch each cluster. Every group first narrows the lights down to those that touch the box around
// its clusters, then each cluster tests only these.

#include "LightLimitFix/ClusterGrid.hlsli"

StructuredBuffer<float4> LightBounds : register(t0);

RWStructuredBuffer<uint> ClusterCounters : register(u0);
RWStructuredBuffer<uint> LightIndexList : register(u1);
RWStructuredBuffer<LightGrid> Grid : register(u2);

#define GROUP_X 8
#define GROUP_Y 8
#define GROUP_Z 4
#define GROUP_SIZE (GROUP_X * GROUP_Y * GROUP_Z)
#define LIGHT_WORDS (MAX_LIGHTS / 32)

groupshared uint groupLights[LIGHT_WORDS];
groupshared uint groupLargest;
groupshared uint groupOccupied;

bool Touches(uint light, ViewBounds bounds)
{
	const float4 sphere = LightBounds[light];
	const float3 offset = clamp(sphere.xyz, bounds.low, bounds.high) - sphere.xyz;
	return dot(offset, offset) <= sphere.w;
}

[numthreads(GROUP_X, GROUP_Y, GROUP_Z)] void main(uint3 groupId : SV_GroupID, uint3 cluster : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	const uint wordCount = (LightCount + 31) / 32;
	for (uint clear = groupIndex; clear < wordCount; clear += GROUP_SIZE)
		groupLights[clear] = 0;
	if (groupIndex == 0) {
		groupLargest = 0;
		groupOccupied = 0;
	}
	GroupMemoryBarrierWithGroupSync();

	const uint3 groupFirst = groupId * uint3(GROUP_X, GROUP_Y, GROUP_Z);
	const ViewBounds groupBounds = GetClusterBounds(groupFirst, min(groupFirst + uint3(GROUP_X, GROUP_Y, GROUP_Z), ClusterSize));
	for (uint light = groupIndex; light < LightCount; light += GROUP_SIZE) {
		if (Touches(light, groupBounds))
			InterlockedOr(groupLights[light / 32], 1u << (light % 32));
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(cluster < ClusterSize)) {
		const ViewBounds bounds = GetClusterBounds(cluster, cluster + 1);
		uint word;
		uint count = 0;
		[loop] for (word = 0; word < wordCount; ++word)
		{
			uint bits = groupLights[word];
			[loop] while (bits)
			{
				const uint candidate = firstbitlow(bits);
				bits &= bits - 1;
				count += Touches(word * 32 + candidate, bounds) ? 1 : 0;
			}
		}

		uint offset = 0;
		if (count > 0) {
			// The full demand, by which the list is grown
			InterlockedAdd(ClusterCounters[COUNTER_INDICES], count);
			InterlockedMax(groupLargest, count);
			InterlockedAdd(groupOccupied, 1);

			count = min(count, ClusterLightLimit);
			InterlockedAdd(ClusterCounters[COUNTER_LISTED], count, offset);
		}

		uint capacity, stride;
		LightIndexList.GetDimensions(capacity, stride);
		count = min(count, capacity - min(offset, capacity));

		LightGrid entry;
		entry.offset = offset;
		entry.lightCount = count;
		Grid[cluster.x + ClusterSize.x * (cluster.y + ClusterSize.y * cluster.z)] = entry;

		uint written = 0;
		[loop] for (word = 0; word < wordCount && written < count; ++word)
		{
			uint bits = groupLights[word];
			[loop] while (bits && written < count)
			{
				const uint candidate = word * 32 + firstbitlow(bits);
				bits &= bits - 1;
				if (Touches(candidate, bounds))
					LightIndexList[offset + written++] = candidate;
			}
		}
	}

	GroupMemoryBarrierWithGroupSync();
	if (groupIndex == 0 && groupOccupied > 0) {
		InterlockedMax(ClusterCounters[COUNTER_LARGEST_CLUSTER], groupLargest);
		InterlockedAdd(ClusterCounters[COUNTER_OCCUPIED_CLUSTERS], groupOccupied);
	}
}
