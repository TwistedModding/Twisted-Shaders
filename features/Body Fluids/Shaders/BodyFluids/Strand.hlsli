#ifndef __BODY_FLUIDS_STRAND_HLSLI__
#define __BODY_FLUIDS_STRAND_HLSLI__

#include "BodyFluids/Atlas.hlsli"
#include "BodyFluids/StrandData.hlsli"
#include "BodyFluids/Contact.hlsli"
#include "Common/Random.hlsli"

// A strand of fluid, in the air or lying on something, drawn as a tube through its points. The tube is made
// here, from the vertex's number alone: a point on skin is wherever the body's atlas says that point of the
// texture is this frame, so the strand moves with the skin. In the air the tube is round. Lying on skin it is
// a low dome, and each of its vertices is laid on the skin the atlas has under it, so it follows the body.
// Lying on anything else, the world or what a character wears, it is a dome on the plane it was found on.
namespace BodyFluids
{
	StructuredBuffer<StrandPoint> StrandPoints : register(t94);
	StructuredBuffer<uint> StrandSegments : register(t95);  // first point of each segment drawn
	// One of each for each film; mirror kMaxFilms
	Texture2D<float4> Atlases[16] : register(t96);
	Texture2D<float4> PreviousAtlases[16] : register(t112);

	// Mirrored by BodyFluids.cpp and the standalone fixture.
	static const uint Sides = 24;
	static const uint Strips = 16;
	// Where a strand starts or ends, this many of the strips round its end off; a drop is all rounded end
	static const uint CapStrips = 5;
	// Where one end of a segment is much the wider, the strand swells to it only near that end: a drop on a
	// thread or a bead with a tail, not a cone. It is much the wider from SwellFrom times the other's radius,
	// and wholly so from SwellFull times. The swell is SwellLength of the wider radius long, takes no less
	// than MinSwell of the segment, and gets SwellStrips of the strips along it. The narrow end, if the
	// strand ends there, is rounded off with half as many strips.
	static const float SwellFrom = 1.5;
	static const float SwellFull = 3.0;
	static const float SwellLength = 3.0;
	static const float MinSwell = 0.25;
	static const float SwellStrips = 0.7;
	static const uint SegmentVertices = Strips * Sides * 6;

	// Fluid lying on skin is a dome this many times its radius to each side and this many high, wider and
	// lower the further it has spread. Its rim lies this share of its height under the skin, so that it comes
	// up out of the skin all round.
	// A strand lies on skin where it runs along it. Where it stands off the skin it is round from its root:
	// wholly so below the first of these, as the sine of the angle between it and the skin's normal, and not
	// at all above the second
	static const float LyingFrom = 0.35;
	static const float LyingFull = 0.8;
	// A strand is not even along its length: it swells and narrows this many times to a game unit, by this
	// share of its radius. How fast that widens it is measured over LumpStep, game units, and counted as no
	// steeper than MaxWidening.
	static const float LumpsPerUnit = 1.2;
	static const float LumpDepth = 0.20;
	static const float LumpStep = 0.05;
	static const float MaxWidening = 1.5;
	// Narrower on screen than this, in pixels each side of its middle, a strand would break up into dots: it
	// is drawn this wide
	static const float MinPixels = 0.5;
	// The skin under a vertex is looked up where the texture should lead to it. Found facing away, or further
	// off than this, game units, and this share of the way from the nearest point of the strand, the texture
	// led elsewhere on the body, and the vertex stays where the strand's own points put it.
	static const float FoundWithin = 0.15;
	static const float FoundSlack = 0.35;
	// The normal of a rounded end is taken no nearer its tip than this, radians: at the tip there is none
	static const float MaxTurn = 1.45;
	static const float CapPinch = 0.65;

	struct Anchor
	{
		bool Valid;
		float3 Position;
		float3 Normal;  // of what it lies on
		float3 AlongU;  // how the skin's texture lies on it there, as in Surface
		float3 AlongV;
		float Radius;
		float OnSkin;
		float Lying;  // 1 where it lies on skin or anything else
		float Settled;
		float2 UV;
		uint Film;
		float3 Shift;  // added to its position, gives where it was last frame, relative to that frame's camera
		float Spread;
		float Along;
	};

	// The skin at a point of a body's texture, and where that skin was last frame
	struct Skin
	{
		Surface Now;
		float4 Previous;  // w 0 where it is not known
	};

	// Without shape only where the skin is and whether it is there are found; without moved, not where it was
	Skin GetSkin(Texture2D<float4> atlas, Texture2D<float4> previous, float2 uv, bool shape, bool moved)
	{
		Skin skin = (Skin)0;
		if (shape) {
			skin.Now = GetSmoothSurface(atlas, uv);
		} else {
			float4 place = GetSmoothPosition(atlas, uv);
			skin.Now.Covered = place.w > 0.0;
			skin.Now.Position = place.xyz;
		}
		if (moved)
			skin.Previous = GetSmoothPosition(previous, uv);
		return skin;
	}

#define BODY_FLUIDS_ATLAS(index) 	case index:                    		return GetSkin(Atlases[index], PreviousAtlases[index], uv, shape, moved);

	Skin GetSkin(uint film, float2 uv, bool shape, bool moved)
	{
		switch (film) {
			BODY_FLUIDS_ATLAS(0)
			BODY_FLUIDS_ATLAS(1)
			BODY_FLUIDS_ATLAS(2)
			BODY_FLUIDS_ATLAS(3)
			BODY_FLUIDS_ATLAS(4)
			BODY_FLUIDS_ATLAS(5)
			BODY_FLUIDS_ATLAS(6)
			BODY_FLUIDS_ATLAS(7)
			BODY_FLUIDS_ATLAS(8)
			BODY_FLUIDS_ATLAS(9)
			BODY_FLUIDS_ATLAS(10)
			BODY_FLUIDS_ATLAS(11)
			BODY_FLUIDS_ATLAS(12)
			BODY_FLUIDS_ATLAS(13)
			BODY_FLUIDS_ATLAS(14)
		default:
			return GetSkin(Atlases[15], PreviousAtlases[15], uv, shape, moved);
		}
	}
#undef BODY_FLUIDS_ATLAS

