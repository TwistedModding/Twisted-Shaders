#include "GPUShadows/Common.hlsli"

StructuredBuffer<GPUShadows::VisibleCluster> VisibleClusters : register(t0);
ByteAddressBuffer DrawArgs : register(t1);
ByteAddressBuffer MeshIndices : register(t2);

RWByteAddressBuffer Indices : register(u0);

uint LoadMeshIndex(uint index)
{
	return (MeshIndices.Load((index / 2) * 4) >> ((index % 2) * 16)) & 0xFFFF;
}

// Writes the triangles of one cluster. An index holds the instance above and the mesh's own vertex below.
[numthreads(GPUShadows::kClusterTriangles, 1, 1)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex) {
	uint record = group.y * GPUShadows::kIndirectGroupsX + group.x;
	if (record >= DrawArgs.Load(GPUShadows::kRecordCountOffset))
		return;
	GPUShadows::VisibleCluster cluster = VisibleClusters[record];
	if (thread >= cluster.TriangleCount)
		return;
	uint source = cluster.FirstSourceIndex + thread * 3;
	uint3 vertices = uint3(LoadMeshIndex(source), LoadMeshIndex(source + 1), LoadMeshIndex(source + 2));
	Indices.Store3((cluster.FirstIndex + thread * 3) * 4, vertices | (cluster.Instance << 16));
}
