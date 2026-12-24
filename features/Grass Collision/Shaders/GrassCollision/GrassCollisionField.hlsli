#ifndef __GRASS_COLLISION_FIELD_HLSLI__
#define __GRASS_COLLISION_FIELD_HLSLI__

#ifndef EPSILON_WIND_GEOMETRY
#	define EPSILON_WIND_GEOMETRY 1e-4f  // Minimum linear extent or magnitude for wind geometry
#endif
#ifndef EPSILON_WIND_HEIGHT
#	define EPSILON_WIND_HEIGHT 1e-3f  // Minimum tree/collider height treated as non-degenerate
#endif
#ifndef EPSILON_WIND_RESPONSE
#	define EPSILON_WIND_RESPONSE 1e-5f  // Minimum wind response magnitude for stable normalization
#endif

namespace GrassCollision
{
	Texture2D<float4> Deformation : register(t100);
	Texture2D<float4> PreviousDeformation : register(t101);
	SamplerState DeformationSampler : register(s15);

	// Field placement for the vertex stage; must match GrassCollision::VertexData.
	cbuffer GrassCollisionPerFrame : register(b11)
	{
		float2 PosOffset;   // cell origin in camera space
		uint2 ArrayOrigin;  // xy: array origin (clipmap wrapping)
		float2 PreviousPosOffset;
		uint2 PreviousArrayOrigin;
		float CompressionHeight;  // fraction of the blade that compresses
		float MaximumCompressibleGrassHeight;
	}

	const static uint TEXTURE_SIZE = 1024;
	const static float WORLD_SIZE = 8192.0;
	// Half of WORLD_SIZE: the field's coverage radius from its center, used to fade collision
	// influence out toward the edge of the sampled area.
	const static float FADE_DISTANCE = WORLD_SIZE * 0.5;

	float2 GetFieldUV(float2 worldPosition, float2 positionOffset, uint2 arrayOrigin, out bool isValid)
	{
		float2 logicalUV = (worldPosition - positionOffset) / WORLD_SIZE + 0.5;
		isValid = all(logicalUV >= 0.0) && all(logicalUV <= 1.0);
		return frac(logicalUV + float2(arrayOrigin) / TEXTURE_SIZE);
	}

	/** Samples this frame's field at a camera-relative position; w is the distance fade. */
	float4 SampleCurrentDeformation(float3 cameraRelativePosition)
	{
		bool isValid;
		float2 uv = GetFieldUV(cameraRelativePosition.xy, PosOffset, ArrayOrigin, isValid);
		float4 field = isValid ? Deformation.SampleLevel(DeformationSampler, uv, 0.0) : float4(0.0, 0.0, 0.0, 0.0);
		field.w = smoothstep(FADE_DISTANCE, 0.0, length(cameraRelativePosition));
		return field;
	}

	/** Samples last frame's field at a position relative to last frame's camera; w is the distance fade. */
	float4 SamplePreviousDeformation(float3 cameraRelativePosition)
	{
		bool isValid;
		float2 uv = GetFieldUV(cameraRelativePosition.xy, PreviousPosOffset, PreviousArrayOrigin, isValid);
		float4 field = isValid ? PreviousDeformation.SampleLevel(DeformationSampler, uv, 0.0) : float4(0.0, 0.0, 0.0, 0.0);
		field.w = smoothstep(FADE_DISTANCE, 0.0, length(cameraRelativePosition));
		return field;
	}
}

#endif
