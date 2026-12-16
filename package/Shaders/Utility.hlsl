#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/LodLandscape.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Skinned.hlsli"

#if defined(SOFT_BODY)
#	include "SoftBody/SoftBody.hlsli"
#endif
#if defined(RENDER_SHADOWMASK) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
#	define RENDER_SHADOWMASK_ANY
#endif
#if defined(PSHADER) && (defined(INTERIOR_WINDOW_PANE) || defined(INTERIOR_WINDOW_CASTER) || defined(RENDER_SHADOWMASK))
#	include "Common/WindowShadow.hlsli"
#endif

#if defined(VSHADER)
struct VS_INPUT
{
	float4 PositionMS: POSITION0;

#	if defined(TEXTURE)
	float2 TexCoord: TEXCOORD0;
#	endif

#	if defined(NORMALS)
	float4 Normal: NORMAL0;
	float4 Bitangent: BINORMAL0;
#	endif
#	if defined(VC)
	float4 Color: COLOR0;
#	endif
#	if defined(SKINNED)
	float4 BoneWeights: BLENDWEIGHT0;
	float4 BoneIndices: BLENDINDICES0;
#	endif
};
#endif

struct RasterOutput
{
	float4 PositionCS: SV_POSITION0;

#if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#	if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 TexCoord0: TEXCOORD0;
#	endif

#	if defined(RENDER_NORMAL)
	float4 Normal: TEXCOORD1;
#	endif

#	if defined(RENDER_SHADOWMAP_PB)
	float3 TexCoord1: TEXCOORD2;
#	elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 TexCoord1: TEXCOORD2;
#	elif defined(ADDITIONAL_ALPHA_MASK)
	float2 TexCoord1: TEXCOORD2;
#	endif

#	if defined(LOCALMAP_FOGOFWAR)
	float Alpha: TEXCOORD3;
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 PositionMS: TEXCOORD5;
#	endif

#	if defined(ALPHA_TEST) && defined(VC) && defined(RENDER_SHADOWMASK_ANY)
	float2 Alpha: TEXCOORD4;
#	elif (defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM)) || defined(RENDER_SHADOWMASK_ANY)
	float Alpha: TEXCOORD4;
#	endif

#	if defined(DEBUG_SHADOWSPLIT)
	float Depth: TEXCOORD2;
#	endif
#endif
#if defined(INTERIOR_WINDOW_PANE)
	float ClipDistance: SV_ClipDistance0;
#endif
#if (defined(RENDER_SHADOWMAP) || defined(INTERIOR_WINDOW_CASTER)) && !defined(RENDER_SHADOWMAP_PB) && !defined(INTERIOR_WINDOW_PANE)
	float2 CasterClipZW: TEXCOORD7;
#elif defined(INTERIOR_WINDOW_PANE)
	nointerpolation uint TransmitOnly: TEXCOORD7;
#endif
};

#if defined(SOFT_BODY_UTILITY_CURVE) && defined(SKINNED) && !defined(PSHADER)
struct VS_OUTPUT : RasterOutput
{
	SoftBody::CurvePoint SoftBodyCurve;
	float3 SoftBodyWorldPosition: TEXCOORD18;
};
#else
typedef RasterOutput VS_OUTPUT;
#endif

#ifdef VSHADER
cbuffer PerTechnique : register(b0)
{
	float4 HighDetailRange : packoffset(c0);  // loaded cells center in xy, size in zw
	float2 ParabolaParam : packoffset(c1);    // inverse radius in x, y is 1 for forward hemisphere or -1 for backward hemisphere
};

cbuffer PerMaterial : register(b1)
{
	float4 TexcoordOffset : packoffset(c0);
};

cbuffer PerGeometry : register(b2)
{
	float4 ShadowFadeParam : packoffset(c0);
	row_major float4x4 World : packoffset(c1);
	float4 EyePos : packoffset(c5);
	float4 WaterParams : packoffset(c6);
	float4 TreeParams : packoffset(c7);
};

float2 SmoothSaturate(float2 value)
{
	return value * value * (3 - 2 * value);
}

#	if defined(TREE_WIND) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_LANDSCAPE) && !defined(SKINNED)
#		define TREE_WIND_VS
#		include "TreeWind/TreeWind.hlsli"
#	endif