	Anchor GetAnchor(uint index)
	{
		StrandPoint source = StrandPoints[index];
		Anchor anchor;
		anchor.Valid = true;
		anchor.Position = source.Position;
		anchor.Normal = float3(0.0, 0.0, 1.0);
		anchor.AlongU = 0.0;
		anchor.AlongV = 0.0;
		anchor.Radius = source.Radius;
		anchor.OnSkin = 0.0;
		anchor.Lying = 0.0;
		anchor.Settled = (source.Flags & BodyFluidsContact::ImpactFlag) ?
			BodyFluidsContact::Ease(float((source.Flags >> BodyFluidsContact::ImpactShift) & 255u) / 255.0) : 1.0;
		anchor.UV = source.UV;
		anchor.Film = source.Film;
		anchor.Shift = source.Motion + PreviousShift;
		anchor.Spread = max(source.Spread, 1.0);
		anchor.Along = source.Along;
		if (source.Flags & PointOnSkin) {
			float4 atlasShift = AtlasShift[source.Film];
			Skin skin = GetSkin(source.Film, source.UV, true, atlasShift.w > 0.5);
			Surface surface = skin.Now;
			// On skin it moves as the skin does, and besides that as it runs over the skin
			if (skin.Previous.w > 0.0)
				anchor.Shift = skin.Previous.xyz - surface.Position + source.Motion;
			anchor.Valid = surface.Covered;
			anchor.Position = surface.Position + atlasShift.xyz;
			anchor.Normal = surface.Normal;
			anchor.AlongU = surface.AlongU;
			anchor.AlongV = surface.AlongV;
			anchor.OnSkin = 1.0;
			anchor.Lying = 1.0;
		} else if (source.Flags & PointOnSurface) {
			anchor.Normal = source.Normal;
			anchor.Lying = 1.0;
		}
		return anchor;
	}

	// Where a point is, as an anchor's position; w is 0 where it lies on skin that is not there
	float4 GetPlace(uint index)
	{
		StrandPoint source = StrandPoints[index];
		if (!(source.Flags & PointOnSkin))
			return float4(source.Position, 1.0);
		Skin skin = GetSkin(source.Film, source.UV, false, false);
		return float4(skin.Now.Position + AtlasShift[source.Film].xyz, skin.Now.Covered ? 1.0 : 0.0);
	}

	// Whether the stretch from a place to the next is there to draw: both lie where skin is, and it is drawn out
	// no further than it holds. The skin under either may have moved since the strand was last found whole.
	bool Holds(float4 from, float4 to, uint index)
	{
		return from.w > 0.0 && to.w > 0.0 && distance(from.xyz, to.xyz) <= StrandPoints[index].Reach;
	}

	// How far across the texture a step over the skin leads from an anchor
	float2 ToTexture(Anchor anchor, float3 step)
	{
		float uu = dot(anchor.AlongU, anchor.AlongU);
		float uv = dot(anchor.AlongU, anchor.AlongV);
		float vv = dot(anchor.AlongV, anchor.AlongV);
		float area = uu * vv - uv * uv;
		if (area <= 1e-4 * uu * vv)
			return 0.0;
		float2 along = float2(dot(step, anchor.AlongU), dot(step, anchor.AlongV));
		return float2(vv * along.x - uv * along.y, uu * along.y - uv * along.x) / area;
	}

	// Whether the texture leads from one anchor on skin to the next about as far as the skin does: it does not
	// where a seam of the texture lies between them
	bool Adjoin(Anchor from, Anchor to)
	{
		float2 across = to.UV - from.UV;
		float led = length(from.AlongU * across.x + from.AlongV * across.y);
		float apart = distance(from.Position, to.Position);
		return led <= 2.0 * apart + 0.05 && apart <= 2.0 * led + 0.05;
	}

	// Semi-axes in the contact plane and height above it, in world units.
	float3 RunProfile(float radius, float spread, float run)
	{
		float width = radius * spread;
		float draw = min(0.8 * run / max(radius, 1e-5), 2.2);
		return float3(width / (1.0 + 0.48 * run), 1.24 * width + 0.26 * run, 0.8 * radius / (spread * (1.0 + 0.14 * draw)));
	}

	// Smoothly join the thick core and the thin skirt. Return height and its derivative by squared distance.
	float2 RunSection(float radial)
	{
		float outer = 0.27 * (1.0 - radial);
		float inner = 1.0 - 1.93 * radial;
		float mixCore = saturate(0.5 + (inner - outer) / 0.44);
		float h = sqrt(max(0.0, lerp(outer, inner, mixCore) + 0.22 * mixCore * (1.0 - mixCore)));
		return float2(h, -lerp(0.27, 1.93, mixCore) / max(2.0 * h, 0.12));
	}

