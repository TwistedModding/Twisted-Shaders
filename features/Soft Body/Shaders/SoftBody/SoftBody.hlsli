#ifndef __SOFT_BODY_HLSLI__
#define __SOFT_BODY_HLSLI__

// Per-vertex deformation from a soft body plugin (include/softbody_interface.h). The Soft Body feature
// binds the records of a published shape for its Lighting, Utility and Effect draws; the slot is empty
// for every other draw, which then reads as undeformed. Only skinned shapes are published.
#if defined(SKINNED)
#	define SOFT_BODY_VS
namespace SoftBody
{
	// Mirrors SoftbodyVertex
	struct Vertex
	{
		float3 Offset;
		float3 PreviousOffset;
		int2 Rotation;  // unit quaternion x, y, z, w as four int16
	};

	StructuredBuffer<Vertex> Vertices : register(t121);

	struct Deformation
	{
		float3 Offset;
		float3 PreviousOffset;
		float3x3 Rotation;
	};

	Deformation Load(uint vertexID)
	{
		Deformation result;
		result.Offset = 0.0;
		result.PreviousOffset = 0.0;
		result.Rotation = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);

		uint count, stride;
		Vertices.GetDimensions(count, stride);
		if (vertexID < count) {
			Vertex vertex = Vertices[vertexID];
			result.Offset = vertex.Offset;
			result.PreviousOffset = vertex.PreviousOffset;

			float4 q = float4((vertex.Rotation.x << 16) >> 16, vertex.Rotation.x >> 16, (vertex.Rotation.y << 16) >> 16, vertex.Rotation.y >> 16);
			float lengthSq = dot(q, q);
			if (lengthSq > 0.0) {
				q *= rsqrt(lengthSq);
				float3 q2 = q.xyz + q.xyz;
				float3 w = q.w * q2;
				float3 x = q.x * q2;
				float2 y = q.y * q2.yz;
				float z = q.z * q2.z;
				result.Rotation = float3x3(
					1.0 - (y.x + z), x.y - w.z, x.z + w.y,
					x.y + w.z, 1.0 - (x.x + z), y.y - w.x,
					x.z - w.y, y.y + w.x, 1.0 - (x.x + y.x));
			}
		}
		return result;
	}
}
#endif  // SKINNED

#endif  // __SOFT_BODY_HLSLI__
