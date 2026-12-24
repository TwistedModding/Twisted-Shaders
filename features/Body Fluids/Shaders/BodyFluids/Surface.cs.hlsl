#include "BodyFluids/Atlas.hlsli"
#include "BodyFluids/Contact.hlsli"
#include "BodyFluids/StrandData.hlsli"

namespace BodyFluids
{
	StructuredBuffer<StrandPoint> Points : register(t0);
	StructuredBuffer<uint> Tiles : register(t1);
	Texture2D<float4> Skin : register(t2);
	Texture2D<float4> PreviousSkin : register(t3);
	Texture2D<float> FilmDepth : register(t4);
	Texture2D<uint> FilmKind : register(t5);
	RWStructuredBuffer<SurfaceVertex> Output : register(u0);

	struct Kernel
	{
		float3 Origin;
		float Radius;
		float3 Normal;
		float Run;
		float3 Direction;
		float Spread;
		float3 Motion;
		float Impact;
		float3 Link;
		float EndRadius;
		float Draw;
		float2 UV;
		float2 Span;
		float2 Support;
		float Trail;
	};

	static const uint Padded = Row + 2;
	groupshared Kernel kernels[64];
	groupshared float4 samples[Padded * Padded];

	float Deposit(int2 texel, uint kind)
	{
		return FilmKind[texel] == kind ? FilmDepth[texel] : 0;
	}

	float Film(float2 uv, uint fluid)
	{
		uint kind = fluid | BodyFluidsContact::JetFilm;
		float2 xy = uv * 2048 - 0.5;
		int2 p = int2(floor(xy));
		float2 f = frac(xy);
		return lerp(lerp(Deposit(p, kind), Deposit(p + int2(1, 0), kind), f.x),
			lerp(Deposit(p + int2(0, 1), kind), Deposit(p + 1, kind), f.x), f.y);
	}

	Kernel Prepare(uint entry)
	{
		uint index = entry & 2047u;
		StrandPoint p = Points[index];
		Surface s = GetSmoothSurface(Skin, p.UV);
		Kernel k = (Kernel)0;
		k.UV = p.UV;
		k.Support = float2((entry >> 11) & 1023u, (entry >> 21) & 1023u) / SurfaceResolution;
		k.Origin = s.Position;
		k.Normal = s.Normal;
		k.Radius = s.Covered ? p.Radius : 0;
		k.Spread = max(1, p.Spread);
		k.Motion = p.Motion;
		k.Impact = BodyFluidsContact::Ease(float((p.Flags >> BodyFluidsContact::ImpactShift) & 255u) / 255.0);
		float3 path = s.AlongU * p.SkinRun.x + s.AlongV * p.SkinRun.y;
		k.Run = length(path);
		float3 downhill = s.Normal * s.Normal.z - float3(0, 0, 1);
		float3 fallback = dot(downhill, downhill) > 1e-5 ? downhill : cross(s.Normal, float3(1, 0, 0));
		uint fluid = (p.Flags & BodyFluidsContact::FluidMask) >> BodyFluidsContact::FluidShift;
		// The film marks the track. Only active contacts and links displace the mesh.
		float travel = k.Run / max(0.01, k.Radius);
		k.Trail = k.Impact * smoothstep(0, 0.4, travel + length(downhill)) * smoothstep(0, 0.0003, Film(p.UV, fluid));
		float3 axis = path + fallback * (0.1 * k.Radius * k.Trail * (1 - smoothstep(0, 0.3, travel)));
		k.Direction = dot(axis, axis) > 1e-10 ? normalize(axis) : normalize(fallback);
		if (entry & SegmentDrop) {
			StrandPoint b = Points[index + 1];
			Surface to = GetSmoothSurface(Skin, b.UV);
			float3 chord = to.Position - s.Position;
			float gap = length(chord);
			float2 span = b.UV - p.UV;
			float led = length(s.AlongU * span.x + s.AlongV * span.y);
			if (to.Covered && gap > 0.001 && gap <= min(p.Reach, 1.85) && dot(s.Normal, to.Normal) > BodyFluidsContact::BendLimit &&
				led <= 2 * gap + 0.05 && gap <= 2 * led + 0.05) {
				k.Link = chord;
				k.Span = span;
				k.EndRadius = b.Radius;
				k.Draw = max(0.0, (float((p.Flags >> BodyFluidsContact::DrawShift) & 255u) - 1.0) / 254.0);
			}
		}
		return k;
	}