#	if defined(TREE_WIND_VS) || defined(SOFT_BODY_VS)
VS_OUTPUT main(VS_INPUT input, uint vertexID : SV_VertexID)
#	else
VS_OUTPUT main(VS_INPUT input)
#	endif
{
	VS_OUTPUT vsout;
#	if defined(SOFT_BODY_VS) && defined(SOFT_BODY_UTILITY_CURVE)
	vsout.SoftBodyCurve = (SoftBody::CurvePoint)0;
	vsout.SoftBodyWorldPosition = 0.0;
#	endif

#	if (defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) || SHADOWFILTER == 2
	vsout.PositionCS.xy = input.PositionMS.xy;
#		if defined(RENDER_SHADOWMASKDPB) || defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB)
	vsout.PositionCS.z = ShadowFadeParam.z;
#		else
	vsout.PositionCS.z = HighDetailRange.x;
#		endif
	vsout.PositionCS.w = 1;
#	elif defined(STENCIL_ABOVE_WATER)
	vsout.PositionCS.y = WaterParams.x * 2 + input.PositionMS.y;
	vsout.PositionCS.xzw = input.PositionMS.xzw;
#	else

	precise float4 positionMS = float4(input.PositionMS.xyz, 1.0);
	float4 positionCS = float4(0, 0, 0, 0);

	float3 normalMS = float3(1, 1, 1);
#		if defined(NORMALS)
	normalMS = input.Normal.xyz * 2 - 1;
#		endif

#		if defined(VC) && defined(NORMALS) && defined(TREE_ANIM)
	float2 treeTmp1 = SmoothSaturate(abs(2 * frac(float2(0.1, 0.25) * (TreeParams.w * TreeParams.y * TreeParams.x) + dot(input.PositionMS.xyz, 1.0.xxx) + 0.5) - 1));
	float normalMult = (treeTmp1.x + 0.1 * treeTmp1.y) * (input.Color.w * TreeParams.z);
	positionMS.xyz += normalMS.xyz * normalMult;
#		endif

#		if defined(TREE_WIND_VS)
	// Same offset as Lighting.hlsl, so depth and shadow passes match the swaying trees
	if (TreeWind::IsEnabled()) {
		float nearScale = TreeWind::GetNearScale(float3x4(World[0], World[1], World[2]), input.PositionMS.xyz);
		positionMS.xy += TreeWind::GetOffset(input.PositionMS.xyz, TreeWind::Wind.x, vertexID, nearScale);
	}
#		endif

#		if defined(LOD_LANDSCAPE)
	positionMS = LodLandscape::AdjustLodLandscapeVertexPositionMS(positionMS, World, HighDetailRange);
#		endif

#		if defined(SKINNED)
	precise int4 boneIndices = 765.01.xxxx * input.BoneIndices.xyzw;
	// Normalised as in Lighting.hlsl, so a shadow caster sits where the lit shape does
	precise float4 boneWeights = input.BoneWeights / dot(input.BoneWeights, 1.0);

	float3x4 worldMatrix = Skinned::GetBoneTransformMatrix(Bones, boneIndices, FrameBuffer::CameraPosAdjust.xyz, boneWeights);
	precise float4 positionWS = float4(mul(positionMS, transpose(worldMatrix)), 1);

#			if defined(SOFT_BODY_VS)
	// Same deformation as Lighting.hlsl, so depth and shadow passes match the lit shape
	SoftBody::Deformation softBody = SoftBody::Load(vertexID);
	positionWS.xyz += softBody.Offset;
#				if defined(SOFT_BODY_UTILITY_CURVE)
	vsout.SoftBodyCurve = SoftBody::GetCurvePoint(softBody, mul(softBody.Rotation, (float3x3)worldMatrix), FrameBuffer::CameraViewProj);
	vsout.SoftBodyWorldPosition = positionWS.xyz;
#				endif
#			endif

	positionCS = mul(FrameBuffer::CameraViewProj, positionWS);
#		else
	precise float4x4 modelViewProj = mul(FrameBuffer::CameraViewProj, World);
	positionCS = mul(modelViewProj, positionMS);
#		endif

#		if defined(RENDER_SHADOWMAP) && !defined(RENDER_SHADOWMAP_PB)
	vsout.CasterClipZW = positionCS.zw;
#		endif
#		if defined(RENDER_SHADOWMAP) && defined(RENDER_SHADOWMAP_CLAMPED)
	positionCS.z = max(0, positionCS.z);
#		endif

#		if defined(LOD_LANDSCAPE)
	vsout.PositionCS = LodLandscape::AdjustLodLandscapeVertexPositionCS(positionCS);
#		elif defined(RENDER_SHADOWMAP_PB)
	float3 positionCSPerspective = positionCS.xyz / positionCS.w;
	float3 shadowDirection = normalize(normalize(positionCSPerspective) + float3(0, 0, ParabolaParam.y));
	vsout.PositionCS.xy = shadowDirection.xy / shadowDirection.z;
	vsout.PositionCS.z = ParabolaParam.x * length(positionCSPerspective);
	vsout.PositionCS.w = positionCS.w;
#		else
	vsout.PositionCS = positionCS;
#		endif

#		if defined(RENDER_NORMAL)
	float3 normalVS = float3(1, 1, 1);
#			if defined(SKINNED)
#				if defined(SOFT_BODY_VS)
	float3x3 boneRSMatrix = mul(softBody.Rotation, (float3x3)worldMatrix);
#				else
	float3x3 boneRSMatrix = Skinned::GetBoneRSMatrix(Bones, boneIndices, boneWeights);
#				endif
	normalMS = normalize(mul(normalMS, transpose(boneRSMatrix)));
	normalVS = mul(FrameBuffer::CameraView, float4(normalMS, 0)).xyz;
#			else
	normalVS = mul(mul(FrameBuffer::CameraView, World), float4(normalMS, 0)).xyz;
#			endif
#			if defined(RENDER_NORMAL_CLAMP)
	normalVS = max(min(normalVS, 0.1), -0.1);
#			endif
	vsout.Normal.xyz = normalVS;

#			if defined(VC)
	vsout.Normal.w = input.Color.w;
#			else
	vsout.Normal.w = 1;
#			endif

#		endif

#		if (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	float4 texCoord = float4(0, 0, 1, 1);
	texCoord.xy = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

#			if defined(RENDER_NORMAL)
	texCoord.z = max(1, 0.0013333333 * positionCS.z + 0.8);

	float falloff = 1;
#				if defined(RENDER_NORMAL_FALLOFF)
#					if defined(SKINNED)
	falloff = dot(normalMS, normalize(EyePos.xyz - positionWS.xyz));
#					else
	falloff = dot(normalMS, normalize(EyePos.xyz - positionMS.xyz));
#					endif
#				endif
	texCoord.w = EyePos.w * falloff;
#			endif

	vsout.TexCoord0 = texCoord;
#		endif

#		if defined(RENDER_SHADOWMAP_PB)
	vsout.TexCoord1.x = ParabolaParam.x * length(positionCSPerspective);
	vsout.TexCoord1.y = positionCS.w;
	precise float parabolaParam = ParabolaParam.y * positionCS.z;
	vsout.TexCoord1.z = parabolaParam * 0.5 + 0.5;
#		elif defined(ALPHA_TEST) && (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP))
	float4 texCoord1 = float4(0, 0, 0, 0);
	texCoord1.xy = positionCS.zw;
	texCoord1.zw = input.TexCoord * TexcoordOffset.zw + TexcoordOffset.xy;

	vsout.TexCoord1 = texCoord1;
#		elif defined(ADDITIONAL_ALPHA_MASK)
	vsout.TexCoord1 = positionCS.zw;
#		elif defined(DEBUG_SHADOWSPLIT)
	vsout.Depth = positionCS.z;
#		endif

#		if defined(RENDER_SHADOWMASK_ANY)
	vsout.Alpha.x = 1 - pow(saturate(dot(positionCS.xyz, positionCS.xyz) / ShadowFadeParam.x), 8);

#			if defined(SKINNED)
	vsout.PositionMS.xyz = positionWS.xyz;
#			else
	vsout.PositionMS.xyz = positionMS.xyz;
#			endif
	vsout.PositionMS.w = positionCS.z;
#		endif

#		if (defined(ALPHA_TEST) && defined(VC)) || defined(LOCALMAP_FOGOFWAR)
#			if defined(RENDER_SHADOWMASK_ANY)
	vsout.Alpha.y = input.Color.w;
#			elif !defined(TREE_ANIM)
	vsout.Alpha.x = input.Color.w;
#			endif
#		endif

#	endif

#	if defined(OFFSET_DEPTH)
	vsout.PositionCS.z += 10.0;
#	endif

	return vsout;
}
#endif

