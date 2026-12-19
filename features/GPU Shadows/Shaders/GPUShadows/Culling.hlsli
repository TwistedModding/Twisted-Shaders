#ifndef __GPU_SHADOWS_CULLING_HLSLI__
#define __GPU_SHADOWS_CULLING_HLSLI__

#include "GPUShadows/Common.hlsli"

namespace GPUShadows
{
	// Mirrors CullConstants in CasterRenderer.cpp
	cbuffer CullConstants : register(b0)
	{
		float4 Planes[6];  // normal in xyz, distance in w, facing into the volume
		float4 Reach;      // sphere, unused without a radius
		uint ActivePlanes;
		uint InstanceCount;
		uint CasterSet;
		uint CullPadding;
	};

	/**
	 * The engine's own test against the map's culling planes. A cascade's are open towards the sun, so a caster behind
	 * the view or above the cascade is kept for as long as its shadow can fall inside.
	 */
	bool IsVisible(float4 sphere)
	{
		if (Reach.w > 0 && distance(Reach.xyz, sphere.xyz) >= Reach.w + sphere.w)
			return false;
		[unroll] for (uint i = 0; i < 6; ++i)
		{
			if ((ActivePlanes & (1u << i)) && dot(Planes[i].xyz, sphere.xyz) - Planes[i].w <= -sphere.w)
				return false;
		}
		return true;
	}

	bool IsInSet(uint flags)
	{
		return CasterSet == kSetAll || ((flags & kVolumetricOnly) != 0) == (CasterSet == kSetVolumetricOnly);
	}
}

#endif
