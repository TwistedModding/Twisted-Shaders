#pragma once

// In-world weight-paint shading driven by an external plugin (SMPToggle).
// The externally selected skinned geometry gets ExtraFeatureDescriptor bit 14
// plus a bone-palette-slot bitmask in the permutation CB; the Lighting vertex
// shader sums the matching bone weights per vertex and the pixel shader tints
// the lit, depth-tested result (BodySlide-style weight painting, in game).
//
// External API (resolved by clients via GetProcAddress on CommunityShaders.dll):
//   void CSWeightPaint_SetTarget(const void* geometry, const uint32_t mask[4]);
//   void CSWeightPaint_Clear();
namespace WeightPaint
{
	void Install();
}
