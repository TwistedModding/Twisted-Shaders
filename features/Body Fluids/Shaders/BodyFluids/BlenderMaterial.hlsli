#ifndef __BODY_FLUIDS_BLENDER_MATERIAL_HLSLI__
#define __BODY_FLUIDS_BLENDER_MATERIAL_HLSLI__

namespace BodyFluids
{
	namespace BlenderMaterial
	{
		static const float3 Pigment = float3(0.92091, 0.83222, 0.76274);
		static const float3 SpecularTint = float3(1.0, 0.93025, 0.95137);
		static const float SpecularRoughness = 0.01667;
		static const float NoiseScale = 2.8;
		static const float BumpDepth = 0.13958 * 0.32;

		uint RotateLeft(uint value, uint bits)
		{
			return (value << bits) | (value >> (32u - bits));
		}

		// Bob Jenkins' public-domain lookup3 hash, as used for Blender's three-dimensional Perlin lattice.
		uint LatticeHash(int3 cell)
		{
			uint3 h = asuint(cell) + (0xdeadbeefu + 12u + 13u);
			h.z = (h.z ^ h.y) - RotateLeft(h.y, 14);
			h.x = (h.x ^ h.z) - RotateLeft(h.z, 11);
			h.y = (h.y ^ h.x) - RotateLeft(h.x, 25);
			h.z = (h.z ^ h.y) - RotateLeft(h.y, 16);
			h.x = (h.x ^ h.z) - RotateLeft(h.z, 4);
			h.y = (h.y ^ h.x) - RotateLeft(h.x, 14);
			return (h.z ^ h.y) - RotateLeft(h.y, 24);
		}

		float4 PerlinCorner(int3 cell, float3 offset)
		{
			uint h = LatticeHash(cell) & 15u;
			float3 first = h < 8u ? float3(1.0, 0.0, 0.0) : float3(0.0, 1.0, 0.0);
			float3 second = h < 4u ? float3(0.0, 1.0, 0.0) :
			                         ((h & 13u) == 12u ? float3(1.0, 0.0, 0.0) : float3(0.0, 0.0, 1.0));
			float3 gradient = ((h & 1u) ? -first : first) + ((h & 2u) ? -second : second);
			return float4(dot(gradient, offset), gradient);
		}

		float4 MixNoise(float4 a, float4 b, float weight, float3 slope)
		{
			float4 sampleValue = lerp(a, b, weight);
			sampleValue.yzw += (b.x - a.x) * slope;
			return sampleValue;
		}

		// Value and analytic gradient of the signed Perlin basis.
		float4 Perlin(float3 position)
		{
			int3 cell = (int3)floor(position);
			float3 f = frac(position);
			float3 w = f * f * f * (f * (6.0 * f - 15.0) + 10.0);
			float3 dw = 30.0 * f * f * (1.0 - f) * (1.0 - f);
			float4 pairs[4];
			[unroll] for (uint i = 0; i < 4; ++i) {
				int3 corner = int3(0, i & 1u, i >> 1u);
				float3 offset = f - corner;
				float4 left = PerlinCorner(cell + corner, offset);
				float4 right = PerlinCorner(cell + corner + int3(1, 0, 0), offset - float3(1.0, 0.0, 0.0));
				pairs[i] = MixNoise(left, right, w.x, float3(dw.x, 0.0, 0.0));
			}
			float4 low = MixNoise(pairs[0], pairs[1], w.y, float3(0.0, dw.y, 0.0));
			float4 high = MixNoise(pairs[2], pairs[3], w.y, float3(0.0, dw.y, 0.0));
			return 0.982 * MixNoise(low, high, w.z, float3(0.0, 0.0, dw.z));
		}

		float4 Multifractal(float3 position)
		{
			// Detail 0.02 and roughness 0.00002 contribute at most 8e-7 after the base octave.
			float4 noise = Perlin(position * NoiseScale);
			return float4(1.0 + noise.x, noise.yzw * NoiseScale);
		}

		float Ramp(float value, float3 stops, float middle)
		{
			return middle * saturate((value - stops.x) / (stops.y - stops.x)) +
			       (1.0 - middle) * saturate((value - stops.y) / (stops.z - stops.y));
		}

		float FilteredRampSlope(float value, float3 stops, float middle, float halfFootprint)
		{
			float2 begin = max(value - halfFootprint, stops.xy);
			float2 end = min(value + halfFootprint, stops.yz);
			float2 overlap = max(end - begin, 0.0) / (2.0 * halfFootprint);
			return dot(overlap, float2(middle, 1.0 - middle) / (stops.yz - stops.xy));
		}

		struct Sample
		{
			float Scatter;
			float Reflect;
			float2 Bump;
		};

		Sample Evaluate(float3 position, float3 dx, float3 dy, float radius)
		{
			const float3 cloudStops = float3(0.0, 0.64091, 0.95);
			const float cloudMid = 0.36478;
			float footprint = NoiseScale * max(length(dx), length(dy));
			float detail = 1.0 - smoothstep(0.22, 0.65, footprint);
			float cloud = 0.78;
			float2 bump = 0.0;
			[branch] if (detail > 0.0)
			{
				float4 noise = Multifractal(position);
				cloud = lerp(cloud, Ramp(noise.x, cloudStops, cloudMid), detail);
				float2 gradient = float2(dot(noise.yzw, dx), dot(noise.yzw, dy));
				// Average the ramp derivative over the pixel before converting height to a normal.
				float halfFootprint = max(0.5 * (abs(gradient.x) + abs(gradient.y)), 1e-5);
				float slope = FilteredRampSlope(noise.x, cloudStops, cloudMid, halfFootprint);
				bump = -BumpDepth * slope * detail * gradient;
			}

			// Spherical Gradient feeds separate transparency ramps for the cloudy and reflective branches.
			float sphere = saturate(1.0 - radius);
			float scatterFade = Ramp(sphere, float3(0.09545, 0.30455, 0.67727), 0.5);
			float reflectionFade = Ramp(sphere, float3(0.12273, 0.78864, 1.0), 0.3505);
			Sample material;
			material.Scatter = cloud * (1.0 - scatterFade);
			material.Reflect = (1.0 - cloud) * (1.0 - reflectionFade);
			// The bump node takes the inverse of the cloud ramp.
			material.Bump = bump;
			return material;
		}
	}
}

#endif  // __BODY_FLUIDS_BLENDER_MATERIAL_HLSLI__