	float SmoothUnion(float a, float b, float blend)
	{
		float t = saturate(0.5 + 0.5 * (b - a) / max(blend, 1e-6));
		return lerp(a, b, t) + blend * t * (1 - t);
	}

	// surf31's gradient-scaled ellipsoid distance and polynomial smooth union.
	float Merge(float field, float3 q, float3 axes)
	{
		float3 inv = rcp(max(axes, 0.0001));
		float3 local = q * inv;
		float s = dot(local, local);
		if (s > 6.25)
			return field;
		float r = min(axes.x, min(axes.y, axes.z));
		float root = sqrt(s);
		float d = s < 1e-5 ? r : (1 - s) * root / ((1 + root) * max(length(local * inv), 0.001));
		float blend = clamp(0.45 * r, 0.015, 0.065);
		return SmoothUnion(field, d, blend);
	}

	float Field(Surface skin, float2 uv, float z, uint count, out float3 motion)
	{
		float field = -100;
		float total = 0;
		motion = 0;
		[loop] for (uint i = 0; i < count; ++i) {
			Kernel k = kernels[i];
			float facing = dot(k.Normal, skin.Normal);
			if (k.Radius <= 0 || facing < -0.22 || k.Impact <= 0)
				continue;
			float3 arc = skin.Position - k.Origin;
			float dist = length(arc);
			float2 offset = uv - k.UV;
			if (length(offset) > 0.001 + 0.09 * dist && length(skin.AlongU * offset.x + skin.AlongV * offset.y) > 2 * dist + 0.01)
				continue;
			float3 mid = k.Normal + skin.Normal;
			float3 unfolded = arc - mid * (dot(arc, k.Normal) / (1 + facing));
			float mag = length(unfolded);
			float2 normalized = abs(offset) / k.Support;
			float weight = 1 - smoothstep(0.85, 1, max(normalized.x, normalized.y));
			if (mag >= 0.45 * dist && weight > 0) {
				float influence = weight / (0.0001 + dist * dist);
				motion += k.Motion * influence;
				total += influence;
				float3 local = unfolded * (dist * (1 + 0.09 * (1 - facing)) / max(mag, 1e-6));
				float x = dot(local, k.Direction);
				float y = dot(local, cross(k.Normal, k.Direction));
				float width = k.Radius * k.Spread;
				float b = width / (1 + 0.48 * k.Run);
				float l = width * 1.24 + 0.26 * k.Run;
				float h = 0.80 * k.Radius / (k.Spread * (1 + 0.14 * min(2.2, 0.8 * k.Run / k.Radius)));
				// A sliding contact stretches upstream. Flatten its lengthwise profile so adjacent samples share a ridge.
				float front = lerp(l - 0.12 * k.Run, 0.36 * width, k.Trail);
				float back = lerp(l + 0.12 * k.Run, 1.83 * width + 0.95 * k.Run, k.Trail);
				float t = saturate((front - x) / (front + back));
				float taper = lerp(1, 0.65 - 0.37 * t, k.Trail);
				float3 q = float3(x + 0.5 * (back - front), y, z / (k.Impact * weight));
				l = 0.5 * (front + back);
				q.x *= lerp(1, abs(q.x) / l, k.Trail);
				field = Merge(field, q, float3(l, b * taper, lerp(max(0.018, 0.52 * h), 1.60 * taper * h, k.Trail)));
				if (k.Trail < 1) {
					field = Merge(field, q, float3(0.73 * l, 0.72 * b, max(0.018, h)) * (1 - k.Trail));
					if (k.Run > 0.04)
						field = Merge(field, float3(x + 0.40 * k.Run, y, q.z), float3(0.50 * k.Run, 0.46 * b, max(0.018, 0.46 * h)) * (1 - k.Trail));
				}
			}
			if (k.EndRadius > 0) {
				float t = saturate(dot(arc, k.Link) / max(1e-8, dot(k.Link, k.Link)));
				float q = 4 * t * (1 - t);
				float scale = (1 - BodyFluidsContact::Pinch(k.Draw) * q) * (1 - BodyFluidsContact::Retract(k.Draw) * q);
				float r = lerp(k.Radius, k.EndRadius, t) * scale;
				r *= lerp(1 - 0.10 * sin(3.14159265 * t), 0.73, k.Trail);
				float2 delta = uv - (k.UV + t * k.Span);
				float side = length(skin.AlongU * delta.x + skin.AlongV * delta.y);
				if (r >= 0.012 && side < 1.6 * r && all(abs(delta) < k.Support))
					field = Merge(field, float3(0, side, z / k.Impact), float3(0.113, 1.22 * r, 0.89 * r));
			}
		}
		motion /= max(total, 1e-6);
		return field;
	}

