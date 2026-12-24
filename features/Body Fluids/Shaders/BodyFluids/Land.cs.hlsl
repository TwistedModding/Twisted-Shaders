// Finds where fluid in flight lands.
// main marks, for each flight, the first point of a body's skin its path enters and the first it leaves by,
// against that body's atlas; Probe reads the surface where it enters, and at the points of the skin it is asked
// about. Ground follows each path through the frame's depth, for anything else it meets: the world, and what
// characters wear.

#include "BodyFluids/Atlas.hlsli"

// Fluid in flight; mirrored by BodyFluids::Flight
struct Flight
{
	float3 Position;  // relative to the camera of the frame the flights were gathered in
	float Fall;       // 1 where it falls freely, 0 where its path is straight
	float3 Velocity;  // game units per second
	float Radius;     // a path this close to a point of the skin meets it; 0 for LandData's
	// Skin it does not land on: that of the film in the bits from 20 up, within AvoidTexels of the texel in the low 20
	uint Avoid;
	float AvoidTexels;
	uint Skip;  // films it does not land on, a bit for each
	float pad;
	float3 Previous;
	float Rewind;
};

float3 FlightPosition(Flight flight, float3 gravity, float time)
{
	if (time < flight.Rewind)
		return lerp(flight.Previous, flight.Position, time / flight.Rewind);
	time -= flight.Rewind;
	return flight.Position + flight.Velocity * time + 0.5 * gravity * time * time;
}

Texture2D<float4> Atlas : register(t0);
StructuredBuffer<Flight> Flights : register(t1);
Texture2D<float4> PreviousAtlas : register(t4);

// One landing per flight; mirrored by BodyFluids::Landing. The first 64 bytes are the skin's, the rest Ground's.
RWByteAddressBuffer Landings : register(u0);
static const uint RecordSize = 128;
static const uint GroundRecord = 64;
static const uint FlightSlots = 256;  // kMaxFlights. Skin surveys follow the flight records.

cbuffer LandData : register(b0)
{
	float3 BoundsMin;  // of every path over the time looked ahead, relative to the atlas's camera
	uint Count;
	float3 BoundsMax;
	float Horizon;  // seconds looked ahead
	float3 Gravity;
	float Radius;  // a path this close to a point of the skin meets it
	float3 Shift;  // from the flights' camera to the atlas's
	uint Film;
	float3 PreviousShift;
	float SampleSeconds;
};

