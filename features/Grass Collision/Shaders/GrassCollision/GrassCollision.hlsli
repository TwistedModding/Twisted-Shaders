#include "GrassCollision/GrassCollisionField.hlsli"

namespace GrassCollision
{
	/** Rotates a vector about a unit axis (Rodrigues). */
	float3 RotateVector(float3 inputVector, float3 axis, float angle)
	{
		float angleSin, angleCos;
		sincos(angle, angleSin, angleCos);
		return inputVector * angleCos + cross(axis, inputVector) * angleSin +
		       axis * dot(axis, inputVector) * (1.0 - angleCos);
	}

	float3 CalculateDisplacement(
		float3 modelPosition, float3 instanceRoot, float4 fieldSample, float bendWeight,
		float compressionWeight, float4x4 worldMatrix, out float3 bendAxis, out float bendAngle)
	{
		float nearFactor = fieldSample.w;
		float2 worldBend = fieldSample.xy;
		float worldBendMagnitude = length(worldBend);
		float3 relativePosition = modelPosition - instanceRoot;
		float3 deformedPosition = relativePosition;
		bendAxis = float3(0.0, 1.0, 0.0);
		bendAngle = 0.0;
		if (worldBendMagnitude > EPSILON_WIND_RESPONSE && bendWeight > EPSILON_WIND_RESPONSE && nearFactor > EPSILON_WIND_RESPONSE) {
			float3 worldBendDirection = float3(worldBend / worldBendMagnitude, 0.0);
			float3 modelBendDirection = mul(transpose((float3x3)worldMatrix), worldBendDirection);
			modelBendDirection.z = 0.0;
			float modelDirectionLength = length(modelBendDirection);
			if (modelDirectionLength > EPSILON_WIND_RESPONSE) {
				modelBendDirection /= modelDirectionLength;
				bendAxis = cross(float3(0.0, 0.0, 1.0), modelBendDirection);
				bendAngle = worldBendMagnitude * bendWeight * nearFactor;
				deformedPosition = RotateVector(relativePosition, bendAxis, bendAngle);
			}
		}
		float compression = saturate(fieldSample.z) * compressionWeight * nearFactor;
		deformedPosition.z *= 1.0 - compression;
		return deformedPosition - relativePosition;
	}

	/**
	 * Bends the blade about its root, weighted by height squared, and compresses it vertically.
	 * Positions and the root share the space worldMatrix maps to camera-relative world space.
	 */
	void ApplySampledDeformation(
		VS_INPUT input, float3 currentPosition, float3 previousPosition, float3 instanceRoot,
		float4 currentField, float4 previousField, float4x4 worldMatrix, float4x4 previousWorldMatrix,
		out float3 displacement, out float3 previousDisplacement,
		out float3 bendAxis, out float bendAngle)
	{
		float normalizedHeight = saturate(input.Color.w);
		float bendWeight = normalizedHeight * normalizedHeight;
		float compressionReach = max(CompressionHeight, 0.1);
		float compressionWeight = smoothstep(0.0, compressionReach, normalizedHeight);
		// Undo the vertex-height weight to estimate the scaled height of the whole grass blade.
		float instanceUpScale = length(float3(input.InstanceData2.z, input.InstanceData3.z, input.InstanceData3.w));
		float vertexHeight = abs(input.Position.z * (input.InstanceData4.y * ScaleMask.z + 1.0)) * instanceUpScale;
		float bladeHeight = vertexHeight / max(normalizedHeight, EPSILON_WIND_HEIGHT);
		float maximumCompressibleHeight = max(MaximumCompressibleGrassHeight, 1.0);
		float heightFade = min(maximumCompressibleHeight * 0.25, 16.0);
		compressionWeight *= 1.0 - smoothstep(
									   maximumCompressibleHeight - heightFade, maximumCompressibleHeight, bladeHeight);

		displacement = CalculateDisplacement(
			currentPosition, instanceRoot, currentField, bendWeight, compressionWeight,
			worldMatrix, bendAxis, bendAngle);
		float3 previousBendAxis;
		float previousBendAngle;
		previousDisplacement = CalculateDisplacement(
			previousPosition, instanceRoot, previousField, bendWeight, compressionWeight,
			previousWorldMatrix, previousBendAxis, previousBendAngle);
	}

	/** Engine draws: the instance root is in model space and World/PreviousWorld map it to camera-relative space. */
	void ApplyDeformation(
		VS_INPUT input, float3 currentPosition, float3 previousPosition,
		out float3 displacement, out float3 previousDisplacement,
		out float3 bendAxis, out float bendAngle)
	{
		float4 currentField = SampleCurrentDeformation(mul(World, float4(input.InstanceData1.xyz, 1.0)).xyz);
		float4 previousField = SamplePreviousDeformation(mul(PreviousWorld, float4(input.InstanceData1.xyz, 1.0)).xyz);
		ApplySampledDeformation(input, currentPosition, previousPosition, input.InstanceData1.xyz,
			currentField, previousField, World, PreviousWorld,
			displacement, previousDisplacement, bendAxis, bendAngle);
	}
}