// The depth pass and the flat-projection shadow map passes are drawn curved; the Soft Body feature binds
// these stages for nothing else
#if defined(SOFT_BODY_CURVE) && defined(SOFT_BODY_UTILITY_CURVE)
#	define SOFT_BODY_CLIP PositionCS
#	define SOFT_BODY_WORLD SoftBodyWorldPosition
#	include "SoftBody/Hull.hlsli"

#	if defined(DOMAINSHADER)
[domain("tri")] RasterOutput main(SoftBody::PatchConstants constants, float3 uvw : SV_DomainLocation, const OutputPatch<VS_OUTPUT, 3> patch) {
	RasterOutput vsout;
	SOFT_BODY_BLEND(PositionCS);
#		if defined(ALPHA_TEST) || defined(ADDITIONAL_ALPHA_MASK)
	SOFT_BODY_BLEND(TexCoord1);
#		endif
#		if defined(ALPHA_TEST) && defined(VC) && !defined(TREE_ANIM)
	SOFT_BODY_BLEND(Alpha);
#		endif

	vsout.PositionCS += SoftBody::GetBulge(patch[0].SoftBodyCurve, patch[1].SoftBodyCurve, patch[2].SoftBodyCurve,
		patch[0].SoftBodyWorldPosition, patch[1].SoftBodyWorldPosition, patch[2].SoftBodyWorldPosition, uvw).Clip;
#		if defined(RENDER_SHADOWMAP) && !defined(RENDER_SHADOWMAP_PB)
	vsout.CasterClipZW = vsout.PositionCS.zw;
#		endif
#		if defined(RENDER_SHADOWMAP) && defined(RENDER_SHADOWMAP_CLAMPED)
	vsout.PositionCS.z = max(0, vsout.PositionCS.z);
#		endif
#		if defined(ALPHA_TEST) || defined(ADDITIONAL_ALPHA_MASK)
	vsout.TexCoord1.xy = vsout.PositionCS.zw;
#		endif
	return vsout;
}
#	endif
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#ifdef PSHADER

#	if defined(RENDER_SHADOWMASK)
#		include "Common/DirectionalShadowData.hlsli"
#	endif

SamplerState SampBaseSampler : register(s0);
SamplerState SampNormalSampler : register(s1);
SamplerState SampDepthSampler : register(s2);
SamplerState SampShadowMapSampler : register(s3);
SamplerComparisonState SampShadowMapSamplerComp : register(s4);
SamplerState SampStencilSampler : register(s5);
SamplerComparisonState SampFocusShadowMapSamplerComp : register(s6);
SamplerState SampGrayscaleSampler : register(s7);

Texture2D<float4> TexBaseSampler : register(t0);
Texture2D<float4> TexNormalSampler : register(t1);
Texture2D<float4> TexDepthUtilitySampler : register(t2);
Texture2DArray<float4> TexShadowMapSampler : register(t3);
Texture2DArray<float4> TexShadowMapSamplerComp : register(t4);
Texture2D<uint4> TexStencilSampler : register(t5);
Texture2DArray<float4> TexFocusShadowMapSamplerComp : register(t6);
Texture2D<float4> TexGrayscaleSampler : register(t7);

cbuffer PerTechnique : register(b0)
{
	float4 VPOSOffset : packoffset(c0);
	float4 ShadowSampleParam : packoffset(c1);    // fPoissonRadiusScale / iShadowMapResolution in z and w
	float4 EndSplitDistances : packoffset(c2);    // cascade end depths in xy, the last cascade's end in z, cascade count in w
	float4 StartSplitDistances : packoffset(c3);  // cascade start depths in xyz, first focus shadow slice (4) in w
	float4 FocusShadowFadeParam : packoffset(c4);
}

