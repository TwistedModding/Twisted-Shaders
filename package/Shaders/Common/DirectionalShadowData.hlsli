#ifndef __DIRECTIONAL_SHADOW_DATA_HLSLI__
#define __DIRECTIONAL_SHADOW_DATA_HLSLI__

// Mirrors Deferred::DirectionalShadowLightData, uploaded once per frame by Deferred::CopyShadowLightData.
// Column-major float4x4 projections so HLSL `mul(proj, float4(pos, 1))` matches the
// XMMATRIX layout written by XMStoreFloat4x4 on the C++ side.
struct DirectionalShadowLightData
{
	column_major float4x4 ShadowProj[4];
	column_major float4x4 InvShadowProj[4];
	// View-space split distances, one lane per cascade. Lanes past CascadeCount repeat the last cascade.
	float4 EndSplitDistances;
	float4 StartSplitDistances;
	// The same planes as post-projection depth.
	float4 EndSplitDepths;
	float4 StartSplitDepths;
	// Fade-in weight per cascade; below 1 only while a cascade added by raising the count ramps in.
	float4 CascadeFade;
	uint CascadeCount;
	uint3 _pad0;
};

// Shaders with their own resource layout define this before including.
#ifndef DIRECTIONAL_SHADOW_LIGHTS_REGISTER
#	define DIRECTIONAL_SHADOW_LIGHTS_REGISTER t98
#endif

StructuredBuffer<DirectionalShadowLightData> DirectionalShadowLights : register(DIRECTIONAL_SHADOW_LIGHTS_REGISTER);

namespace DirectionalShadows
{
	// One lane of a per-cascade vector. Indexing the vector with a variable costs an indexable temp instead.
	float GetLane(float4 lanes, uint cascade)
	{
		return dot(lanes, float4(cascade == uint4(0, 1, 2, 3)));
	}

	// View-space distance at which the last cascade ends.
	float GetFarDistance(DirectionalShadowLightData shadowData)
	{
		return GetLane(shadowData.EndSplitDistances, max(shadowData.CascadeCount, 1u) - 1);
	}

	// The cascade containing `depth`. `depth` and the split planes must be in the same space.
	uint GetCascade(float4 endSplits, uint cascadeCount, float depth)
	{
		uint cascade = 0;
		[unroll] for (uint i = 1; i < 4; i++)
		{
			if (i < cascadeCount && depth > endSplits[i - 1])
				cascade = i;
		}
		return cascade;
	}

	// Picks the cascade containing `depth`, the next cascade, and how far `depth` is through
	// the band where the two overlap. `depth` and the split planes must be in the same space.
	// When there is nothing to blend toward, the secondary equals the primary and the blend is 0.
	void SelectCascades(float4 startSplits, float4 endSplits, uint cascadeCount, float depth,
		out uint primaryCascade, out uint secondaryCascade, out float blend)
	{
		cascadeCount = clamp(cascadeCount, 1u, 4u);
		primaryCascade = GetCascade(endSplits, cascadeCount, depth);
		secondaryCascade = min(primaryCascade + 1, cascadeCount - 1);
		blend = 0.0;
		if (secondaryCascade != primaryCascade) {
			float blendStart = GetLane(startSplits, secondaryCascade);
			blend = saturate((depth - blendStart) / max(GetLane(endSplits, primaryCascade) - blendStart, 1e-6));
		}
	}

	// View-space overload using the uploaded split distances.
	void SelectCascades(DirectionalShadowLightData shadowData, float viewDepth,
		out uint primaryCascade, out uint secondaryCascade, out float blend)
	{
		SelectCascades(shadowData.StartSplitDistances, shadowData.EndSplitDistances, shadowData.CascadeCount, viewDepth,
			primaryCascade, secondaryCascade, blend);
	}
}

#endif  // __DIRECTIONAL_SHADOW_DATA_HLSLI__