	// Solve only the exposed zero crossing along the skin normal.
	float Height(Surface skin, float2 uv, uint count, out float3 motion)
	{
		float atSkin = Field(skin, uv, 0, count, motion);
		if (!skin.Covered)
			return 0;
		float lo = 0, hi = 0.25;
		float3 ignored;
		if (atSkin > 0) {
			if (Field(skin, uv, hi, count, ignored) > 0)
				hi = 1;
			[loop] for (uint j = 0; j < 9; ++j) {
				float z = (lo + hi) * 0.5;
				if (Field(skin, uv, z, count, ignored) > 0)
					lo = z;
				else
					hi = z;
			}
		}
		return lo;
	}

	void Build(uint tile, uint2 xy, uint lane)
	{
		uint header = SegmentOffset + 3 * tile;
		uint key = Tiles[header], count = Tiles[header + 2];
		uint film = Points[Tiles[Tiles[header + 1]] & 2047u].Film;
		if (lane < count)
			kernels[lane] = Prepare(Tiles[Tiles[header + 1] + lane]);
		GroupMemoryBarrierWithGroupSync();

		int2 coord = int2(key & 255, (key >> 8) & 255) * int(TileSide) + int2(xy) - 1;
		float2 uv = float2(coord) / SurfaceResolution;
		Surface skin = GetSmoothSurface(Skin, uv);
		float3 motion;
		float h = Height(skin, uv, count, motion);
		float3 pos = skin.Position + skin.Normal * (h > 0 ? h : -0.004);
		samples[lane] = float4(pos, skin.Covered ? h : -1);
		GroupMemoryBarrierWithGroupSync();

		if (any(xy == 0) || any(xy > Row))
			return;
		float4 a = samples[lane - 1], b = samples[lane + 1], c = samples[lane - Padded], d = samples[lane + Padded];
		float3 n = cross(b.xyz - a.xyz, d.xyz - c.xyz);
		float lowest = min(min(a.w, b.w), min(c.w, d.w));
		float span = max(distance(a.xyz, b.xyz), distance(c.xyz, d.xyz));
		if (lowest < 0 || span > 0.45 || dot(n, n) < 1e-14)
			n = skin.Normal;
		else
			n = normalize(n) * (dot(n, skin.Normal) < 0 ? -1 : 1);
		float4 shift = AtlasShift[film];
		float4 prev = GetSmoothPosition(PreviousSkin, uv);
		SurfaceVertex v;
		v.Position = pos + shift.xyz;
		if (lowest > 0 && span < 0.25) {
			float4 avg = 0.25 * (a + b + c + d);
			v.Position += 0.52 * (avg.xyz - pos);
			h = lerp(h, avg.w, 0.52);
		}
		v.Normal = n;
		v.Height = skin.Covered ? h : -1;
		// Bound the depth allowance by both the atlas sampling interval and the local wet height.
		float pitch = min(length(skin.AlongU), length(skin.AlongV)) / AtlasSize;
		v.Position += skin.Normal * min(0.010, min(0.20 * pitch, 0.8 * h)) * (1 - smoothstep(0.012, 0.042, h));
		v.Thickness = h + float(key >> 16) * BodyFluidsContact::FluidStride;
		v.Previous = v.Position + motion + (shift.w > 0.5 && prev.w > 0 ? prev.xyz - skin.Position : PreviousShift);
		v.Texel = uint(coord.x) | (uint(coord.y) << 16);
		Output[tile * Row * Row + (xy.y - 1) * Row + xy.x - 1] = v;
	}
}

[numthreads(19, 19, 1)]
void main(uint3 group : SV_GroupID, uint3 xy : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
	BodyFluids::Build(group.x, xy.xy, lane);
}