cbuffer PerMaterial : register(b1)
{
	float RefractionPower : packoffset(c0);
	float4 BaseColor : packoffset(c1);
}

cbuffer PerGeometry : register(b2)
{
	float4 DebugColor : packoffset(c0);
	float4 PropertyColor : packoffset(c1);
	float4 AlphaTestRef : packoffset(c2);
	float4 ShadowLightParam : packoffset(c3);  // Falloff in x, ShadowDistance squared in z
	float4x3 FocusShadowMapProj[4] : packoffset(c4);
#	if defined(RENDER_SHADOWMASK)
	float4x3 ShadowMapProj[4] : packoffset(c16);  // 16, 19, 22, 25
#	elif defined(RENDER_SHADOWMASKSPOT) || defined(RENDER_SHADOWMASKPB) || defined(RENDER_SHADOWMASKDPB)
	float4x4 ShadowMapProj[3] : packoffset(c16);
#	endif
}

cbuffer AlphaTestRefCB : register(b11)
{
	float AlphaTestRefRS : packoffset(c0);
}

float SampleShadow3x3(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 baseUV, float layerIndex, float compareValue, float2 texelSize)
{
	float visibility = 0.0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const float2 uv = baseUV + float2(x, y) * texelSize;
			visibility += tex.SampleCmpLevelZero(samp, float3(uv, layerIndex), compareValue).x;
		}
	}
	return visibility / 9.0;
}

// A tent of halfWidth texels over the 2 * halfWidth texels around uv in each axis, the same on every
// frame, so the penumbra holds still under motion instead of waiting for temporal accumulation. Each
// 2x2 block of those texels is one bilinear comparison placed where its weights match the tent's
// (Castano, "Shadow Mapping Summary", The Witness). radius is the filter radius in UV; a tent one texel
// wider than it matches the softness of a disk of that radius. yRange keeps the dual paraboloid's taps
// on their own half.
static const int ShadowTentMaxHalfWidth = 5;

float SampleShadowTent(Texture2DArray<float4> tex, SamplerComparisonState samp, float2 uv, float layer, float compareValue, float radius, float2 yRange = float2(-1e30, 1e30))
{
	uint width, height, elements;
	tex.GetDimensions(width, height, elements);
	const float2 size = float2(width, height);
	const int halfWidth = clamp(int(radius * size.x + 1.5), 2, ShadowTentMaxHalfWidth);

	const float2 texel = uv * size - 0.5;
	const float2 base = floor(texel);
	const float2 f = texel - base;

	float visibility = 0;
	[loop] for (int y = 1 - halfWidth; y < halfWidth; y += 2)
	{
		const float2 wy = halfWidth - abs(float2(y, y + 1) - f.y);
		const float v = clamp((base.y + y + wy.y / (wy.x + wy.y) + 0.5) / size.y, yRange.x, yRange.y);
		[loop] for (int x = 1 - halfWidth; x < halfWidth; x += 2)
		{
			const float2 wx = halfWidth - abs(float2(x, x + 1) - f.x);
			const float u = (base.x + x + wx.y / (wx.x + wx.y) + 0.5) / size.x;
			visibility += (wx.x + wx.y) * (wy.x + wy.y) * tex.SampleCmpLevelZero(samp, float3(u, v, layer), compareValue).x;
		}
	}
	// Each axis's weights sum to halfWidth squared
	const float axisWeight = float(halfWidth * halfWidth);
	return visibility / (axisWeight * axisWeight);
}

#	if defined(RENDER_SHADOWMASK_ANY)
// Unit geometric normal from screen derivatives, zero where they are degenerate. Call it outside any branch.
float3 GetGeometricNormal(float3 position)
{
	const float3 normal = cross(ddx(position), ddy(position));
	const float lengthSquared = dot(normal, normal);
	return lengthSquared < 1e-12 ? 0 : normal * rsqrt(lengthSquared);
}

// How far to move a shadow lookup toward the light so that its own surface stays behind it. Across
// the footprint, a shadow texel and the filter around it, the surface's stored depth changes by the
// footprint times the surface's slope as the light sees it. Moving along the ray to the light keeps
// the lookup on the same shadow map texels, so the edges other casters draw stay where they are on
// every triangle. normal is the geometric normal, toLight unit length and in the same space, and
// footprint in the units of the position.
float3 GetShadowBiasOffset(float3 normal, float3 toLight, float footprint)
{
	const float NdotL = abs(dot(normal, toLight));
	const float slope = (sqrt(saturate(1.0 - NdotL * NdotL)) + 0.15) / max(NdotL, 0.15);
	return dot(normal, normal) > 0 ? toLight * (footprint * slope * SharedData::lightLimitFixSettings.ShadowNormalOffset) : 0;
}

float2 GetShadowMapSize()
{
	uint width, height, elements;
#		if SHADOWFILTER == 0
	TexShadowMapSampler.GetDimensions(width, height, elements);
#		else
	TexShadowMapSamplerComp.GetDimensions(width, height, elements);
#		endif
	return float2(width, height);
}

// The shadow map UV a lookup has to clear: a texel and a half, plus the filter radius where there is one
float GetShadowFootprintUV(float resolution)
{
	float footprint = 1.5 / max(resolution, 1.0);
#		if SHADOWFILTER >= 2
	footprint += ShadowSampleParam.z;
#		endif
	return footprint;
}
#	endif

