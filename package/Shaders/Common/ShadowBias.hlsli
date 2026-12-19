#ifndef __SHADOW_BIAS_DEPENDENCY_HLSL__
#define __SHADOW_BIAS_DEPENDENCY_HLSL__

#include "Common/SharedData.hlsli"

namespace ShadowBias
{
	// Unit geometric normal from screen derivatives, zero where they are degenerate. Call it outside any branch.
	float3 GetGeometricNormal(float3 position)
	{
		const float3 normal = cross(ddx(position), ddy(position));
		const float lengthSquared = dot(normal, normal);
		return lengthSquared < 1e-12 ? 0 : normal * rsqrt(lengthSquared);
	}

	// How far to move a shadow lookup toward the light so that its own surface stays behind it. Across
	// the footprint, a shadow texel and the filter around it, the surface's stored depth changes by the
	// footprint times the surface's slope as the light sees it. Moving along the ray to the light keeps
	// the lookup on the same shadow map texels, so the edges other casters draw stay where they are on
	// every triangle. normal is the geometric normal, toLight unit length and in the same space, and
	// footprint in the units of the position.
	float3 GetOffset(float3 normal, float3 toLight, float footprint)
	{
		const float NdotL = abs(dot(normal, toLight));
		const float slope = (sqrt(saturate(1.0 - NdotL * NdotL)) + 0.15) / max(NdotL, 0.15);
		return dot(normal, normal) > 0 ? toLight * (footprint * slope * SharedData::lightLimitFixSettings.ShadowNormalOffset) : 0;
	}
}

#endif
