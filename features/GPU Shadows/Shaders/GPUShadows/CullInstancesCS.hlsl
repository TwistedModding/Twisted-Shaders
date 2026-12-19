#include "GPUShadows/Culling.hlsli"

StructuredBuffer<GPUShadows::Instance> Instances : register(t0);
StructuredBuffer<uint> VisibleBits : register(t1);

RWStructuredBuffer<uint2> Chunks : register(u0);  // instance, first cluster of the chunk
RWByteAddressBuffer ChunkArgs : register(u1);

// Splits every instance the shadow map can see into chunks of clusters
[numthreads(64, 1, 1)] void main(uint id : SV_DispatchThreadID) {
	if (id >= GPUShadows::InstanceCount || !(VisibleBits[id / 32] & (1u << (id % 32))))
		return;
	GPUShadows::Instance instance = Instances[id];
	if (!GPUShadows::IsInSet(instance.Flags) || !GPUShadows::IsVisible(instance.Bound))
		return;

	uint count = (instance.ClusterCount + GPUShadows::kClustersPerChunk - 1) / GPUShadows::kClustersPerChunk;
	if (!count)
		return;
	uint first = GPUShadows::ReserveRecords(ChunkArgs, count);
	for (uint i = 0; i < count; ++i)
		Chunks[first + i] = uint2(id, i * GPUShadows::kClustersPerChunk);
}
