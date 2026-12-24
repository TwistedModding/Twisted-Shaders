// Adds one splat of fluid to a film: a lump, round or drawn out along an axis, with an uneven top and outline.

#include "BodyFluids/Contact.hlsli"
#include "BodyFluids/Atlas.hlsli"

Texture2D<float4> SkinAtlas : register(t0);
RWTexture2D<float> Height : register(u0);
// Top fluid index and the residual jet film bit.
RWTexture2D<uint> Kind : register(u1);

cbuffer SplatData : register(b0)
{
	float2 Center;   // on the body texture
	float2 Axis;     // unit direction the splat is drawn out along
	float Radius;    // across the axis, as a share of the texture
	float Stretch;   // length along the axis over the width across it
	float Amount;    // height at the centre, game units
	uint Size;       // texels along a side of the film
	int2 Origin;     // first texel of the square the splat can reach
	float Seed;      // tells one splat's unevenness from another's
	float Unevenness;
	uint Merge;
	float Taper;
	uint Profile;
	uint Fluid;
};

// A splat thins out to nothing at its edge, over a skirt that takes it this many times its radius out; mirrored
// by kSplatReach
static const float Skirt = BodyFluidsContact::FilmSkirt;

float Hash(float2 p)
{
	return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453);
}

float Noise(float2 p)
{
	float2 cell = floor(p);
	float2 f = frac(p);
	f = f * f * (3.0 - 2.0 * f);
	return lerp(lerp(Hash(cell), Hash(cell + float2(1, 0)), f.x), lerp(Hash(cell + float2(0, 1)), Hash(cell + 1.0), f.x), f.y);
}

groupshared float Partial[64];
groupshared float Weights[1024];

float JetWeight(int2 pixel, float4 anchor)
{
	if (any(pixel < 0) || any(pixel >= int(Size)))
		return 0.0;
	float2 offset = (pixel + 0.5) / Size - Center;
	float2 local = float2(dot(offset, Axis) / Stretch, dot(offset, float2(-Axis.y, Axis.x))) / (Radius * Skirt);
	float edge = 1.0 - dot(local, local);
	if (edge <= 0.0)
		return 0.0;
	// Follow the chart from the contact. A nearby UV island can be on the other side of a fold.
	float4 last = anchor;
	int steps = max(1, int(ceil(max(abs(offset.x), abs(offset.y)) * BodyFluids::AtlasSize)));
	[loop] for (int i = 1; i <= steps; ++i) {
		int2 at = int2((Center + offset * (float(i) / steps)) * BodyFluids::AtlasSize);
		float4 next = SkinAtlas[at];
		if (!BodyFluids::SamePatch(last, next, 0.5))
			return 0.0;
		last = next;
	}
	return edge * edge;
}

// One group owns the complete footprint. Renormalize after clipping to the skin
// so that a seam redirects the film instead of silently discarding its volume.
void JetStamp(uint lane)
{
	float4 anchor = SkinAtlas[int2(Center * BodyFluids::AtlasSize)];
	float reach = Radius * Skirt * Size;
	float2 axis = abs(Axis);
	int2 halfSize = min(64, int2(ceil(reach * sqrt(axis * axis * Stretch * Stretch + axis.yx * axis.yx))));
	int2 origin = int2(Center * Size) - halfSize;
	uint2 extent = 2 * halfSize + 1;
	float sum = 0.0;
	[loop] for (uint i = lane; i < extent.x * extent.y; i += 64) {
		float w = JetWeight(origin + int2(i % extent.x, i / extent.x), anchor);
		if (i < 1024)
			Weights[i] = w;
		sum += w;
	}
	Partial[lane] = sum;
	[unroll] for (uint stride = 32; stride > 0; stride >>= 1) {
		GroupMemoryBarrierWithGroupSync();
		if (lane < stride)
			Partial[lane] += Partial[lane + stride];
	}
	GroupMemoryBarrierWithGroupSync();
	float scale = Amount * (3.14159265 * BodyFluidsContact::JetMean * reach * reach * Stretch) / max(Partial[0], 1e-8);
	[loop] for (uint j = lane; j < extent.x * extent.y; j += 64) {
		int2 pixel = origin + int2(j % extent.x, j / extent.x);
		float weight;
		[branch] if (j < 1024)
			weight = Weights[j];
		else
			weight = JetWeight(pixel, anchor);
		float deposit = weight * scale;
		if (deposit > 0.0) {
			float previous = Height[pixel];
			Height[pixel] = previous + deposit;
			if (deposit >= 0.5 * previous)
				Kind[pixel] = Fluid | BodyFluidsContact::JetFilm;
		}
	}
}

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex) {
	if (Profile == BodyFluidsContact::JetProfile) {
		JetStamp(lane);
		return;
	}
	int2 texel = Origin + int2(id.xy);
	if (any(texel < 0) || any(texel >= int(Size)))
		return;

	float2 offset = (texel + 0.5) / Size - Center;
	float2 local = float2(dot(offset, Axis) / max(Stretch, 1e-3), dot(offset, float2(-Axis.y, Axis.x))) / (Radius * Skirt);
	local.y /= 1.0 + Taper * clamp(local.x, -1.0, 1.0);
	float distanceSquared = dot(local, local);
	float heightScale = 1.0;
	[branch] if (Profile == BodyFluidsContact::SmearProfile)
	{
		// Work in stamp coordinates so even a small smear has an uneven outline and a soft core.
		float2 p = local * float2(2.5, 2.1) + float2(Seed, 0.73 * Seed);
		distanceSquared *= 1.0 + 0.42 * (2.0 * Noise(p) - 1.0);
		heightScale = lerp(0.82, 1.14, Noise(p * 0.74 + 18.5));
	}
	else if (Unevenness > 0.0)
	{
		float2 p = texel + Seed * 37.0;
		float outline = 0.65 * Noise(p / 7.0) + 0.35 * Noise(p / 2.5);
		distanceSquared *= 1.0 + Unevenness * (0.7 * outline - 0.35);
		heightScale += Unevenness * (1.1 * Noise(p / 9.0) - 0.55);
	}
	if (distanceSquared < 1.0) {
		float skirt = saturate(1.0 - distanceSquared);
		// The thick body feathers out early, leaving a thin skirt at the edge of a smear.
		float body = 1.0 - smoothstep(0.08, 0.83, distanceSquared);
		float profile = Profile == BodyFluidsContact::SmearProfile ? 0.82 * body + 0.18 * skirt : pow(skirt, 1.5);
		float deposit = Amount * profile * heightScale;
		if (Profile == BodyFluidsContact::CoatProfile)
			deposit = BodyFluidsContact::CoatDepth(deposit);
		float previous = Height[texel];
		Height[texel] = Merge != 0 ? max(previous, deposit) : previous + deposit;
		// The thin skirt of a splat does not take over what was there
		if (deposit >= 0.5 * previous)
			Kind[texel] = Fluid;
	}
}