#	if defined(RENDER_SHADOWMASK_ANY) && !defined(RENDER_SHADOWMASK)
// For a point light, which sits at the origin of its light space. A paraboloid map is a stereographic
// projection, moving 0.5 / (1 + cos) of UV per radian off its axis, so a texel spans
// distance * 2 * (1 + cos) / resolution. The dual paraboloid fits each half in half the height.
float3 ApplyPointShadowBias(float3 positionLS, float resolution)
{
	const float distance = length(positionLS);
	const float3 direction = positionLS / max(distance, 1e-4);
	const float footprint = distance * 2.0 * (1.0 + abs(direction.z)) * GetShadowFootprintUV(resolution);
	return positionLS + GetShadowBiasOffset(GetGeometricNormal(positionLS), -direction, footprint);
}
#	endif

#	if defined(RENDER_SHADOWMASK)
float SampleCascadeShadow(float3 positionMS, float3 normal, uint cascadeIndex, float depthBias)
{
	const float3x4 projection = transpose(ShadowMapProj[cascadeIndex]);

	// Orthographic, so UV per world unit is the length of the cascade's first row
	const float footprint = GetShadowFootprintUV(GetShadowMapSize().x) / max(length(projection[0].xyz), 1e-8);
	positionMS += GetShadowBiasOffset(normal, -normalize(projection[2].xyz), footprint);

	float3 positionLS = mul(projection, float4(positionMS, 1)).xyz;
	float shadowMapCompareValue = positionLS.z - depthBias;

#		if SHADOWFILTER == 0
	return TexShadowMapSampler.Sample(SampShadowMapSampler, float3(positionLS.xy, cascadeIndex)).x >= shadowMapCompareValue;
#		elif SHADOWFILTER == 1
	return TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(positionLS.xy, cascadeIndex), shadowMapCompareValue).x;
#		elif SHADOWFILTER == 2
	return SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, ShadowSampleParam.zw);
#		elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	return SampleShadowTent(TexShadowMapSamplerComp, SampShadowMapSamplerComp, positionLS.xy, cascadeIndex, shadowMapCompareValue, ShadowSampleParam.z);
#		else
	return 0;
#		endif
}

// The cascade's window entries at the unbiased position, as Lighting samples them.
float GetWindowVisibility(float3 positionMS, uint cascadeIndex)
{
	if (!SharedData::InInterior)
		return 1;
	return WindowShadow::Visibility(cascadeIndex, mul(transpose(ShadowMapProj[cascadeIndex]), float4(positionMS, 1)).xyz);
}
#	endif

#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
void ClipWindowCaster(PS_INPUT input)
{
	// Clamping and raster bias flatten sunward meshes onto the cascade's near plane.
	WindowShadow::ClipSunwardCaster(input.PositionCS.xy, input.CasterClipZW.x / input.CasterClipZW.y);
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
#	if defined(INTERIOR_WINDOW_CASTER) && !defined(RENDER_SHADOWMAP_PB)
	ClipWindowCaster(input);
#	endif

#	if defined(ADDITIONAL_ALPHA_MASK)
	uint2 alphaMask = input.PositionCS.xy;
	alphaMask.x = ((alphaMask.x << 2) & 12);
	alphaMask.x = (alphaMask.y & 3) | (alphaMask.x & ~3);
	const float maskValues[16] = {
		0.003922,
		0.533333,
		0.133333,
		0.666667,
		0.800000,
		0.266667,
		0.933333,
		0.400000,
		0.200000,
		0.733333,
		0.066667,
		0.600000,
		0.996078,
		0.466667,
		0.866667,
		0.333333,
	};

	if (AlphaTestRef.w - maskValues[alphaMask.x] < 0) {
		discard;
	}
#	endif

	float2 baseTexCoord = 0;
#	if !(defined(RENDER_DEPTH) && defined(RENDER_SHADOWMASK_ANY)) && SHADOWFILTER != 2
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST) && !defined(RENDER_SHADOWMAP_PB)
	baseTexCoord = input.TexCoord1.zw;
#		elif (defined(ALPHA_TEST) && ((!defined(RENDER_DEPTH) && !defined(RENDER_SHADOWMAP)) || defined(RENDER_SHADOWMAP_PB))) || defined(RENDER_NORMAL) || defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	baseTexCoord = input.TexCoord0.xy;
#		endif
#	endif
	float4 baseColor = TexBaseSampler.SampleBias(SampBaseSampler, baseTexCoord, SharedData::MipBias);

#	if defined(RENDER_SHADOWMAP_PB)
	if (input.TexCoord1.z < 0) {
		discard;
	}
#	endif

	float alpha = 1;
#	if defined(ALPHA_TEST) && !(defined(RENDER_SHADOWMASK_ANY) && defined(RENDER_DEPTH))
	alpha = baseColor.w;
#		if defined(DEPTH_WRITE_DECALS) && !defined(GRAYSCALE_MASK)
	alpha = saturate(1.05 * alpha);
#		endif
#		if defined(OPAQUE_EFFECT)
	alpha *= BaseColor.w * PropertyColor.w;
#		endif
#		if (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP) || ((defined(RENDER_NORMAL) || defined(RENDER_NORMAL_CLEAR)) && defined(DEBUG_COLOR))) && defined(VC) && !defined(TREE_ANIM) && !defined(LOD_OBJECT)
	alpha *= input.Alpha;
