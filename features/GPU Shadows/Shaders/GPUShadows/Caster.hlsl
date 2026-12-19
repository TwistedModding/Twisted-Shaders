// Draws pooled shadow casters. Positions follow Utility.hlsl operation for operation, so a caster's depth is the same
// whichever of the two draws it.

#include "Common/FrameBuffer.hlsli"
#include "GPUShadows/Common.hlsli"
#if defined(WINDOW_CASCADE)
#	define CASCADE
#endif
#if defined(PSHADER)
#	include "Common/SharedData.hlsli"
#	if defined(WINDOW_CASCADE)
#		include "Common/WindowShadow.hlsli"
#	endif
#endif

struct VS_OUTPUT
{
	float4 PositionCS: SV_POSITION0;
#if defined(ALPHA_TEST)
	float3 TexCoordAlpha: TEXCOORD0;
	nointerpolation float AlphaReference: TEXCOORD1;
#endif
#if defined(PARABOLOID)
	float Side: TEXCOORD2;  // negative on the other half
#endif
#if defined(WINDOW_CASCADE)
	float2 CasterClipZW: TEXCOORD3;
#endif
};

#if defined(VSHADER)
StructuredBuffer<GPUShadows::Instance> Instances : register(t110);
ByteAddressBuffer Vertices : register(t111);
StructuredBuffer<float4> Bones : register(t112);
StructuredBuffer<float4> TreeSway : register(t113);
StructuredBuffer<float4> Paraboloid : register(t114);  // inverse light radius in x, half in y

float4 UnpackUnorm4(uint packed)
{
	return float4(packed & 0xFF, (packed >> 8) & 0xFF, (packed >> 16) & 0xFF, packed >> 24) / 255.0;
}

float2 SmoothSaturate(float2 value)
{
	return value * value * (3 - 2 * value);
}

float4x4 GetWorldViewProj(GPUShadows::Instance instance)
{
	precise float3 translation = float3(instance.World[0].w, instance.World[1].w, instance.World[2].w) - FrameBuffer::CameraPosAdjust.xyz;
	float4x4 world = float4x4(
		instance.World[0].xyz, translation.x,
		instance.World[1].xyz, translation.y,
		instance.World[2].xyz, translation.z,
		0.0, 0.0, 0.0, 1.0);
	// Spelled out in the order fxc emits for two row-major constants; a plain mul rounds differently here
	precise float4x4 result;
	[unroll] for (uint row = 0; row < 4; ++row)
	{
		float4 viewProj = FrameBuffer::CameraViewProj[row];
		result[row] = viewProj.x * world[0] + viewProj.y * world[1] + viewProj.z * world[2] + viewProj.w * world[3];
	}
	return result;
}

float3x4 GetBone(uint firstRow)
{
	float3x4 pivot = float3x4(0.0.xxx, FrameBuffer::CameraPosAdjust.x, 0.0.xxx, FrameBuffer::CameraPosAdjust.y, 0.0.xxx, FrameBuffer::CameraPosAdjust.z);
	return float3x4(Bones[firstRow], Bones[firstRow + 1], Bones[firstRow + 2]) - pivot;
}