	// Draw the skirt toward nearby wet contacts on the same side of the chart.
	float3 JoinSkirt(uint instance, uint first, Anchor anchor, float3 offset, float radial)
	{
		uint start = uint(PatchOffset) + (SegmentOffset + instance) * BodyFluidsContact::PatchStride;
		uint count = StrandSegments[start];
		float distanceToEdge = length(offset);
		if (count < 2u || distanceToEdge < 1e-5)
			return offset;
		float width = anchor.Radius * anchor.Spread;
		float edge = distanceToEdge / max(radial, 1e-4);
		float3 centre = StrandPoints[first].Position;
		float reach = 0.0;
		[loop] for (uint i = 0; i < count; ++i) {
			StrandPoint other = StrandPoints[StrandSegments[start + i + 1u]];
			float2 uv = other.UV - anchor.UV;
			float3 axis = anchor.AlongU * uv.x + anchor.AlongV * uv.y;
			float gap = length(axis);
			float coverage = width + other.Radius * other.Spread;
			float3 delta = other.Position - centre;
			float continuous = 1.0 - smoothstep(0.08 + 0.20 * gap, 0.12 + 0.40 * gap, length(delta - axis));
			float facing = smoothstep(0.68, 0.93, dot(other.Normal, anchor.Normal));
			float aligned = saturate(dot(offset, axis) / max(gap * distanceToEdge, 1e-6));
			float weight = facing * continuous * smoothstep(0.67, 0.99, aligned);
			float ratio = gap / max(coverage, 1e-5);
			float influence = weight * (1.0 - smoothstep(1.37, 1.50, ratio));
			float extra = ratio * width * 1.25 - edge;
			reach = max(reach, extra * influence);
		}
		return offset * (1.0 + reach * radial * radial * radial / distanceToEdge);
	}

	// The derivative of sum(h^4) / sum(h^3) gives one normal without adding duplicate thickness.
	void BlendCoat(uint instance, float2 uv, float3 alongU, float3 alongV, float3 up, float torso,
		float settled, inout float height, inout float3 normal)
	{
		uint start = uint(PatchOffset) + (SegmentOffset + instance) * BodyFluidsContact::PatchStride;
		uint count = StrandSegments[start];
		if (count < 2u)
			return;
		float4 top = 0.0, bottom = 0.0;
		[loop] for (uint i = 0; i < count; ++i) {
			StrandPoint samplePoint = StrandPoints[StrandSegments[start + i + 1u]];
			float2 delta = uv - samplePoint.UV;
			float3 offset = alongU * delta.x + alongV * delta.y;
			float spread = max(samplePoint.Spread, 1.0);
			float width = samplePoint.Radius * BodyFluidsContact::CoatWidth(spread, torso);
			float inverse = rcp(max(width * width, 1e-8));
			float dome = saturate(1.0 - dot(offset, offset) * inverse);
			float impact = float((samplePoint.Flags >> BodyFluidsContact::ImpactShift) & 255u) / 255.0;
			float scale = 0.8 * samplePoint.Radius / spread * BodyFluidsContact::Ease(impact) * sqrt(dome);
			float h = scale * dome;
			float3 slope = (-3.0 * scale * inverse) * offset;
			float3 path = alongU * samplePoint.SkinRun.x + alongV * samplePoint.SkinRun.y;
			float run = length(path);
			if (run > 1e-4) {
				float3 dir = path / run;
				float3 profile = RunProfile(samplePoint.Radius, spread, run);
				float longitudinal = dot(offset, dir);
				float3 transverse = offset - longitudinal * dir;
				longitudinal += 0.12 * run;
				float2 invSq = rcp(max(profile.xy * profile.xy, 1e-8));
				float radial = dot(transverse, transverse) * invSq.x + longitudinal * longitudinal * invSq.y;
				float2 section = RunSection(radial) * (profile.z * BodyFluidsContact::Ease(impact));
				float moving = smoothstep(0.0, 0.015, run);
				h = lerp(h, section.x, moving);
				float3 grad = 2.0 * section.y * (transverse * invSq.x + longitudinal * dir * invSq.y);
				slope = lerp(slope, grad, moving);
			}
			float h3 = h * h * h;
			top += float4(4.0 * h3 * slope, h3 * h);
			bottom += float4(3.0 * h * h * slope, h3);
		}
		float inv = rcp(max(bottom.w, 1e-12));
		float surface = top.w * inv;
		float3 gradient = (top.xyz - surface * bottom.xyz) * inv;
		float3 sharedNormal = normalize(up - (gradient - up * dot(up, gradient)));
		float blend = smoothstep(0.75, 1.0, settled) * smoothstep(0.002, 0.018, surface);
		// Endpoint domes can end below a connecting strand. Keep its crown intact.
		blend *= 1.0 - smoothstep(0.1 * surface, 0.45 * surface + 1e-5, height - surface);
		height = lerp(height, surface, blend);
		normal = normalize(lerp(normal, sharedNormal, blend));
	}

	float GetLump(float lengthwise, float seed)
	{
		return 1.0 + LumpDepth * Random::perlinNoise(float3(lengthwise * LumpsPerUnit, seed, 0.5));
	}

	float2 GetCapTaper(float girth, float lying)
	{
		float width = girth * lerp(1.0, girth, CapPinch);
		return float2(width, width * lerp(1.0, girth * girth, lying));
	}

	struct StrandVertex
	{
		bool Valid;
		float3 Position;  // relative to the camera
		float3 PreviousPosition;
		float3 Tangent;
		float3 Bitangent;
		float3 Normal;
		float2 UV;          // of the skin under it, where it lies on skin
		// In the air half of the strand's, lying on skin how deep the fluid is there, game units. The number of the
		// fluid is added, times BodyFluidsContact::FluidStride.
		float Thickness;
		float3 Coordinate;  // a position that stays with the fluid as it moves, game units
		float Contact;      // lying on something, the share of its full depth the fluid has there; 1 in the air
		float OnSkin;       // how far it lies on something, from 0 in the air
		float OverSkin;     // how much of what it lies on is skin
	};

	StructuredBuffer<SurfaceVertex> SkinMesh : register(t93);

