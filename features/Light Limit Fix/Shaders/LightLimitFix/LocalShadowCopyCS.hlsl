// Copies one freshly rendered engine shadow map into its tile of the Light Limit Fix local shadow atlas, min-downsampling
// when the tile is smaller than the engine map so occluders never shrink. A map of the moving casters alone is joined with
// the stored one of the still casters. Also sums up the copied depths, by which the CPU later tells whether anything in the
// map has moved.

SamplerState LinearClamp : register(s0);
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
	uint Paired;  // 0 = group reduction, 1 = block loads, 2 = gather
	uint2 pad0;
}

#define NO_STILL 0xFFFFFFFF

#define GROUP_SIZE 8

groupshared float g_scratchDepths[GROUP_SIZE * GROUP_SIZE];
groupshared uint g_signature;

uint WriteDepth(uint2 target, float depth)
{
	if (StillSlice != NO_STILL)
		depth = min(depth, StillShadowMaps.Load(int4(StillOffset + target, StillSlice, 0)));
	Atlas[uint3(TargetOffset + target, TargetSlice)] = depth;
	// Odd weights that differ per texel, so moved depths change the sum
	const uint weight = ((target.x * 73856093u) ^ (target.y * 19349663u)) | 1u;
	return (uint)(depth * 65535.0 + 0.5) * weight;
}

float4 LoadQuad(uint2 base)
{
	float4 z;
	[unroll] for (uint i = 0; i < 4; ++i)
		z[i] = SourceShadowMaps.Load(int4(base + uint2(i & 1, i >> 1), SourceSlice, 0));
	return z;
}

// Each thread min-reduces its own footprint, then the group tree-reduces until one thread per atlas texel remains.
[numthreads(GROUP_SIZE, GROUP_SIZE, 1)] void main(uint2 dispatchThreadId : SV_DispatchThreadID, uint2 groupThreadId : SV_GroupThreadID, uint index : SV_GroupIndex) {
	// Reduce a quarter-size tile in registers instead of sharing a 4x4 block across 16 threads.
	[branch] if (Paired) {
		if (index == 0)
			g_signature = 0;
		GroupMemoryBarrierWithGroupSync();
		const uint width = Scale == 1 ? 2 : 1;
		const uint2 offset = dispatchThreadId * width;
		if (all(offset < RegionSize)) {
			const uint2 target = RegionOffset + offset;
			const uint2 base = target * Scale;
			float4 depths;
			[branch] if (Paired == 2) {
				uint w, h, layers;
				SourceShadowMaps.GetDimensions(w, h, layers);
				// Gather at the center of the quad, in row-major texel order.
				depths = SourceShadowMaps.GatherRed(LinearClamp, float3((base + 1) / float2(w, h), SourceSlice)).wzxy;
			} else {
				depths = LoadQuad(base);
			}

			depths = min(1.0, depths);
			uint signature = 0;
			[branch] if (Scale == 1) {
				[unroll] for (uint j = 0; j < 4; ++j)
					signature += WriteDepth(target + uint2(j & 1, j >> 1), depths[j]);
			} else {
				[branch] if (Scale == 4) {
					[unroll] for (uint k = 1; k < 4; ++k)
						depths = min(depths, LoadQuad(base + 2 * uint2(k & 1, k >> 1)));
				}
				signature = WriteDepth(target, min(min(depths.x, depths.y), min(depths.z, depths.w)));
			}
			InterlockedAdd(g_signature, signature);
		}
		GroupMemoryBarrierWithGroupSync();
		if (index == 0)
			InterlockedAdd(Signatures[SignatureIndex], g_signature);
		return;
	}

	const uint footprint = max(Scale / GROUP_SIZE, 1);
	const uint threadsPerTexel = min(Scale, GROUP_SIZE);
	const uint2 sourceBase = RegionOffset * Scale + dispatchThreadId * footprint;

	float depth = 1.0;
	for (uint y = 0; y < footprint; y++) {
		for (uint x = 0; x < footprint; x++) {
			depth = min(depth, SourceShadowMaps.Load(int4(sourceBase + uint2(x, y), SourceSlice, 0)));
		}
	}
	g_scratchDepths[index] = depth;
	if (index == 0)
		g_signature = 0;

	[unroll] for (uint stride = 1; stride < GROUP_SIZE; stride *= 2) {
		if (stride >= threadsPerTexel)
			break;
		GroupMemoryBarrierWithGroupSync();
		[branch] if (all((groupThreadId & (stride * 2 - 1)) == 0))
		{
			float right = g_scratchDepths[index + stride];
			float bottom = g_scratchDepths[index + stride * GROUP_SIZE];
			float corner = g_scratchDepths[index + stride * (GROUP_SIZE + 1)];
			depth = min(min(depth, right), min(bottom, corner));
			g_scratchDepths[index] = depth;
		}
	}
	if (threadsPerTexel == 1)
		GroupMemoryBarrierWithGroupSync();

	const uint2 target = RegionOffset + (dispatchThreadId >> firstbithigh(threadsPerTexel));
	if (all((groupThreadId & (threadsPerTexel - 1)) == 0) && all(target < RegionOffset + RegionSize)) {
		const uint signature = WriteDepth(target, depth);
		InterlockedAdd(g_signature, signature);
	}
	GroupMemoryBarrierWithGroupSync();

	if (index == 0)
		InterlockedAdd(Signatures[SignatureIndex], g_signature);
}
