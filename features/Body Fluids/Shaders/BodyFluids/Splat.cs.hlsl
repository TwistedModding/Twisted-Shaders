// Adds one splat of fluid to a film: a lump, round or drawn out along an axis, with an uneven top and outline.

#include "BodyFluids/Contact.hlsli"

RWTexture2D<float> Height : register(u0);
// Number of the fluid on top; not bound where only the first has been laid in the film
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

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	int2 texel = Origin + int2(id.xy);
	if (any(texel < 0) || any(texel >= int(Size)))
		return;

	float2 offset = (texel + 0.5) / Size - Center;
	float2 local = float2(dot(offset, Axis) / max(Stretch, 1e-3), dot(offset, float2(-Axis.y, Axis.x))) / (Radius * Skirt);
	local.y /= 1.0 + Taper * clamp(local.x, -1.0, 1.0);
	float distanceSquared = dot(local, local);
	float heightScale = 1.0;
	[branch] if (Profile == 1)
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
		float profile = Profile == 1 ? 0.82 * body + 0.18 * skirt : pow(skirt, 1.5);
		float deposit = Amount * profile * heightScale;
		if (Profile == 2)
			deposit = BodyFluidsContact::CoatDepth(deposit);
		float previous = Height[texel];
		Height[texel] = Merge != 0 ? max(previous, deposit) : previous + deposit;
		// The thin skirt of a splat does not take over what was there
		if (deposit >= 0.5 * previous)
			Kind[texel] = Fluid;
	}
}
