#ifndef __BODY_FLUIDS_ATLAS_HLSLI__
#define __BODY_FLUIDS_ATLAS_HLSLI__

// A body's atlas says where each point of its texture is on the skin: xyz is the position relative to the
// camera the atlas was drawn from; w is 0 where the texture covers no skin, 1 where it lies on the skin as
// seen from outside and 2 where it lies mirrored. A second atlas says where each point was a frame ago,
// relative to that frame's camera, with w 1 where the texture covers skin.
namespace BodyFluids
{
	// Texels along a side of an atlas; mirrors kAtlasSize
	static const uint AtlasSize = 1024;

	struct Surface
	{
		bool Covered;
		float3 Position;
		float3 AlongU;  // change of position across the texture, game units per texture width
		float3 AlongV;
		float3 Normal;  // out of the body
	};

	bool SamePatch(float4 a, float4 b, float reach)
	{
		float3 offset = a.xyz - b.xyz;
		return a.w > 0.0 && a.w == b.w && dot(offset, offset) <= reach * reach;
	}

	// How position changes across the texture at a texel, from the texels on both sides
	float3 GetSlope(Texture2D<float4> atlas, int2 texel, int2 step)
	{
		float4 before = atlas[clamp(texel - step, 0, int(AtlasSize) - 1)];
		float4 after = atlas[clamp(texel + step, 0, int(AtlasSize) - 1)];
		float4 here = atlas[texel];
		float span = float(max(step.x, step.y)) / AtlasSize;
		const float reach = 1.0;
		bool hasBefore = SamePatch(here, before, reach);
		bool hasAfter = SamePatch(here, after, reach);
		if (hasBefore && hasAfter)
			return (after.xyz - before.xyz) / (2.0 * span);
		if (hasAfter)
			return (after.xyz - here.xyz) / span;
		if (hasBefore)
			return (here.xyz - before.xyz) / span;
		return 0.0;
	}

	Surface GetSurface(Texture2D<float4> atlas, int2 texel)
	{
		texel = clamp(texel, 0, int(AtlasSize) - 1);
		float4 here = atlas[texel];

		Surface surface;
		surface.Covered = here.w > 0.0;
		surface.Position = here.xyz;
		surface.AlongU = GetSlope(atlas, texel, int2(2, 0));
		surface.AlongV = GetSlope(atlas, texel, int2(0, 2));
		// A mesh's triangles wind so that their normal points out of it; where the texture lies mirrored, across
		// the texture they wind the other way
		float3 normal = cross(surface.AlongU, surface.AlongV);
		float size = length(normal);
		surface.Normal = size > 0.0 ? normal / size * (here.w < 1.5 ? 1.0 : -1.0) : float3(0.0, 0.0, 1.0);
		return surface;
	}

	// Interpolate positions within the nearest texel's patch, including along atlas boundaries.
	float4 GetSmoothPosition(Texture2D<float4> atlas, float2 uv)
	{
		float2 at = uv * AtlasSize - 0.5;
		int2 corner = int2(floor(at));
		float2 share = at - corner;
		int last = int(AtlasSize) - 1;
		float4 a = atlas[clamp(corner, 0, last)];
		float4 b = atlas[clamp(corner + int2(1, 0), 0, last)];
		float4 c = atlas[clamp(corner + int2(0, 1), 0, last)];
		float4 d = atlas[clamp(corner + int2(1, 1), 0, last)];
		float4 nearest = atlas[clamp(int2(uv * AtlasSize), 0, last)];
		if (nearest.w == 0.0)
			return nearest;
		const float reach = 0.65;
		float4 weights = float4((1.0 - share.x) * (1.0 - share.y), share.x * (1.0 - share.y),
			(1.0 - share.x) * share.y, share.x * share.y);
		weights *= float4(SamePatch(nearest, a, reach), SamePatch(nearest, b, reach),
			SamePatch(nearest, c, reach), SamePatch(nearest, d, reach));
		float total = dot(weights, 1.0);
		return float4((a.xyz * weights.x + b.xyz * weights.y + c.xyz * weights.z + d.xyz * weights.w) / total, nearest.w);
	}

	// The surface at a point of the texture, with its position blended
	Surface GetSmoothSurface(Texture2D<float4> atlas, float2 uv)
	{
		Surface surface = GetSurface(atlas, int2(uv * AtlasSize));
		surface.Covered = surface.Covered && all(uv >= 0.0 && uv <= 1.0);
		surface.Position = GetSmoothPosition(atlas, uv).xyz;
		return surface;
	}
}

#endif  // __BODY_FLUIDS_ATLAS_HLSLI__