#		elif defined(RENDER_SHADOWMASK_ANY) && defined(VC)
	alpha *= input.Alpha.y;
#		endif
#		if defined(GRAYSCALE_TO_ALPHA)
	float grayScaleColor = TexGrayscaleSampler.SampleBias(SampGrayscaleSampler, float2(baseColor.w, alpha), SharedData::MipBias).w;
	if (grayScaleColor - AlphaTestRef.x < 0) {
		discard;
	}
#		endif
#		if defined(GRAYSCALE_MASK)
	if (baseColor.y - AlphaTestRef.x < 0) {
		discard;
	}
#		elif !defined(RENDER_SHADOWMAP)
	if (alpha - AlphaTestRef.x < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(RENDER_SHADOWMASK_ANY)
	float4 shadowColor = 1;

	uint stencilValue = 0;
	float shadowMapDepth = 0;
#		if defined(RENDER_DEPTH)
	float2 depthUv = input.PositionCS.xy * VPOSOffset.xy + VPOSOffset.zw;
	float depth = TexDepthUtilitySampler.Sample(SampDepthSampler, depthUv).x;

	shadowMapDepth = depth;

#			if defined(FOCUS_SHADOW)
	uint3 stencilDimensions;
	TexStencilSampler.GetDimensions(0, stencilDimensions.x, stencilDimensions.y, stencilDimensions.z);
	stencilValue = TexStencilSampler.Load(float3(stencilDimensions.xy * depthUv, 0)).x;
#			endif
	depthUv = depthUv * FrameBuffer::DynamicResolutionParams2.xy;
	float4 positionCS = float4(2 * float2(depthUv.x, -depthUv.y + 1) - 1, depth, 1);
	float4 positionMS = mul(FrameBuffer::CameraViewProjInverse, positionCS);
	positionMS.xyz = positionMS.xyz / positionMS.w;

	float fadeFactor = 1 - pow(saturate(dot(positionMS.xyz, positionMS.xyz) / ShadowLightParam.z), 8);
#		else
	float4 positionMS = input.PositionMS.xyzw;

	shadowMapDepth = positionMS.w;

	float fadeFactor = input.Alpha.x;
#		endif

#		if defined(RENDER_SHADOWMASK)
	// Ahead of the cascade branches, where the derivatives are defined for the whole quad
	const float3 geometricNormal = GetGeometricNormal(positionMS.xyz);

	if (SharedData::InInterior)
		shadowColor = float4(0, 0, 0, 0);

	// The engine constants hold three split planes, and with four cascades z is the last
	// cascade's end instead of cascade 2's. The uploaded data has every plane; the engine
	// constants stand in until it describes this frame's cascade count.
	const uint cascadeCount = clamp(uint(EndSplitDistances.w), 1u, 4u);
	DirectionalShadowLightData shadowData = DirectionalShadowLights[0];
	float4 endSplits = EndSplitDistances.xyzz;
	float4 startSplits = float4(0, StartSplitDistances.yzz);
	float4 cascadeFade = 1;
	if (shadowData.CascadeCount == cascadeCount) {
		endSplits = shadowData.EndSplitDepths;
		startSplits = shadowData.StartSplitDepths;
		cascadeFade = shadowData.CascadeFade;
	}

	if (DirectionalShadows::GetLane(endSplits, cascadeCount - 1) >= shadowMapDepth) {
		uint cascadeIndex;
		uint nextCascade;
		float cascadeBlend;
		DirectionalShadows::SelectCascades(startSplits, endSplits, cascadeCount, shadowMapDepth, cascadeIndex, nextCascade, cascadeBlend);

		float shadowMapThreshold = cascadeIndex == 0 ? AlphaTestRef.y : AlphaTestRef.z;
		float shadowVisibility = SampleCascadeShadow(positionMS.xyz, geometricNormal, cascadeIndex, shadowMapThreshold) * GetWindowVisibility(positionMS.xyz, cascadeIndex);
		float fadeIn = DirectionalShadows::GetLane(cascadeFade, cascadeIndex);

		// Vanilla blends only cascade 0 into 1; every boundary is blended the same way here.
		if (cascadeBlend > 0) {
			shadowMapThreshold = AlphaTestRef.z;
			cascadeBlend = smoothstep(0, 1, cascadeBlend);
			float nextVisibility = SampleCascadeShadow(positionMS.xyz, geometricNormal, nextCascade, shadowMapThreshold) * GetWindowVisibility(positionMS.xyz, nextCascade);
			shadowVisibility = lerp(shadowVisibility, nextVisibility, cascadeBlend);
			fadeIn = lerp(fadeIn, DirectionalShadows::GetLane(cascadeFade, nextCascade), cascadeBlend);
		}

		if (stencilValue != 0) {
			uint focusShadowIndex = stencilValue - 1;
			float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
			float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
			float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * shadowMapThreshold;
#			if SHADOWFILTER == 4 || SHADOWFILTER == 8
			float focusShadowVisibility = SampleShadowTent(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.z);
#			elif SHADOWFILTER == 2
			float focusShadowVisibility = SampleShadow3x3(TexFocusShadowMapSamplerComp, SampFocusShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			else
			float focusShadowVisibility = TexFocusShadowMapSamplerComp.SampleCmpLevelZero(SampFocusShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			endif
			float focusShadowFade = FocusShadowFadeParam[focusShadowIndex];
			shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, focusShadowFade));
		}

		shadowColor.xyzw = lerp(1.0 * !SharedData::InInterior, shadowVisibility, fadeFactor * fadeIn);
	}
#		elif defined(RENDER_SHADOWMASKSPOT)
	// Offset in model space and project the result: a spot light's projection has perspective.
	// w is the depth along the light's axis; NDC per world unit is the first row's length over w,
	// and UV is half that. The light sits where the x, y and w rows all vanish.
	const float4x4 shadowMapProj = transpose(ShadowMapProj[0]);
	const float lightDepth = abs(dot(shadowMapProj[3], float4(positionMS.xyz, 1)));
	const float footprint = GetShadowFootprintUV(GetShadowMapSize().x) * 2.0 * lightDepth / max(length(shadowMapProj[0].xyz), 1e-8);
	const float3 rowX = shadowMapProj[0].xyz, rowY = shadowMapProj[1].xyz, rowW = shadowMapProj[3].xyz;
	const float3 yw = cross(rowY, rowW), wx = cross(rowW, rowX), xy = cross(rowX, rowY);
	const float3 lightPositionMS = -(shadowMapProj[0].w * yw + shadowMapProj[1].w * wx + shadowMapProj[3].w * xy) / dot(rowX, yw);
	const float3 toLight = normalize(lightPositionMS - positionMS.xyz);
	const float3 lookupPositionMS = positionMS.xyz + GetShadowBiasOffset(GetGeometricNormal(positionMS.xyz), toLight, footprint);
	float4 positionLS = mul(shadowMapProj, float4(lookupPositionMS, 1));
	positionLS.xyz /= positionLS.w;
	float2 shadowMapUv = positionLS.xy * 0.5 + 0.5;
	float shadowBaseVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= positionLS.z - AlphaTestRef.y) {
		shadowBaseVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowBaseVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), positionLS.z - AlphaTestRef.y).x;