VS_OUTPUT main(uint vertexID : SV_VertexID)
{
	GPUShadows::Instance instance = Instances[vertexID >> 16];
	uint stride = (instance.Flags >> GPUShadows::kStrideShift) & GPUShadows::kStrideMask;
	uint address = (instance.FirstVertexWord + (vertexID & 0xFFFF) * stride) * 4;

	precise float4 positionMS = float4(asfloat(Vertices.Load3(address)), 1.0);
	address += 12;
	uint texCoord = 0;
	float4 color = 1;
	float3 normalMS = 0;
	if (instance.Flags & GPUShadows::kTexCoord) {
		texCoord = Vertices.Load(address);
		address += 4;
	}
	if (instance.Flags & GPUShadows::kColor) {
		color = UnpackUnorm4(Vertices.Load(address));
		address += 4;
	}
	if (instance.Flags & GPUShadows::kNormal) {
		normalMS = UnpackUnorm4(Vertices.Load(address)).xyz * 2 - 1;
		address += 4;
	}

	precise float4 positionCS;
	[branch] if (instance.Flags & GPUShadows::kSkin)
	{
		uint3 skin = Vertices.Load3(address);
		float4 weights = float4(f16tof32(skin.x), f16tof32(skin.x >> 16), f16tof32(skin.y), f16tof32(skin.y >> 16));
		precise float4 boneWeights = weights / dot(weights, 1.0);
		uint4 rows = instance.Deformation + 3 * uint4(skin.z & 0xFF, (skin.z >> 8) & 0xFF, (skin.z >> 16) & 0xFF, skin.z >> 24);
		float3x4 world = GetBone(rows.x) * boneWeights.x + GetBone(rows.y) * boneWeights.y + GetBone(rows.z) * boneWeights.z + GetBone(rows.w) * boneWeights.w;
		precise float4 positionWS = float4(mul(positionMS, transpose(world)), 1);
		positionCS = mul(FrameBuffer::CameraViewProj, positionWS);
	}
	else
	{
		if (instance.Flags & GPUShadows::kSway) {
			float4 sway = TreeSway[instance.Deformation];
			float2 wave = SmoothSaturate(abs(2 * frac(float2(0.1, 0.25) * (sway.w * sway.y * sway.x) + dot(positionMS.xyz, 1.0.xxx) + 0.5) - 1));
			positionMS.xyz += normalMS * ((wave.x + 0.1 * wave.y) * (color.w * sway.z));
		}
		precise float4x4 modelViewProj = GetWorldViewProj(instance);
		positionCS = mul(modelViewProj, positionMS);
	}

	VS_OUTPUT output;
#	if defined(PARABOLOID)
	float2 paraboloid = Paraboloid[0].xy;
	float3 positionLS = positionCS.xyz / positionCS.w;
	float3 direction = normalize(normalize(positionLS) + float3(0, 0, paraboloid.y));
	output.PositionCS = float4(direction.xy / direction.z, paraboloid.x * length(positionLS), positionCS.w);
	precise float side = paraboloid.y * positionCS.z;
	output.Side = side * 0.5 + 0.5;
#	else
#		if defined(WINDOW_CASCADE)
	output.CasterClipZW = positionCS.zw;
#		endif
#		if defined(CASCADE)
	// Casters between the light and the cascade are flattened onto its near plane
	positionCS.z = max(0, positionCS.z);
#		endif
	output.PositionCS = positionCS;
#	endif
#	if defined(ALPHA_TEST)
	float2 uv = float2(f16tof32(texCoord), f16tof32(texCoord >> 16));
	output.TexCoordAlpha.xy = uv * instance.TexCoordOffsetScale.zw + instance.TexCoordOffsetScale.xy;
	output.TexCoordAlpha.z = (instance.Flags & GPUShadows::kColor) && !(instance.Flags & GPUShadows::kSway) ? color.w : 1.0;
	output.AlphaReference = instance.AlphaReference;
#	endif
	return output;
}
#endif

#if defined(PSHADER)
SamplerState BaseSampler : register(s0);
Texture2D<float4> BaseTexture : register(t0);

void main(VS_OUTPUT input)
{
#	if defined(WINDOW_CASCADE)
	WindowShadow::ClipSunwardCaster(input.PositionCS.xy, input.CasterClipZW.x / input.CasterClipZW.y);
#	endif
#	if defined(PARABOLOID)
	if (input.Side < 0)
		discard;
#	endif
#	if defined(ALPHA_TEST)
	float alpha = BaseTexture.SampleBias(BaseSampler, input.TexCoordAlpha.xy, SharedData::MipBias).w * input.TexCoordAlpha.z;
	if (alpha < input.AlphaReference)
		discard;
#	endif
}
#endif
