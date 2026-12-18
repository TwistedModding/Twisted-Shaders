#ifndef __BODY_FLUIDS_STRAND_HLSLI__
#define __BODY_FLUIDS_STRAND_HLSLI__

#include "BodyFluids/Atlas.hlsli"
#include "BodyFluids/Contact.hlsli"
#include "Common/Random.hlsli"

// A strand of fluid, in the air or lying on something, drawn as a tube through its points. The tube is made
// here, from the vertex's number alone: a point on skin is wherever the body's atlas says that point of the
// texture is this frame, so the strand moves with the skin. In the air the tube is round. Lying on skin it is
// a low dome, and each of its vertices is laid on the skin the atlas has under it, so it follows the body.
// Lying on anything else, the world or what a character wears, it is a dome on the plane it was found on.
namespace BodyFluids
{
	// Mirrored by BodyFluids::StrandPoint
	struct StrandPoint
	{
		float3 Position;  // of a point in the air, relative to the camera
		float Radius;
		float2 UV;  // of a point on skin, on the body texture
		uint Film;  // which atlas that body's is
		uint Flags;
		float3 Motion;  // where it was last frame, from where it is: through the air, or over the skin
		float Spread;   // of a point on skin: how many times its first width it has spread to
		float Along;    // how far along the strand it is, game units, as the strand left the tip
		float Seed;     // tells one strand's unevenness from another's
		float Reach;    // how far the next point may be for the stretch between them to hold, game units
		float3 Normal;  // of what a point lies on that is not skin
		float2 SkinRun; // the downhill direction and extension of a running bead, in skin UVs
	};

	static const uint PointOnSkin = 1;
	static const uint PointFirst = 2;  // the strand starts here
	static const uint PointLast = 4;   // and ends here
	static const uint PointTail = 8;   // what a point that runs over skin drags behind it; that point is the one beside it
	static const uint PointOnSurface = 16;  // lies on something that is not skin, at Position, facing Normal
	static const uint PointHanging = 32;
	static const uint PointOnTorso = 64;
	// Set on a segment that runs from a point to itself: a drop
	static const uint SegmentDrop = 0x80000000;

	StructuredBuffer<StrandPoint> StrandPoints : register(t94);
	StructuredBuffer<uint> StrandSegments : register(t95);  // first point of each segment drawn
	// One of each for each film; mirror kMaxFilms
	Texture2D<float4> Atlases[16] : register(t96);
	Texture2D<float4> PreviousAtlases[16] : register(t112);

	cbuffer StrandData : register(b3)
	{
		float3 PreviousShift;  // added to a position, gives it relative to last frame's camera
		uint SegmentOffset;
		float HalfHeight;  // of what is drawn to, pixels
		float3 pad;
		float4 AtlasShift[16];  // XYZ rebases the atlas position to the current camera, W says it was drawn this frame
	};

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

	// viewProj takes a position relative to the camera to clip space
	StrandVertex GetStrandVertexOnGrid(uint instance, uint ring, uint side, float4x4 viewProj)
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
		float3 underNormal = normalize(lerp(b.Normal, c.Normal, along) + float3(0.0, 0.0, 1e-5));
		float3 alongSkin = heading - underNormal * dot(heading, underNormal);
		float runLength = 0.0;
		if (drop && b.OnSkin > 0.5) {
			float2 runUV = StrandPoints[first].SkinRun;
			float3 run = b.AlongU * runUV.x + b.AlongV * runUV.y;
			run -= underNormal * dot(run, underNormal);
			runLength = length(run);
			if (runLength > 1e-4)
				alongSkin = run / runLength;
		}
		float level = length(alongSkin);
		if (level < 1e-3) {
			alongSkin = cross(underNormal, float3(1.0, 0.0, 0.0));
			if (dot(alongSkin, alongSkin) < 0.01)
				alongSkin = cross(underNormal, float3(0.0, 1.0, 0.0));
		}
		bool single = distance(b.Position, c.Position) < 1e-4;
		float lying = settled * (single ? 1.0 : smoothstep(LyingFrom, LyingFull, level));
		bool contactDrop = drop && (firstFlags & BodyFluidsContact::ImpactFlag) && b.Lying > 0.5;
		if (!contactDrop)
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
		float lump = lerp(GetLump(lengthwise, seed), 1.0, coatProfile);
		float even = lerp(b.Radius, c.Radius, eased * eased * (3.0 - 2.0 * eased));
		float baseRadius = even * lump;
		float neck = 0.0;
		if (!drop && ((firstFlags | secondFlags) & PointHanging)) {
			float reference = max(abs(c.Along - b.Along), 0.06);
			float stretch = distance(b.Position, c.Position) / reference;
			neck = lerp(0.22, 0.45, smoothstep(1.35, 5.5, stretch));
		}
		float acrossNeck = along * (1.0 - along);
		float neckScale = 1.0 - 16.0 * neck * acrossNeck * acrossNeck;
		float radius = baseRadius * neckScale;
		// How fast it widens along its length, as radius to length
		float widening = 0.0;
		if (!rounded && pace > 1e-3) {
			float lumpRise = (GetLump(lengthwise + LumpStep, seed) - lump) / LumpStep;
			float neckSlope = -32.0 * neck * acrossNeck * (1.0 - 2.0 * along);
			float baseSlope = (c.Radius - b.Radius) * 6.0 * eased * (1.0 - eased) / span * lump + even * lumpRise * (c.Along - b.Along);
			widening = (baseSlope * neckScale + baseRadius * neckSlope) / pace;
			widening = clamp(widening, -MaxWidening, MaxWidening);
		}

