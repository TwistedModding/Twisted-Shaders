#include "GPUShadows/Culling.hlsli"

StructuredBuffer<GPUShadows::Instance> Instances : register(t0);
StructuredBuffer<GPUShadows::Cluster> Clusters : register(t1);
StructuredBuffer<uint2> Chunks : register(t2);
ByteAddressBuffer ChunkArgs : register(t3);

RWStructuredBuffer<GPUShadows::VisibleCluster> VisibleClusters : register(u0);
RWByteAddressBuffer DrawArgs : register(u1);

// Gives every cluster the shadow map can see its place in the index buffer, inside the range of its batch
[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
	uint chunkIndex = group.y * GPUShadows::kIndirectGroupsX + group.x;
	if (chunkIndex >= ChunkArgs.Load(GPUShadows::kRecordCountOffset))
		return;
	uint2 chunk = Chunks[chunkIndex];
	GPUShadows::Instance instance = Instances[chunk.x];
	uint clusterIndex = chunk.y + thread;
	if (clusterIndex >= instance.ClusterCount)
		return;
	GPUShadows::Cluster cluster = Clusters[instance.FirstCluster + clusterIndex];

	// Bones and wind move vertices out of their cluster's sphere; those instances were tested as a whole
	if (!(instance.Flags & (GPUShadows::kSkin | GPUShadows::kSway)) && instance.ClusterCount > 1) {
		float4 center = float4(cluster.Bound.xyz, 1);
		float4 sphere;
		sphere.x = dot(instance.World[0], center);
		sphere.y = dot(instance.World[1], center);
		sphere.z = dot(instance.World[2], center);
		sphere.w = cluster.Bound.w * length(instance.World[0].xyz);
		if (!GPUShadows::IsVisible(sphere))
			return;
	}

	uint args = GPUShadows::kDrawArgsOffset + instance.Batch * GPUShadows::kDrawArgsStride;
	GPUShadows::VisibleCluster visible;
	visible.Instance = chunk.x;
	visible.FirstSourceIndex = cluster.FirstIndex;
	visible.TriangleCount = cluster.TriangleCount;
	DrawArgs.InterlockedAdd(args + GPUShadows::kDrawIndexCountOffset, cluster.TriangleCount * 3, visible.FirstIndex);
	visible.FirstIndex += DrawArgs.Load(args + GPUShadows::kDrawStartIndexOffset);
	VisibleClusters[GPUShadows::ReserveRecords(DrawArgs, 1)] = visible;
}
