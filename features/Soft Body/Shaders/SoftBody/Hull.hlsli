// Hull shader for a vertex output that holds a SoftBody::CurvePoint as SoftBodyCurve.
// Define SOFT_BODY_CLIP as the name of its clip-space position member before including.
#if defined(HULLSHADER) && defined(SOFT_BODY_CURVE)
SoftBody::PatchConstants PatchConstant(InputPatch<VS_OUTPUT, 3> patch)
{
	return SoftBody::GetPatchConstants(patch[0].SoftBodyCurve, patch[1].SoftBodyCurve, patch[2].SoftBodyCurve,
		patch[0].SOFT_BODY_CLIP, patch[1].SOFT_BODY_CLIP, patch[2].SOFT_BODY_CLIP);
}

// clang-format off
[domain("tri")]
[partitioning("integer")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(3)]
[patchconstantfunc("PatchConstant")]
VS_OUTPUT main(InputPatch<VS_OUTPUT, 3> patch, uint id : SV_OutputControlPointID)
{
	return patch[id];
}
// clang-format on
#endif