	StrandVertex ReadSurface(uint instance, uint id)
	{
		uint cell = id / 6;
		uint base = instance * Row * Row + cell / TileSide * Row + cell % TileSide;
		uint a = base, b = base + Row, c = base + 1;
		if (id % 6 >= 3)
			a += Row + 1;
		SurfaceVertex va = SkinMesh[a], vb = SkinMesh[b], vc = SkinMesh[c];
		SurfaceVertex v = va;
		if (id % 3 == 1)
			v = vb;
		if (id % 3 == 2)
			v = vc;
		StrandVertex result = (StrandVertex)0;
		// All three corners reject a dry triangle or a jump across a chart seam.
		result.Valid = min(va.Height, min(vb.Height, vc.Height)) >= 0 &&
			max(va.Height, max(vb.Height, vc.Height)) > 0.001 &&
			max(distance(va.Position, vb.Position), max(distance(va.Position, vc.Position), distance(vb.Position, vc.Position))) < 0.35;
		result.Position = v.Position;
		result.PreviousPosition = v.Previous;
		result.UV = float2(v.Texel & 65535u, v.Texel >> 16) / SurfaceResolution;
		result.Normal = v.Normal;
		result.Tangent = normalize(cross(abs(v.Normal.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0), v.Normal));
		result.Bitangent = cross(v.Normal, result.Tangent);
		result.Thickness = v.Thickness;
		result.Contact = smoothstep(0, 0.018, v.Height);
		result.OnSkin = result.OverSkin = 1;
		result.Coordinate = float3(result.UV, 0);
		return result;
	}

