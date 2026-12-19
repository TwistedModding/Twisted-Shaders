// Copies one freshly rendered engine shadow map into its tile of the Light Limit Fix local shadow atlas, min-downsampling
// when the tile is smaller than the engine map so occluders never shrink. A map of the moving casters alone is joined with
// the stored one of the still casters. Also sums up the copied depths, by which the CPU later tells whether anything in the
// map has moved.

Texture2DArray<float> SourceShadowMaps : register(t0);
Texture2DArray<float> StillShadowMaps : register(t1);
RWTexture2DArray<float> Atlas : register(u0);
RWStructuredBuffer<uint> Signatures : register(u1);

// Mirrors LightLimitFix::LocalShadowCopyCB
cbuffer CopyCB : register(b0)
{
	uint SourceSlice;
	uint TargetSlice;
	uint Scale;       // Power of two: source texels per atlas texel per axis.
	uint StillSlice;  // NO_STILL without one
	uint2 TargetOffset;
	uint2 StillOffset;
	uint2 RegionOffset;  // The part of the tile to copy, in atlas texels
	uint2 RegionSize;
	uint SignatureIndex;
	uint3 pad0;
}

#define NO_STILL 0xFFFFFFFF

#define GROUP_SIZE 8

groupshared float g_scratchDepths[GROUP_SIZE][GROUP_SIZE];
groupshared uint g_signature;

// Each thread min-reduces its own footprint, then the group tree-reduces until one thread per atlas texel remains.
[numthreads(GROUP_SIZE, GROUP_SIZE, 1)] void main(uint2 dispatchThreadId : SV_DispatchThreadID, uint2 groupThreadId : SV_GroupThreadID) {
	const uint footprint = max(Scale / GROUP_SIZE, 1);
	const uint threadsPerTexel = Scale / footprint;
	const uint2 sourceBase = RegionOffset * Scale + dispatchThreadId * footprint;

	float depth = 1.0;
	for (uint y = 0; y < footprint; y++) {
		for (uint x = 0; x < footprint; x++) {
			depth = min(depth, SourceShadowMaps.Load(int4(sourceBase + uint2(x, y), SourceSlice, 0)));
		}
	}
	g_scratchDepths[groupThreadId.x][groupThreadId.y] = depth;
	if (all(groupThreadId == 0))
		g_signature = 0;

	for (uint stride = 1; stride < threadsPerTexel; stride *= 2) {
		GroupMemoryBarrierWithGroupSync();
		[branch] if (all(groupThreadId % (stride * 2) == 0))
		{
			float right = g_scratchDepths[groupThreadId.x + stride][groupThreadId.y];
			float bottom = g_scratchDepths[groupThreadId.x][groupThreadId.y + stride];
			float corner = g_scratchDepths[groupThreadId.x + stride][groupThreadId.y + stride];
			depth = min(min(depth, right), min(bottom, corner));
			g_scratchDepths[groupThreadId.x][groupThreadId.y] = depth;
		}
	}
	GroupMemoryBarrierWithGroupSync();

	const uint2 target = sourceBase / Scale;
	if (all(groupThreadId % threadsPerTexel == 0) && all(target < RegionOffset + RegionSize)) {
		if (StillSlice != NO_STILL)
			depth = min(depth, StillShadowMaps.Load(int4(StillOffset + target, StillSlice, 0)));
		Atlas[uint3(TargetOffset + target, TargetSlice)] = depth;
		// Odd weights that differ per texel, so moved depths change the sum
		const uint weight = ((target.x * 73856093u) ^ (target.y * 19349663u)) | 1u;
		InterlockedAdd(g_signature, (uint)(depth * 65535.0 + 0.5) * weight);
	}
	GroupMemoryBarrierWithGroupSync();

	if (all(groupThreadId == 0))
		InterlockedAdd(Signatures[SignatureIndex], g_signature);
}