#			elif SHADOWFILTER == 2
	shadowBaseVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowBaseVisibility = SampleShadowTent(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, positionLS.z - AlphaTestRef.y, ShadowSampleParam.z);
#			endif
	float shadowVisibilityFactor = pow(2 * length(0.5 * positionLS.xy), ShadowLightParam.x);
	float shadowVisibility = shadowBaseVisibility - shadowVisibilityFactor * shadowBaseVisibility;

	if (stencilValue != 0) {
		uint focusShadowIndex = stencilValue - 1;
		float3 focusShadowMapPosition = mul(transpose(FocusShadowMapProj[focusShadowIndex]), float4(positionMS.xyz, 1));
		float3 focusShadowMapUv = float3(focusShadowMapPosition.xy, StartSplitDistances.w + focusShadowIndex);
		float focusShadowMapCompareValue = focusShadowMapPosition.z - 3 * AlphaTestRef.y;
		float focusShadowVisibility = 0;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, focusShadowMapUv).x;
		if (shadowMapValue >= focusShadowMapCompareValue) {
			focusShadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		focusShadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, focusShadowMapUv, focusShadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		focusShadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		focusShadowVisibility = SampleShadowTent(TexShadowMapSamplerComp, SampShadowMapSamplerComp, focusShadowMapUv.xy, focusShadowMapUv.z, focusShadowMapCompareValue, ShadowSampleParam.z);
#			endif
		shadowVisibility = min(shadowVisibility, lerp(1, focusShadowVisibility, FocusShadowFadeParam[focusShadowIndex]));
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKPB)
	float4 unadjustedPositionLS = mul(transpose(ShadowMapProj[0]), float4(positionMS.xyz, 1));

	float shadowVisibility = 0;

	// Ahead of the hemisphere test, where the derivatives are defined for the whole quad
	const float lightW = abs(unadjustedPositionLS.w) < 1e-6 ? 1e-6 : unadjustedPositionLS.w;
	const float2 shadowMapSize = GetShadowMapSize();
	const float3 positionLS = ApplyPointShadowBias(unadjustedPositionLS.xyz / lightW, min(shadowMapSize.x, shadowMapSize.y));

	if (unadjustedPositionLS.z * 0.5 + 0.5 >= 0) {
		float3 lightDirection = normalize(normalize(positionLS) + float3(0, 0, 1));
		float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
		float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;
#			if SHADOWFILTER == 0
		float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
		if (shadowMapValue >= shadowMapCompareValue) {
			shadowVisibility = 1;
		}
#			elif SHADOWFILTER == 1
		shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
		shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
		shadowVisibility = SampleShadowTent(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.z, float2(-1e30, 0.5));
#			endif
	} else {
		shadowVisibility = 1;
	}

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		elif defined(RENDER_SHADOWMASKDPB)
	const float2 shadowMapSize = GetShadowMapSize();
	float3 positionLS = ApplyPointShadowBias(mul(transpose(ShadowMapProj[0]), float4(positionMS.xyz, 1)).xyz, min(shadowMapSize.x, shadowMapSize.y * 0.5));

	bool lowerHalf = positionLS.z * 0.5 + 0.5 < 0;
	float3 normalizedPositionLS = normalize(positionLS);

	float shadowMapCompareValue = saturate(length(positionLS) / ShadowLightParam.x) - AlphaTestRef.y;

	float3 positionOffset = lowerHalf ? float3(0, 0, -1) : float3(0, 0, 1);
	float3 lightDirection = normalize(normalizedPositionLS + positionOffset);
	float2 shadowMapUv = lightDirection.xy / lightDirection.z * 0.5 + 0.5;
	shadowMapUv.y = lowerHalf ? 1.0 - 0.5 * shadowMapUv.y : 0.5 * shadowMapUv.y;

	float shadowVisibility = 0;
