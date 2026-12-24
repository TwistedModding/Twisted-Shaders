#ifndef __BODY_FLUIDS_STRAND_DATA__
#define __BODY_FLUIDS_STRAND_DATA__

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
		float3 Normal;  // surface normal, or the horizontal rim normal of a suspended bridge
		float2 SkinRun; // the downhill direction and extension of a running bead, in skin UVs
	};

	static const uint PointOnSkin = 1;
	static const uint PointFirst = 2;  // the strand starts here
	static const uint PointLast = 4;   // and ends here
	static const uint PointTail = 8;   // tapered extension of a running or released point
	static const uint PointOnSurface = 16;  // lies on something that is not skin, at Position, facing Normal
	static const uint PointHanging = 32;
	static const uint PointOnTorso = 64;
	// Set on a segment that runs from a point to itself: a drop
	static const uint SegmentDrop = 0x80000000;

	cbuffer StrandData : register(b3)
	{
		float3 PreviousShift;  // added to a position, gives it relative to last frame's camera
		uint SegmentOffset;
		float HalfHeight;  // of what is drawn to, pixels
		float PatchOffset;
		float SurfaceResolution;
		float pad;
		float4 AtlasShift[16];  // XYZ rebases the atlas position to the current camera, W says it was drawn this frame
	};

	static const uint TileSide = 16;
	static const uint Row = TileSide + 1;
	struct SurfaceVertex
	{
		float3 Position;
		float Thickness;
		float3 Normal;
		float Height;
		float3 Previous;
		uint Texel;
	};
}

#endif