	// viewProj takes a position relative to the camera to clip space
	StrandVertex GetTubeVertex(uint instance, uint ring, uint side, float4x4 viewProj)
	{
		uint segment = StrandSegments[SegmentOffset + instance];
		uint first = segment & ~SegmentDrop;
		bool drop = (segment & SegmentDrop) != 0;
		uint second = drop ? first : first + 1;
		uint firstFlags = StrandPoints[first].Flags;
		uint secondFlags = StrandPoints[second].Flags;

		Anchor b = GetAnchor(first);
		Anchor c = GetAnchor(second);
		// A tail is not drawn out where it would reach off the skin, or further than it is long: there the
		// texture has led somewhere else on the body
		if ((firstFlags & PointTail) && !(b.Valid && distance(b.Position, c.Position) <= StrandPoints[first].Reach))
			b = c;
		if ((secondFlags & PointTail) && !(c.Valid && distance(b.Position, c.Position) <= StrandPoints[second].Reach))
			c = b;
		float4 from = float4(b.Position, b.Valid ? 1.0 : 0.0);
		float4 to = float4(c.Position, c.Valid ? 1.0 : 0.0);
		float3 a = b.Position;
		float3 d = c.Position;
		if (!(firstFlags & PointFirst)) {
			float4 before = GetPlace(first - 1);
			if (Holds(before, from, first - 1))
				a = before.xyz;
		}
		if (!(secondFlags & PointLast)) {
			float4 after = GetPlace(second + 1);
			if (Holds(to, after, second))
				d = after.xyz;
		}

		// Share a tangent across the bend even when the two legs have unequal lengths.
		if ((firstFlags | secondFlags) & BodyFluidsContact::BridgeFlag) {
			bool forward = (secondFlags & BodyFluidsContact::BridgeFlag) != 0;
			float3 rim = StrandPoints[forward ? second : first].Normal;
			float3 start = forward ? b.Position : c.Position;
			float3 bend = forward ? c.Position : b.Position;
			float3 end = forward ? d : a;
			float3 leg = bend - start;
			float3 other = end - bend;
			float u = length(leg), v = length(other);
			float3 tangent = leg;
			float3 join = 0.5 * leg;
			if (v > 1e-5) {
				float3 bisector = leg * v + other * u;
				join = bisector * (2.0 * u * v / max(1e-6, (u + v) * length(bisector)));
			}
			// Fit the upper Hermite segment to the finite rim before the free span.
			float reach = length(rim.xy);
			if (start.z >= end.z && leg.z < -1e-4 && reach > 1e-5 && !((firstFlags | secondFlags) & PointTail)) {
				float2 dir = rim.xy / reach;
				float t = clamp(rim.z / leg.z, 0.05, 0.55);
				float2 curve = t * t * ((3.0 - 2.0 * t) * leg.xy - (1.0 - t) * join.xy);
				float slope = (reach - dot(dir, curve)) / (t * (1.0 - t) * (1.0 - t));
				tangent.xy = dir * clamp(slope, 0.0, -2.5 * leg.z);
			}
			float3 outer = bend - 2.0 * tangent;
			float3 inner = start + 2.0 * join;
			a = forward ? outer : inner;
			d = forward ? inner : outer;
		}

		// How much the wider one end is than the other, the share of the segment the swell to it takes, and
		// the share of the strips that go to it
		float swell = saturate((max(b.Radius, c.Radius) / max(min(b.Radius, c.Radius), 1e-5) - SwellFrom) / (SwellFull - SwellFrom));
		float span = lerp(1.0, clamp(SwellLength * max(b.Radius, c.Radius) / max(distance(b.Position, c.Position), 1e-5), MinSwell, 1.0), swell);
		float dense = lerp(span, max(span, SwellStrips), swell);
		bool widens = c.Radius > b.Radius;

		// Where along the segment the ring is, and how far round a rounded end, radians: a quarter turn at the tip
		uint cap = drop ? Strips / 2 : CapStrips;
		uint opening = (firstFlags & PointFirst) ? (swell > 0.5 && widens ? cap / 2 : cap) : 0;
		uint closing = (secondFlags & PointLast) ? (swell > 0.5 && !widens ? cap / 2 : cap) : 0;
		uint tipDraw = (secondFlags >> BodyFluidsContact::DrawShift) & 255u;
		bool pendant = !drop && (secondFlags & PointLast) && tipDraw != 0u;
		bool rooted = pendant && (secondFlags & PointHanging) && b.OnSkin > 0.5;
		// The root closes inside the coating. Spend its cap rings on the meniscus.
		if (rooted) {
			opening = 1;
			closing = 3;
		}
		float strip = saturate((float(ring) - float(opening)) / max(float(Strips - opening - closing), 1.0));
		// The swell lies at the wider end
		if (!widens)
			strip = 1.0 - strip;
		float along = strip < 1.0 - dense ? strip * (1.0 - span) / max(1.0 - dense, 1e-5) : 1.0 - span + (strip - (1.0 - dense)) * span / dense;
		float eased = saturate((along - (1.0 - span)) / span);
		if (!widens) {
			along = 1.0 - along;
			eased = 1.0 - eased;
		}
		float turn = 0.0;
		if (ring < opening)
			turn = -1.5707963 * float(opening - ring) / max(opening, 1);
		else if (ring > Strips - closing)
			turn = 1.5707963 * float(ring - (Strips - closing)) / max(closing, 1);
		bool rounded = turn != 0.0;

		// A terminal tip uses the draw byte for its supply. Sample the wide root more closely.
		float supply = saturate((float(tipDraw) - 1.0) / 254.0);
		if (pendant) {
			along = lerp(along, along * along, rooted ? 1.0 : supply);
			// The airborne tip's normal slot carries the simulated midpoint offset.
			float3 bend = rooted ? 8.0 * StrandPoints[second].Normal : 0.0;
			a = 2.0 * b.Position - c.Position - bend;
			d = 2.0 * c.Position - b.Position - bend;
		}

		// A smooth curve through the points
		float along2 = along * along;
		float along3 = along2 * along;
		float3 square = 2.0 * a - 5.0 * b.Position + 4.0 * c.Position - d;
		float3 cube = 3.0 * b.Position - a - 3.0 * c.Position + d;
		float3 centre = 0.5 * (2.0 * b.Position + (c.Position - a) * along + square * along2 + cube * along3);
		float3 heading = 0.5 * ((c.Position - a) + 2.0 * square * along + 3.0 * cube * along2);
		// Game units of strand to the whole of the segment, there
		float pace = length(heading);
		if (pace < 1e-4)
			heading = c.Position - b.Position;
		if (dot(heading, heading) < 1e-8)
			heading = d - a;
		heading = dot(heading, heading) < 1e-8 ? float3(0.0, 0.0, -1.0) : normalize(heading);

		// Lying on something it runs along it; a drop lying there, which runs nowhere, lies whichever way
		float onSkin = lerp(b.OnSkin, c.OnSkin, along);
		float lies = lerp(b.Lying, c.Lying, along);
		float settled = lerp(b.Lying * b.Settled, c.Lying * c.Settled, along);
		if (rooted)
			settled = 0.0;
		float3 underNormal = normalize(lerp(b.Normal, c.Normal, along) + float3(0.0, 0.0, 1e-5));
		float3 alongSkin = heading - underNormal * dot(heading, underNormal);
		float runLength = 0.0;
		bool wetJet = (firstFlags & secondFlags & BodyFluidsContact::WetJetFlag) != 0;
		bool attached = wetJet && b.OnSkin > 0.5 && c.OnSkin > 0.5 && b.Film == c.Film;
		float drift = 0.0;
		if ((drop && b.OnSkin > 0.5) || attached) {
			float2 runUV = lerp(StrandPoints[first].SkinRun, StrandPoints[second].SkinRun, along);
			float3 run = lerp(b.AlongU, c.AlongU, along) * runUV.x + lerp(b.AlongV, c.AlongV, along) * runUV.y;
			run -= underNormal * dot(run, underNormal);
			runLength = length(run);
			drift = drop ? runLength : dot(heading, run);
			if (drop && runLength > 1e-4)
				alongSkin = run / runLength;
		}
		float level = length(alongSkin);
		if (level < 1e-3) {
			alongSkin = cross(underNormal, float3(1.0, 0.0, 0.0));
			if (dot(alongSkin, alongSkin) < 0.01)
				alongSkin = cross(underNormal, float3(0.0, 1.0, 0.0));
		}
		bool single = distance(b.Position, c.Position) < 1e-4;
		float lying = settled * (single || attached ? 1.0 : smoothstep(LyingFrom, LyingFull, level));
		if (wetJet && !drop) {
			// A chord across a concavity can lift off between its two wet ends.
			float clearance = dot(c.Position - b.Position, b.Normal - c.Normal) * 0.125;
			float arch = 4.0 * along * (1.0 - along);
			float lift = arch * arch * smoothstep(0.01, max(0.04, min(b.Radius, c.Radius)), clearance);
			lying *= 1.0 - lift;
			settled *= 1.0 - lift;
		}
		bool contactDrop = drop && (firstFlags & BodyFluidsContact::ImpactFlag) && b.Lying > 0.5;
		if (!contactDrop && !rooted)
			centre += 1.15 * lerp(b.Normal * (b.Radius * b.Lying * (1.0 - b.Settled)),
				c.Normal * (c.Radius * c.Lying * (1.0 - c.Settled)), along);
		heading = normalize(lerp(heading, normalize(alongSkin), contactDrop ? 1.0 : lying));

		// Across the tube: in the air any steady direction will do; lying on something, its own
		float3 steady = lerp(float3(0.0, 0.0, 1.0), float3(1.0, 0.0, 0.0), smoothstep(0.8, 0.95, abs(heading.z)));
		float3 up = lerp(steady, underNormal, contactDrop ? 1.0 : settled);
		float3 across = cross(heading, up);
		across = dot(across, across) < 1e-8 ? normalize(cross(heading, float3(0.0, 1.0, 0.0))) : normalize(across);
		up = cross(across, heading);

		// From one point's radius to the next's it eases, so a strand has no corners along its length
		float lengthwise = lerp(b.Along, c.Along, along);
		float seed = StrandPoints[first].Seed;
		float coatProfile = contactDrop ? lying : 0.0;
		float lump = pendant ? 1.0 : lerp(GetLump(lengthwise, seed), 1.0, coatProfile);
		float even = lerp(b.Radius, c.Radius, eased * eased * (3.0 - 2.0 * eased));
		float baseRadius = even * lump;
		float neck = 0.0;
		bool released = (firstFlags & PointTail) && !(secondFlags & BodyFluidsContact::JetFlag) && b.Lying == 0.0;
		float drawScale = 1.0;
		float drawSlope = 0.0;
		uint skinDraw = (firstFlags >> BodyFluidsContact::DrawShift) & 255u;
		if (!drop && attached && skinDraw > 1u) {
			float draw = (float(skinDraw) - 1.0) / 254.0;
			float pinch = BodyFluidsContact::Pinch(draw);
			float retract = BodyFluidsContact::Retract(draw);
			float q = 4.0 * along * (1.0 - along);
			drawScale = (1.0 - pinch * q) * (1.0 - retract * q);
			drawSlope = -4.0 * (1.0 - 2.0 * along) * (pinch + retract - 2.0 * pinch * retract * q);
		} else if (pendant) {
			BodyFluidsContact::Section section = BodyFluidsContact::PendantSection(along, supply, distance(b.Position, c.Position));
			drawScale = sqrt(section.area);
			drawSlope = 0.5 * section.slope / drawScale;
		} else if (!drop && released) {
			float strength = smoothstep(0.12, 1.4, distance(b.Position, c.Position));
			float wave, slope;
			sincos(6.2831853 * along, wave, slope);
			drawScale -= strength * (0.38 * wave + 0.30 * along2 * along2);
			drawSlope = -strength * (2.3876104 * slope + 1.2 * along3);
		} else if (!drop && ((firstFlags | secondFlags) & PointHanging)) {
			float reference = max(abs(c.Along - b.Along), 0.06);
			float stretch = distance(b.Position, c.Position) / reference;
			bool drawn = (firstFlags & BodyFluidsContact::WetJetFlag) && (secondFlags & PointHanging);
			neck = lerp(0.22, 0.45, smoothstep(1.35, 5.5, stretch)) * (drawn ? 0.32 : 1.0);
		} else if (!drop && (firstFlags & secondFlags & BodyFluidsContact::JetFlag)) {
			float load = distance(b.Position, c.Position) / max(StrandPoints[first].Reach, 1e-5);
			neck = 0.42 * smoothstep(0.72, 1.0, load);
		}
		float acrossNeck = along * (1.0 - along);
		float neckScale = drawScale - 16.0 * neck * acrossNeck * acrossNeck;
		float radius = baseRadius * neckScale;
		// Keep the transition local in world space, even as the free end stretches.
		float rootBlend = 0.0;
		float rootSlope = 0.0;
		if (rooted) {
			float reach = min(0.38, pace);
			float q = saturate(1.0 - along * pace / max(reach, 1e-5));
			float flare = min(0.052, 2.5 * b.Radius) * saturate(pace / 0.45);
			radius += flare * q * q;
			rootSlope = -2.0 * flare * q / max(reach, 1e-5);
			rootBlend = BodyFluidsContact::Ease(q);
		}
		// How fast it widens along its length, as radius to length
		float widening = 0.0;
		if (!rounded && pace > 1e-3) {
			float lumpRise = pendant ? 0.0 : (GetLump(lengthwise + LumpStep, seed) - lump) / LumpStep;
			float neckSlope = drawSlope - 32.0 * neck * acrossNeck * (1.0 - 2.0 * along);
			float baseSlope = (c.Radius - b.Radius) * 6.0 * eased * (1.0 - eased) / span * lump + even * lumpRise * (c.Along - b.Along);
			widening = (baseSlope * neckScale + baseRadius * neckSlope) / pace + rootSlope;
			widening = clamp(widening, -MaxWidening, MaxWidening);
		}

		// Round the tube, in radii across and up, with how each changes from one side to the next. In the air
		// it is a circle that starts and ends underneath. Lying on skin the circle opens there into a dome
		// from one rim to the other: rounded over the top as a bead is, and level with the skin at the rims.
		float spread = lerp(b.Spread, c.Spread, along);
		float torso = lerp((firstFlags & PointOnTorso) ? 1.0 : 0.0, (secondFlags & PointOnTorso) ? 1.0 : 0.0, along);
		float wide = BodyFluidsContact::CoatWidth(spread, torso);
		float runRadii = min(runLength / max(radius, 1e-5), 2.2);
		float high = lerp(0.80 / spread, BodyFluidsContact::CoatHeight(even, spread, torso), wetJet ? 0.0 : onSkin) / (1.0 + 0.14 * runRadii);
		float moving = attached ? smoothstep(0.0, 0.015, runLength) * lying : 0.0;
		float3 profile = RunProfile(radius, spread, runLength) / max(radius, 1e-5);
		if (attached && !drop) {
			wide = 1.22 * spread;
			high = lerp(high, 0.89 / spread, lying);
		}
		wide = lerp(wide, profile.x, moving);
		high = lerp(high, profile.z, moving);
		float share = float(side) / Sides;
		const float circleRadians = 6.2831853;
		float angle = (share - 0.25) * circleRadians;
		float2 circle = float2(cos(angle), sin(angle));
		float2 circleTurn = circleRadians * float2(-circle.y, circle.x);
		float sideways = 2.0 * share - 1.0;
		float dome = 1.0 - sideways * sideways;
		float2 lens = float2(-wide * sideways, high * (1.0 + BodyFluidsContact::SkinSink) * dome * sqrt(dome));
		float2 lensTurn = float2(-2.0 * wide, high * (1.0 + BodyFluidsContact::SkinSink) * -6.0 * sideways * sqrt(dome));
		float2 shape = lerp(circle, lens, lying);
		float2 shapeTurn = lerp(circleTurn, lensTurn, lying);
		if (drop) {
			// Low-frequency lobes stay fixed to the bead and vary across its width.
			float phase = seed + 1.7 * lengthwise;
			float broad = 3.0 * angle + phase;
			float fine = 4.0 * angle - 1.7 * phase;
			float lobe = 1.0 + 0.085 * sin(broad) + 0.045 * cos(fine);
			float lobeTurn = circleRadians * (0.255 * cos(broad) - 0.18 * sin(fine));
			lobe = lerp(lobe, 1.0, coatProfile);
			lobeTurn *= 1.0 - coatProfile;
			shapeTurn = shapeTurn * lobe + shape * lobeTurn;
			shape *= lobe;
		}

		// A running bead tapers upstream. Both ends flatten into the skin as they narrow.
		float tip = sin(turn);
		float girth = saturate(cos(turn));
		float2 taper = lerp(GetCapTaper(girth, lying), float2(girth, girth * girth), moving);
		uint tipFlags = turn < 0.0 ? firstFlags : secondFlags;
		float airCap = (tipFlags & PointHanging) ? 1.9 : 1.25;
		float capLength = lerp(airCap, wide, lying);
		if (attached) {
			float endLength = profile.y - sign(turn) * 0.12 * drift / max(radius, 1e-5);
			capLength = lerp(capLength, endLength, moving);
		} else if (turn < 0.0)
			capLength += runRadii * lying;
		// How high over the strand's middle, or over the skin, the surface is there, in radii
		float rise = shape.y * taper.y - lying * high * BodyFluidsContact::SkinSink;
		float contactWidth = lerp(1.0, wide, coatProfile);
		float lateral = contactDrop ? circle.x * girth * contactWidth : shape.x * taper.x;
		float2 coatOffset = float2(circle.x * girth, tip);
		float coatEdge = sqrt(saturate(1.0 - dot(coatOffset, coatOffset)));
		float coatRise = high * coatEdge * coatEdge * coatEdge;
		float2 section = RunSection(dot(coatOffset, coatOffset));
		coatRise = lerp(coatRise, high * section.x, moving);
		if (contactDrop) {
			// Keep the top and bottom of the drop in the same mesh throughout impact.
			float airRise = 1.0 + circle.y * girth;
			float wetRise = circle.y >= 0.0 ? coatRise : -0.008 * high;
			rise = lerp(airRise, wetRise, coatProfile);
		}

		// The surface's normal, as how far it leans across, up and along: from how the surface changes from
		// one side to the next and from one ring to the next
		float turnShaded = clamp(turn, -MaxTurn, MaxTurn);
		float tipShaded = sin(turnShaded);
		float girthShaded = cos(turnShaded);
		float girthSquared = girthShaded * girthShaded;
		float2 taperShaded = GetCapTaper(girthShaded, lying);
		float widthSlope = lerp(1.0, 2.0 * girthShaded, CapPinch);
		float heightSlope = lerp(widthSlope, widthSlope * girthSquared + 2.0 * girthShaded * taperShaded.x, lying);
		taperShaded = lerp(taperShaded, float2(girthShaded, girthSquared), moving);
		widthSlope = lerp(widthSlope, 1.0, moving);
		heightSlope = lerp(heightSlope, 2.0 * girthShaded, moving);
		float lengthShaded = rounded ? capLength : 1.0;
		float2 slope = rounded ? -tipShaded * float2(widthSlope, heightSlope) : widening;
		float3 lean = float3(lengthShaded * shapeTurn.y * taperShaded.y, -lengthShaded * shapeTurn.x * taperShaded.x,
			shapeTurn.x * shape.y * slope.y - shape.x * shapeTurn.y * slope.x);

		float pixel = max(mul(viewProj, float4(centre, 1.0)).w, 0.0) / (length(viewProj[1].xyz) * max(HalfHeight, 1.0));
		float broadest = radius * lerp(1.0, max(wide, high), lying);
		float size = radius * (HalfHeight < 1.0 ? 1.0 : max(1.0, MinPixels * pixel / max(broadest, 1e-5)));

		StrandVertex vertex = (StrandVertex)0;
		vertex.Valid = Holds(from, to, first);
		vertex.UV = along < 0.5 ? b.UV : c.UV;
		// Where the vertex stands: on the strand's own level, and lying on skin on the skin itself, found
		// where the texture leads from the nearer point of the strand
		float3 foot = centre + heading * (tip * capLength * size) + across * (lateral * size);
		[branch] if (attached && contactDrop && PatchOffset > 0.0 && lying > 0.75) {
			float3 joined = JoinSkirt(instance, first, b, foot - centre, length(coatOffset));
			foot = centre + lerp(foot - centre, joined, smoothstep(0.75, 1.0, lying));
		}
		float3 footUp = up;
		bool onB = b.OnSkin > 0.5;
		bool onC = c.OnSkin > 0.5;
		float minAlignment = skinDraw != 0u ? BodyFluidsContact::BendLimit : 0.35;
		bool samePatch = onB && onC && b.Film == c.Film && Adjoin(b, c) && dot(b.Normal, c.Normal) > minAlignment;
		vertex.Valid = vertex.Valid && (!(onB && onC && b.Film == c.Film) || samePatch);
		[branch] if (lying > 0.0 && (onB || onC))
		{
			// Walk the connected chart first. Project only the cross section from its centre.
			float2 uv = b.UV + ToTexture(b, foot - (wetJet && samePatch ? centre : b.Position));
			float2 uvC = c.UV + ToTexture(c, foot - (wetJet && samePatch ? centre : c.Position));
			uint film = b.Film;
			float stepped = distance(foot, b.Position);
			float steppedC = distance(foot, c.Position);
			if (samePatch) {
				uv = lerp(uv, uvC, along);
				stepped = min(stepped, steppedC);
			} else if (onC && (!onB || along >= 0.5)) {
				uv = uvC;
				film = c.Film;
				stepped = steppedC;
			}
			Skin under = GetSkin(film, uv, true, false);
			float3 found = under.Now.Position + AtlasShift[film].xyz;
			float reach = FoundWithin + FoundSlack * stepped;
			float match = under.Now.Covered ? smoothstep(0.15, 0.65, dot(under.Now.Normal, up)) : 0.0;
			match *= 1.0 - smoothstep(0.5 * reach, reach, distance(found, foot));
			// Use one supported foot and normal. Blending twice left part of the tangent
			// plane sticking out of tight folds even at full contact.
			[branch] if (wetJet && samePatch && match < 1.0) {
				float2 start = lerp(b.UV, c.UV, along);
				float3 base = lerp(b.Position, c.Position, along);
				float lo = 0.0, hi = 1.0;
				float3 supported = base;
				float3 supportedNormal = underNormal;
				[loop] for (int i = 0; i < 3; ++i) {
					float t = 0.5 * (lo + hi);
					float2 at = lerp(start, uv, t);
					Skin probe = GetSkin(film, at, true, false);
					float3 p = probe.Now.Position + AtlasShift[film].xyz;
					if (probe.Now.Covered && dot(probe.Now.Normal, underNormal) > 0.35 &&
						distance(p, lerp(base, foot, t)) < 0.5 * (FoundWithin + FoundSlack * stepped * t)) {
						lo = t;
						supported = p;
						supportedNormal = probe.Now.Normal;
					} else
						hi = t;
				}
				found = lerp(supported, found, match);
				under.Now.Normal = normalize(lerp(supportedNormal, under.Now.Normal, match));
				uv = lerp(start, uv, lerp(lo, 1.0, match));
				match = 1.0;
			}
			foot = lerp(foot, found, lying * match);
			footUp = normalize(lerp(up, under.Now.Normal, lying * match));
			vertex.UV = lerp(vertex.UV, uv, match);
		}
		float3 footAcross = across - footUp * dot(across, footUp);
		footAcross = dot(footAcross, footAcross) < 1e-6 ? across : normalize(footAcross);
		float3 footHeading = cross(footUp, footAcross);

		float height = rise * size;
		float3 tubeNormal = normalize(footAcross * lean.x + footUp * lean.y + footHeading * lean.z);
		float3 coatNormal = normalize(footUp + lerp(3.0 * coatEdge, -2.0 * section.y, moving) * high *
			(footAcross * (coatOffset.x / wide) + footHeading * (coatOffset.y / max(capLength, 1e-4))));
		float3 dropNormal = normalize(footAcross * coatOffset.x + footUp * (circle.y * girth) + footHeading * (tip / max(capLength, 1e-4)));
		vertex.Normal = contactDrop ? normalize(lerp(dropNormal, coatNormal, coatProfile)) : tubeNormal;
		[branch] if (PatchOffset > 0.0 && attached && lying > 0.75 && (!contactDrop || circle.y >= 0.0)) {
			BlendCoat(instance, vertex.UV, lerp(b.AlongU, c.AlongU, along), lerp(b.AlongV, c.AlongV, along),
				footUp, torso, lying, height, vertex.Normal);
			rise = height / max(size, 1e-5);
		}
		vertex.Position = foot + footUp * height;
		vertex.PreviousPosition = vertex.Position + lerp(b.Shift, c.Shift, along);
		if (rooted)
			vertex.Normal = normalize(lerp(tubeNormal, b.Normal, rootBlend));
		vertex.Tangent = normalize(footHeading - vertex.Normal * dot(footHeading, vertex.Normal) + footAcross * 1e-4);
		vertex.Bitangent = cross(vertex.Normal, vertex.Tangent);
		vertex.Thickness = radius * lerp(taper.x, max(rise, 0.0), lying) +
		                   BodyFluidsContact::FluidStride * float((firstFlags & BodyFluidsContact::FluidMask) >> BodyFluidsContact::FluidShift);
		vertex.Contact = lerp(1.0, saturate(rise / high), lying);
		vertex.OnSkin = lying;
		vertex.OverSkin = lies > 0.0 ? saturate(onSkin / lies) : 0.0;
		if (rooted) {
			vertex.UV = b.UV;
			vertex.OnSkin = rootBlend;
			vertex.OverSkin = 1.0;
		}
		vertex.Coordinate = float3(lengthwise + 13.0 * seed + tip * capLength * radius, radius * shape * taper);
		return vertex;
	}

	StrandVertex GetStrandVertexOnGrid(uint instance, uint ring, uint side, float4x4 viewProj)
	{
		StrandVertex vertex = (StrandVertex)0;
		[branch] if (SurfaceResolution > 0)
			vertex = ReadSurface(instance, ring * (Sides + 1) + side);
		else
			vertex = GetTubeVertex(instance, ring, side, viewProj);
		return vertex;
	}

	StrandVertex GetStrandVertex(uint vertexID, float4x4 viewProj)
	{
		uint local = vertexID % SegmentVertices;
		uint corner = local % 6;
		uint quad = local / 6;
		uint ring = quad / Sides + (corner == 1 || corner == 4 || corner == 5 ? 1 : 0);
		uint side = quad % Sides + (corner == 2 || corner == 3 || corner == 5 ? 1 : 0);
		return GetStrandVertexOnGrid(vertexID / SegmentVertices, ring, side, viewProj);
	}
}

#endif  // __BODY_FLUIDS_STRAND_HLSLI__