#			if SHADOWFILTER == 0
	float shadowMapValue = TexShadowMapSampler.Sample(SampShadowMapSampler, float3(shadowMapUv, EndSplitDistances.x)).x;
	if (shadowMapValue >= shadowMapCompareValue) {
		shadowVisibility = 1;
	}
#			elif SHADOWFILTER == 1
	shadowVisibility = TexShadowMapSamplerComp.SampleCmpLevelZero(SampShadowMapSamplerComp, float3(shadowMapUv, EndSplitDistances.x), shadowMapCompareValue).x;
#			elif SHADOWFILTER == 2
	shadowVisibility = SampleShadow3x3(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.zw);
#			elif SHADOWFILTER == 4 || SHADOWFILTER == 8
	shadowVisibility = SampleShadowTent(TexShadowMapSamplerComp, SampShadowMapSamplerComp, shadowMapUv, EndSplitDistances.x, shadowMapCompareValue, ShadowSampleParam.z, lowerHalf ? float2(0.5, 1e30) : float2(-1e30, 0.5));
#			endif

	shadowColor.xyzw = fadeFactor * shadowVisibility;
#		endif
#	endif

#	if defined(TEXTURE)
	float testAlpha = 1;
#		if defined(RENDER_SHADOWMASK_ANY)
	testAlpha = shadowColor.w;
#		elif defined(DEBUG_SHADOWSPLIT) || defined(RENDER_BASE_TEXTURE)
	testAlpha = baseColor.w;
#		elif defined(LOCALMAP_FOGOFWAR)
	testAlpha = input.Alpha;
#		elif (defined(RENDER_DEPTH) || defined(RENDER_SHADOWMAP)) && defined(ALPHA_TEST)
	testAlpha = alpha;
#		elif defined(STENCIL_ABOVE_WATER)
	testAlpha = 0.5;
#		elif defined(RENDER_NORMAL_CLEAR) && !defined(DEBUG_COLOR)
	testAlpha = 0;
#		endif
#		if !defined(INTERIOR_WINDOW_PANE)
	if (-AlphaTestRefRS + testAlpha < 0) {
		discard;
	}
#		endif
#	endif

#	if defined(INTERIOR_WINDOW_PANE)
	psout.Color = WindowShadow::EncodePane(input.TexCoord1.x / input.TexCoord1.y, testAlpha, AlphaTestRefRS, input.TransmitOnly != 0).xxxx;
#	elif defined(RENDER_SHADOWMASK_ANY)
	psout.Color.xyzw = shadowColor;
#	elif defined(DEBUG_SHADOWSPLIT)

	float3 splitFactor = 0;

	if (input.Depth < EndSplitDistances.x) {
		splitFactor.y += 1;
	}
	if (input.Depth < EndSplitDistances.w && input.Depth > EndSplitDistances.z) {
		splitFactor.y += 1;
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.y && input.Depth > EndSplitDistances.x) {
		splitFactor.z += 1;
	}
	if (input.Depth < EndSplitDistances.z && input.Depth > EndSplitDistances.y) {
		splitFactor.x += 1;
		splitFactor.y += 1;
	}

#		if defined(DEBUG_COLOR)
	psout.Color.xyz = (-splitFactor.xyz + DebugColor.xyz) * 0.9 + splitFactor.xyz;
#		else
	psout.Color.xyz = (-splitFactor.xyz + baseColor.xyz) * 0.9 + splitFactor.xyz;
#		endif

	psout.Color.w = baseColor.w;
#	elif defined(DEBUG_COLOR)
	psout.Color = float4(DebugColor.xyz, 1);
#	elif defined(RENDER_BASE_TEXTURE)
	psout.Color.xyzw = baseColor;
#		if defined(TRUE_PBR)
	psout.Color.xyz = TransferFunctions::LinearToGamma22(baseColor.xyz);
#		endif
#	elif defined(LOCALMAP_FOGOFWAR)
	psout.Color = float4(0, 0, 0, input.Alpha);
#	elif defined(GRAYSCALE_MASK)
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, baseColor.yz, alpha);
#	elif (defined(RENDER_SHADOWMAP) && defined(ALPHA_TEST)) || defined(RENDER_SHADOWMAP_PB)
	psout.Color = float4(input.TexCoord1.xxx / input.TexCoord1.yyy, alpha);
#	elif defined(RENDER_DEPTH) && (defined(ALPHA_TEST) || defined(ADDITIONAL_ALPHA_MASK))
	psout.Color = float4(input.TexCoord1.x / input.TexCoord1.y, 1, 1, alpha);
#	elif defined(STENCIL_ABOVE_WATER)
	psout.Color = float4(1, 0, 0, 0.5);
#	elif defined(RENDER_NORMAL_CLEAR)
	psout.Color = float4(0.5, 0.5, 0, 0);
#	elif defined(RENDER_NORMAL)
	float2 normal = 2 * (-0.5 + TexNormalSampler.Sample(SampNormalSampler, input.TexCoord0.xy).xy);
#		if defined(RENDER_NORMAL_CLAMP)
	normal = clamp(normal, -0.1, 0.1);
#		endif
	psout.Color.xy = ((normal * 0.9 + input.Normal.xy) / input.TexCoord0.z) * 0.5 + 0.5;
	psout.Color.z = input.Normal.w * (RefractionPower * input.TexCoord0.w);
	psout.Color.w = 1;
#	else
	psout.Color = float4(1, 1, 1, 1);
#	endif

	return psout;
}

#endif