// Time is packed into the top 8 bits of a key, the film into the next 4 and the texel into the low 20
static const float TimeSteps = 255.0;

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {
	if (any(id.xy >= BodyFluids::AtlasSize))
		return;
	float4 texel = Atlas[id.xy];
	if (texel.w == 0.0 || any(texel.xyz < BoundsMin) || any(texel.xyz > BoundsMax))
		return;

	BodyFluids::Surface surface = BodyFluids::GetSurface(Atlas, id.xy);
	float3 normal = surface.Normal;
	// Cover the corners of a texel even where the UV map is coarser than the strand.
	float3 du = surface.AlongU / BodyFluids::AtlasSize;
	float3 dv = surface.AlongV / BodyFluids::AtlasSize;
	float texelRadiusSq = 0.25 * (dot(du, du) + dot(dv, dv) + 2.0 * abs(dot(du, dv)));
	for (uint i = 0; i < Count; ++i) {
		Flight flight = Flights[i];
		if ((flight.Skip >> Film) & 1)
			continue;
		uint avoid = flight.Avoid;
		float2 fromAvoided = float2(id.xy) - float2((avoid & 0xFFFFF) % BodyFluids::AtlasSize, (avoid & 0xFFFFF) / BodyFluids::AtlasSize);
		if ((avoid >> 20) == Film && dot(fromAvoided, fromAvoided) < flight.AvoidTexels * flight.AvoidTexels)
			continue;

		float3 start = flight.Position + Shift;
		float3 velocity = flight.Velocity;
		float3 gravity = Gravity * flight.Fall;
		float radius = flight.Radius > 0.0 ? flight.Radius : Radius;
		float radiusSq = max(radius * radius, min(texelRadiusSq, Radius * Radius));
		float ahead = Horizon - flight.Rewind;

		// When the path is nearest: as if it were straight, then once more with its fall
		float time = clamp(dot(texel.xyz - start, velocity) / max(dot(velocity, velocity), 1e-6), 0.0, ahead);
		float3 apart = start + velocity * time + 0.5 * gravity * time * time - texel.xyz;
		float3 speed = velocity + gravity * time;
		time = clamp(time - dot(apart, speed) / max(dot(speed, speed) + dot(apart, gravity), 1e-6), 0.0, ahead);
		apart = start + velocity * time + 0.5 * gravity * time * time - texel.xyz;
		speed = velocity + gravity * time;
		time += flight.Rewind;
		float3 origin = start;
		if (flight.Rewind > 0.0) {
			float3 previous = flight.Previous + Shift;
			float3 movement = start - previous;
			float3 offset = previous - texel.xyz;
			float movementNormal = dot(movement, normal);
			float crossing = abs(movementNormal) > 1e-6 ? -dot(offset, normal) / movementNormal : -1.0;
			if (crossing >= 0.0 && crossing <= 1.0) {
				float3 swept = offset + movement * crossing;
				if (dot(swept, swept) <= radiusSq) {
					origin = previous;
					apart = swept;
					time = crossing * flight.Rewind;
					speed = movement / flight.Rewind;
				}
			}
		}
		if (dot(apart, apart) > radiusSq)
			continue;

		// It goes in through skin it began in front of, and comes out through skin it began behind; skin it
		// only passes by, it does not meet
		float inFront = dot(origin - texel.xyz, normal);
		float outward = dot(speed, normal);
		bool behind = inFront < -0.5 * radius;
		if (behind == (outward <= 0.0))
			continue;
		uint key = (uint(time / Horizon * TimeSteps) << 24) | (Film << 20) | (id.y * BodyFluids::AtlasSize + id.x);
		Landings.InterlockedMin(i * RecordSize + (behind ? 4 : 0), key);
	}
}

void Store3(uint address, float3 value)
{
	Landings.Store3(address, asuint(value));
}

float3 NormalSlope(int2 texel, int2 step, float3 normal)
{
	int2 before = clamp(texel - step, 0, int(BodyFluids::AtlasSize) - 1);
	int2 after = clamp(texel + step, 0, int(BodyFluids::AtlasSize) - 1);
	float4 center = Atlas[texel];
	float3 left = normal, right = normal;
	int span = 0;
	if (any(before != texel) && BodyFluids::SamePatch(center, Atlas[before], 1.0)) {
		float3 found = BodyFluids::GetSurface(Atlas, before).Normal;
		if (dot(found, normal) > 0.75) {
			left = found;
			span += max(texel.x - before.x, texel.y - before.y);
		}
	}
	if (any(after != texel) && BodyFluids::SamePatch(center, Atlas[after], 1.0)) {
		float3 found = BodyFluids::GetSurface(Atlas, after).Normal;
		if (dot(found, normal) > 0.75) {
			right = found;
			span += max(after.x - texel.x, after.y - texel.y);
		}
	}
	return (right - left) * (float(BodyFluids::AtlasSize) / max(span, 1));
}

// A bead can reach the downhill side of a rounded ledge while its centre is still level.
float3 RimSlope(BodyFluids::Surface surface, float2 uv, float radius)
{
	float3 slope = 0.0;
	float4 anchor = Atlas[int2(uv * BodyFluids::AtlasSize)];
	[loop] for (uint i = 0; i < 8; ++i) {
		uint spoke = i < 4 ? i : i + 1;
		float2 axis = float2(spoke % 3u, spoke / 3u) - 1.0;
		float3 tangent = axis.x * surface.AlongU + axis.y * surface.AlongV;
		float scale = radius / max(length(tangent), 1e-5);
		float2 stepUV = axis * (0.25 * scale);
		float3 stepWorld = tangent * (0.25 * scale);
		float4 last = anchor;
		float grade = 0.0;
		float downhill = min(0.0, stepWorld.z * (4.0 / radius));
		[loop] for (int j = 1; j <= 4; ++j) {
			float2 at = uv + j * stepUV;
			float4 samplePos = Atlas[int2(at * BodyFluids::AtlasSize)];
			float3 delta = samplePos.xyz - last.xyz;
			if (!BodyFluids::SamePatch(last, samplePos, 0.45 * radius + 0.04) || dot(delta, stepWorld) < 0.0)
				break;
			last = samplePos;
			// Only the extra descent around a convex rim adds to the centre's slope.
			grade = max(grade, -delta.z / max(length(delta), 1e-5) + downhill);
		}
		slope += tangent * (scale / radius) * saturate((grade - 0.06) * 1.2);
	}
	return slope / max(2.0, length(slope));
}

