#ifndef __GPU_SHADOWS_COMMON_HLSLI__
#define __GPU_SHADOWS_COMMON_HLSLI__

/**
 * Records shared by the culling, index generation and caster shaders.
 * Mirrors src/Features/GPUShadows/GeometryPool.h and CasterRenderer.h.
 */
namespace GPUShadows
{
	static const uint kClusterTriangles = 128;
	static const uint kClustersPerChunk = 64;
	static const uint kIndirectGroupsX = 64;

	// Vertex layout bits, kept after the position in this order
	static const uint kTexCoord = 1 << 0;
	static const uint kColor = 1 << 1;
	static const uint kNormal = 1 << 2;
	static const uint kSkin = 1 << 3;

	// Instance flags
	static const uint kLayoutMask = 0xF;
	static const uint kStrideShift = 8;
	static const uint kStrideMask = 0xFF;
	static const uint kSway = 1 << 16;
	static const uint kVolumetricOnly = 1 << 17;

	// Which casters a pass draws
	static const uint kSetVolumetricOnly = 1;
	static const uint kSetAll = 2;

	struct Instance
	{
		float4 World[3];  // rotation times scale, translation in w
		float4 Bound;     // world space sphere
		float4 TexCoordOffsetScale;
		uint FirstVertexWord;
		uint Flags;
		uint FirstCluster;
		uint ClusterCount;
		uint Batch;
		uint Deformation;  // first bone row, or the tree's sway record
		float AlphaReference;
		uint Padding;
	};

	struct Cluster
	{
		float4 Bound;  // mesh space sphere
		uint FirstIndex;
		uint TriangleCount;
	};

	struct VisibleCluster
	{
		uint Instance;
		uint FirstSourceIndex;
		uint TriangleCount;
		uint FirstIndex;
	};

	// Layout of both argument buffers: a dispatch, the number of records it covers, then the draws
	static const uint kDispatchGroupsYOffset = 4;
	static const uint kRecordCountOffset = 12;
	static const uint kDrawArgsOffset = 16;
	static const uint kDrawArgsStride = 20;
	static const uint kDrawIndexCountOffset = 0;
	static const uint kDrawStartIndexOffset = 8;

	/** @brief Reserves records for an indirect dispatch that spreads its groups over X and Y. @return The first one. */
	uint ReserveRecords(RWByteAddressBuffer args, uint count)
	{
		uint first;
		args.InterlockedAdd(kRecordCountOffset, count, first);
		args.InterlockedMax(kDispatchGroupsYOffset, (first + count + kIndirectGroupsX - 1) / kIndirectGroupsX);
		return first;
	}
}

#endif