		// Round the tube, in radii across and up, with how each changes from one side to the next. In the air
		// it is a circle that starts and ends underneath. Lying on skin the circle opens there into a dome
		// from one rim to the other: rounded over the top as a bead is, and level with the skin at the rims.
		float spread = lerp(b.Spread, c.Spread, along);
		float torso = lerp((firstFlags & PointOnTorso) ? 1.0 : 0.0, (secondFlags & PointOnTorso) ? 1.0 : 0.0, along);
		float wide = BodyFluidsContact::CoatWidth(spread, torso);
		float runRadii = min(runLength / max(radius, 1e-5), 2.2);
		float high = lerp(0.80 / spread, BodyFluidsContact::CoatHeight(even, spread, torso), onSkin) / (1.0 + 0.14 * runRadii);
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
		float2 taper = GetCapTaper(saturate(cos(turn)), lying);
		uint tipFlags = turn < 0.0 ? firstFlags : secondFlags;
		float airCap = (tipFlags & PointHanging) ? 1.9 : 1.25;
		float capLength = lerp(airCap, wide, lying);
		if (turn < 0.0)
			capLength += runRadii * lying;
		// How high over the strand's middle, or over the skin, the surface is there, in radii
		float rise = shape.y * taper.y - lying * high * BodyFluidsContact::SkinSink;
		float girth = saturate(cos(turn));
		float contactWidth = lerp(1.0, wide, coatProfile);
		float lateral = contactDrop ? circle.x * girth * contactWidth : shape.x * taper.x;
		float2 coatOffset = float2(circle.x * girth, tip);
		float coatEdge = sqrt(saturate(1.0 - dot(coatOffset, coatOffset)));
		float coatRise = high * coatEdge * coatEdge * coatEdge;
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
		float lengthShaded = rounded ? capLength : 1.0;
		float2 slope = rounded ? -tipShaded * float2(widthSlope, heightSlope) : widening;
		float3 lean = float3(lengthShaded * shapeTurn.y * taperShaded.y, -lengthShaded * shapeTurn.x * taperShaded.x,
			shapeTurn.x * shape.y * slope.y - shape.x * shapeTurn.y * slope.x);

		float pixel = max(mul(viewProj, float4(centre, 1.0)).w, 0.0) / (length(viewProj[1].xyz) * max(HalfHeight, 1.0));
		float broadest = radius * lerp(1.0, max(wide, high), lying);
		float size = radius * (HalfHeight < 1.0 ? 1.0 : max(1.0, MinPixels * pixel / max(broadest, 1e-5)));

		StrandVertex vertex;
		vertex.Valid = Holds(from, to, first);
		vertex.UV = along < 0.5 ? b.UV : c.UV;
		// Where the vertex stands: on the strand's own level, and lying on skin on the skin itself, found
		// where the texture leads from the nearer point of the strand
		float3 foot = centre + heading * (tip * capLength * size) + across * (lateral * size);
		float3 footUp = up;
		bool onB = b.OnSkin > 0.5;
		bool onC = c.OnSkin > 0.5;
		bool samePatch = onB && onC && b.Film == c.Film && Adjoin(b, c) && dot(b.Normal, c.Normal) > 0.35;
		vertex.Valid = vertex.Valid && (!(onB && onC && b.Film == c.Film) || samePatch);
		[branch] if (lying > 0.0 && (onB || onC))
		{
			float2 uv = b.UV + ToTexture(b, foot - b.Position);
			float2 uvC = c.UV + ToTexture(c, foot - c.Position);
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
			if (under.Now.Covered) {
				float reach = FoundWithin + FoundSlack * stepped;
				float match = smoothstep(0.15, 0.65, dot(under.Now.Normal, up));
				match *= 1.0 - smoothstep(0.5 * reach, reach, distance(found, foot));
				foot = lerp(foot, found, lying * match);
				footUp = normalize(lerp(up, under.Now.Normal, lying * match));
				vertex.UV = lerp(vertex.UV, uv, match);
			}
		}
		float3 footAcross = across - footUp * dot(across, footUp);
		footAcross = dot(footAcross, footAcross) < 1e-6 ? across : normalize(footAcross);
		float3 footHeading = cross(footUp, footAcross);

		vertex.Position = foot + footUp * (rise * size);
		vertex.PreviousPosition = vertex.Position + lerp(b.Shift, c.Shift, along);
		float3 tubeNormal = normalize(footAcross * lean.x + footUp * lean.y + footHeading * lean.z);
		float3 coatNormal = normalize(footUp + 3.0 * high * coatEdge *
			(footAcross * (coatOffset.x / wide) + footHeading * (coatOffset.y / max(capLength, 1e-4))));
		float3 dropNormal = normalize(footAcross * coatOffset.x + footUp * (circle.y * girth) + footHeading * (tip / max(capLength, 1e-4)));
		vertex.Normal = contactDrop ? normalize(lerp(dropNormal, coatNormal, coatProfile)) : tubeNormal;
		vertex.Tangent = normalize(footHeading - vertex.Normal * dot(footHeading, vertex.Normal) + footAcross * 1e-4);
		vertex.Bitangent = cross(vertex.Normal, vertex.Tangent);
		vertex.Thickness = radius * lerp(taper.x, max(rise, 0.0), lying) +
		                   BodyFluidsContact::FluidStride * float((firstFlags & BodyFluidsContact::FluidMask) >> BodyFluidsContact::FluidShift);
		vertex.Contact = lerp(1.0, saturate(rise / high), lying);
		vertex.OnSkin = lying;
		vertex.OverSkin = lies > 0.0 ? saturate(onSkin / lies) : 0.0;
		vertex.Coordinate = float3(lengthwise + 13.0 * seed + tip * capLength * radius, radius * shape * taper);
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