[numthreads(64, 1, 1)] void Probe(uint3 id : SV_DispatchThreadID) {
	if (id.x >= Count)
		return;
	uint base = id.x * RecordSize;
	uint key = Landings.Load(base);
	if (key == 0xFFFFFFFF || ((key >> 20) & 15) != Film)
		return;

	uint index = key & 0xFFFFF;
	int2 texel = int2(index % BodyFluids::AtlasSize, index / BodyFluids::AtlasSize);
	float2 uv = (texel + 0.5) / BodyFluids::AtlasSize;
	BodyFluids::Surface surface;
	if (id.x < FlightSlots)
		surface = BodyFluids::GetSurface(Atlas, texel);
	else {
		uv = asfloat(Landings.Load2(base + 44));
		surface = BodyFluids::GetSmoothSurface(Atlas, uv);
		float4 previous = BodyFluids::GetSmoothPosition(PreviousAtlas, uv);
		// Only survey slots reuse the ground payload. Flight slots retain their ground hit.
		float radius = asfloat(Landings.Load(base + GroundRecord));
		float3 rim = 0.0;
		[branch] if (surface.Covered && surface.Normal.z > 0.0 && radius > 0.0)
			rim = RimSlope(surface, uv, radius);
		Store3(base + 116, rim);
		Store3(base + GroundRecord + 8, surface.Covered ? NormalSlope(texel, int2(2, 0), surface.Normal) : 0.0);
		Store3(base + GroundRecord + 20, surface.Covered ? NormalSlope(texel, int2(0, 2), surface.Normal) : 0.0);
		bool valid = surface.Covered && previous.w > 0.0 && SampleSeconds > 0.0;
		Store3(base + 100, valid ? (surface.Position - previous.xyz - PreviousShift) / SampleSeconds : 0.0);
		Landings.Store(base + 112, valid ? 1u : 0u);
	}
	Store3(base + 8, surface.Position);
	Store3(base + 20, surface.AlongU);
	Store3(base + 32, surface.AlongV);
	Landings.Store2(base + 44, asuint(uv));
	// None where the texture covers no skin there
	Store3(base + 52, surface.Covered ? surface.Normal : 0.0);
}

// Everything the depth pass drew: all that is solid and not see-through, as the frame's camera sees it, before
// anything else is drawn over it. Fluid in the air is not in it.
Texture2D<float> SceneDepth : register(t2);
// Which character each pixel showed last frame, by its number in the cast as a share of 255; 0 for none
Texture2D<float> Owners : register(t3);

cbuffer GroundData : register(b1)
{
	row_major float4x4 ViewProj;  // takes a position relative to the camera to clip space
	row_major float4x4 ViewProjInverse;
	float2 ScreenScale;  // from a point of the screen, 0 to 1 across it, to a pixel of the depth texture
	uint GroundCount;
	float GroundHorizon;  // seconds looked ahead
	float3 GroundGravity;
	float Thickness;  // a path that comes out further than this behind a surface in one step went behind it, not into it
};

// Steps a path is followed in, and pixels to each side of one the slope of the surface there is measured over
static const uint GroundSteps = 32;
static const int NormalSpan = 2;
// Bits of what Ground found; mirrored by BodyFluids
static const uint GroundMet = 1;    // the path goes into a surface
static const uint GroundClear = 2;  // it was all in sight, in front of what is drawn there, and goes into nothing

int2 ToPixel(float2 screen)
{
	return clamp(int2(screen * ScreenScale), 0, int2(ScreenScale) - 1);
}

bool Reconstruct(int2 pixel, out float3 position)
{
	pixel = clamp(pixel, 0, int2(ScreenScale) - 1);
	position = 0.0;
	float depth = SceneDepth.Load(int3(pixel, 0));
	// The clear value is an endpoint in either depth convention.
	if (depth <= 0.0 || depth >= 1.0 || !isfinite(depth))
		return false;
	float2 screen = (pixel + 0.5) / ScreenScale;
	float2 ndc = screen * float2(2.0, -2.0) + float2(-1.0, 1.0);
	float4 found = mul(ViewProjInverse, float4(ndc, depth, 1.0));
	if (abs(found.w) < 1e-8)
		return false;
	position = found.xyz / found.w;
	return all(isfinite(position));
}

// False where the position is off the screen or behind the camera.
bool Project(float3 position, out int2 pixel)
{
	pixel = 0;
	float4 clip = mul(ViewProj, float4(position, 1.0));
	if (clip.w <= 1e-3)
		return false;
	float2 ndc = clip.xy / clip.w;
	float2 screen = ndc * float2(0.5, -0.5) + 0.5;
	if (any(screen <= 0.0) || any(screen >= 1.0))
		return false;
	pixel = ToPixel(screen);
	return true;
}

float3 SurfaceSlope(int2 pixel, int2 step, float3 here)
{
	float3 after, before;
	bool right = Reconstruct(pixel + step, after);
	bool left = Reconstruct(pixel - step, before);
	float3 forward = after - here;
	float3 backward = here - before;
	if (right && (!left || dot(forward, forward) < dot(backward, backward)))
		return forward;
	return left ? backward : 0.0;
}

// The surface faces the camera. Across an edge its slope is taken on the side that stays on it.
float3 GetNormal(int2 pixel)
{
	float3 here;
	if (!Reconstruct(pixel, here))
		return float3(0.0, 0.0, 1.0);
	float3 normal = cross(SurfaceSlope(pixel, int2(NormalSpan, 0), here), SurfaceSlope(pixel, int2(0, NormalSpan), here));
	float size = length(normal);
	if (!isfinite(size) || size < 1e-8)
		return -normalize(here);
	normal /= size;
	return dot(normal, here) > 0.0 ? -normal : normal;
}

[numthreads(64, 1, 1)] void Ground(uint3 id : SV_DispatchThreadID) {
	if (id.x >= GroundCount)
		return;
	Flight flight = Flights[id.x];
	float3 gravity = GroundGravity * flight.Fall;

	uint state = GroundClear;
	float metTime = -1.0;
	float lastTime = 0.0;
	float lastBehind = 0.0;
	float3 last = flight.Position;
	bool lastSeen = false;
	int2 hitPixel = 0;
	[loop] for (uint step = 0; step <= GroundSteps; ++step)
	{
		float time = GroundHorizon * step / GroundSteps;
		float3 at = FlightPosition(flight, gravity, time);
		int2 pixel;
		float3 surface = 0.0;
		bool projected = Project(at, pixel);
		bool seen = projected && Reconstruct(pixel, surface);
		// How far past the surface on its line of sight it is
		float behind = length(at) - length(surface);
		if (!projected || (seen && behind > 0.0)) {
			// Past it now and in front of it a step ago, and not by more than it moved: it went into that surface,
			// not behind something nearer
			if (seen && lastSeen && lastBehind <= 0.0 && behind - lastBehind <= distance(at, last) + Thickness) {
				metTime = lerp(lastTime, time, -lastBehind / max(behind - lastBehind, 1e-6));
				hitPixel = pixel;
				state = GroundMet;
				break;
			}
			state &= ~GroundClear;
		}
		lastSeen = seen;
		lastBehind = behind;
		lastTime = time;
		last = at;
	}

	uint base = id.x * RecordSize + GroundRecord;
	Landings.Store2(base, uint2(asuint(metTime), state));
	if (state & GroundMet) {
		float3 met = FlightPosition(flight, gravity, metTime);
		Store3(base + 8, met);
		Store3(base + 20, GetNormal(hitPixel));
		Landings.Store(base + 32, uint(Owners.Load(int3(hitPixel, 0)) * 255.0 + 0.5));
	}
}
