#include "BodyFluids/Strand.hlsli"
#include "Common/TransferFunctions.hlsli"
#define ENABLE_LL

cbuffer FixtureData : register(b0)
{
	uint2 OutputSize;
	uint ReverseZ;
	uint LightRig;
	uint CameraRig;
	uint ReferenceSurfaceRig;
};

namespace SharedData
{
	static const struct
	{
		float Density;
		float Roughness;
		float TexelSize;
		float Relief;
	} bodyFluidsSettings = { 3.8, 0.13, 1.0 / 1024.0, 1.0 };
}

namespace ColorManagement
{
	float3 SRGBToWorking(float3 color) { return TransferFunctions::SRGBToLinear(color); }
}

namespace Color
{
	float3 LinearSRGBToWorking(float3 color) { return color; }
}

namespace FrameBuffer
{
	float3 WorldToView(float3 direction, bool rightEye) { return direction; }
}

namespace Permutation
{
	cbuffer FixturePermutation : register(b4)
	{
		uint ExtraFeatureDescriptor;
	};
	namespace ExtraFeatureFlags
	{
		static const uint BFFilm = 1 << 15;
		static const uint BFTorso = 1 << 16;
	}
}

#include "BodyFluids/BodyFluids.hlsli"
#include "BodyFluids/Transmission.hlsli"

static const float2 HalfView = float2(5.3, 2.5);
static const float2 HalfPatch = float2(1.43, 1.65);
static const float PatchSpacing = 3.4;
static const float FarPlane = 16.0;

float2 ViewSize() { return HalfView * (CameraRig == 0 ? 1 : 1.18); }
float2 ViewCenter() { return CameraRig == 0 ? 0.0 : float2(0.3, 0.2); }

float4x4 Projection()
{
	const float scale = (ReverseZ != 0 ? -1.0 : 1.0) / FarPlane;
	float2 view = ViewSize();
	float2 shift = -ViewCenter() / view;
	return float4x4(rcp(view.x), 0, 0, shift.x,
	               0, rcp(view.y), 0, shift.y,
	               0, 0, scale, ReverseZ != 0 ? 1 : 0,
	               0, 0, 0, 1);
}

float4 SurfaceAt(float2 uv, uint patch)
{
	float2 local = (uv * float2(2, -2) + float2(-1, 1)) * HalfPatch;
	float curved = patch == 0 ? dot(local, local) : local.x * local.x;
	float radicand = (patch == 0 ? 1.38 * 1.38 : 1.55 * 1.55) - curved;
	float depth = patch < 2 ? 5.4 - sqrt(max(radicand, 0.0)) : 4.9 + 0.54 * local.y + 0.19 * local.x;
	bool covered = patch != 0 || radicand > 0.0;
	return float4(local.x + (int(patch) - 1) * PatchSpacing, local.y, depth, covered ? 1.0 : 0.0);
}

RWTexture2D<float4> Atlas0 : register(u0);
RWTexture2D<float4> Atlas1 : register(u1);
RWTexture2D<float4> Atlas2 : register(u2);
RWTexture2D<float> Film : register(u3);

[numthreads(8, 8, 1)]
void MakeAtlases(uint2 at : SV_DispatchThreadID)
{
	float2 uv = (at + 0.5) / BodyFluids::AtlasSize;
	Atlas0[at] = SurfaceAt(uv, 0);
	Atlas1[at] = SurfaceAt(uv, 1);
	Atlas2[at] = SurfaceAt(uv, 2);
	float width = uv.x - 0.55 - 0.05 * sin(uv.y * 15.0);
	Film[at] = 0.07 * exp(-1100.0 * width * width) * smoothstep(0.10, 0.27, uv.y) * (1.0 - smoothstep(0.72, 0.90, uv.y));
}

struct RenderSample
{
	float4 Color : SV_Target0;
	float4 Normal : SV_Target1;
	float4 Water : SV_Target2;
	float4 Optics : SV_Target3;
};

SamplerState FilmSampler : register(s0);

float3 BaseColor(float2 uv)
{
	bool square = (int(floor(uv.x * 9.0) + floor(uv.y * 9.0)) & 1) != 0;
	return square ? float3(0.26, 0.17, 0.11) : float3(0.13, 0.084, 0.057);
}

float3 FixedLight() { return normalize(LightRig == 0 ? float3(-0.40, 0.55, -0.72) : float3(0.92, 0.17, -0.24)); }

void DirectSpecularFactors(float nl, float nv, float vh, float alphaSquared, out float visibility, out float3 fresnel)
{
	visibility = 0.5 / max(nl * sqrt(nv * nv * (1.0 - alphaSquared) + alphaSquared) + nv * sqrt(nl * nl * (1.0 - alphaSquared) + alphaSquared), 1e-5);
	fresnel = BodyFluids::Reflectance + (1.0 - BodyFluids::Reflectance) * pow(1.0 - vh, 5);
}

float3 DirectSpecular(float3 normal, float3 light, float roughness, float wet)
{
	const float3 view = float3(0, 0, -1);
	float3 halfVector = normalize(view + light);
	float nl = saturate(dot(normal, light));
	float nv = max(saturate(dot(normal, view)), 1e-4);
	float nh = saturate(dot(normal, halfVector));
	float vh = saturate(dot(view, halfVector));
	float a = roughness * roughness;
	float a2 = a * a;
	float d = nh * nh * (a2 - 1.0) + 1.0;
	float distribution = a2 / max(3.14159265 * d * d, 1e-8);
	float visibility;
	float3 fresnel;
	DirectSpecularFactors(nl, nv, vh, a2, visibility, fresnel);
	return 1.6 * wet * fresnel * distribution * visibility * nl;
}

RenderSample Shade(float3 albedo, float3 diffuseNormal, BodyFluids::Layer layer, float thickness, float marker, float depth)
{
	float3 light = FixedLight();
	float3 specular = DirectSpecular(layer.Normal, light, layer.Roughness, layer.Wet);
	RenderSample sample;
	sample.Color = float4(albedo * (0.22 + 1.6 * saturate(dot(diffuseNormal, light))) + specular, 1);
	sample.Normal = float4(layer.Normal, layer.Roughness);
	sample.Water = float4(thickness, layer.Milky, dot(specular, float3(0.2126, 0.7152, 0.0722)), marker);
	sample.Optics = float4(marker == 1 ? layer.Milky : 1.0, depth, depth + (marker == 1 ? layer.Normal.z * thickness : 0.0), marker);
	return sample;
}

float4 FullscreenVS(uint id : SV_VertexID) : SV_Position
{
	float2 corner = float2((id << 1) & 2, id & 2);
	return float4(corner * float2(2, -2) + float2(-1, 1), 0, 1);
}

#if !defined(BODY_FLUIDS_VOLUME)
RenderSample OpaquePS(float4 pixel : SV_Position, out float depth : SV_Depth)
{
	float2 xy = (pixel.xy / OutputSize * float2(2, -2) + float2(-1, 1)) * ViewSize() + ViewCenter();
	uint patch = min(uint(floor((xy.x + 1.5 * PatchSpacing) / PatchSpacing)), 2u);
	float2 uv = (xy - float2((int(patch) - 1) * PatchSpacing, 0)) / (HalfPatch * float2(2, -2)) + 0.5;
	float4 place = SurfaceAt(uv, patch);
	if (any(uv < 0.0) || any(uv > 1.0) || place.w == 0.0) {
		depth = ReverseZ != 0 ? 0 : 1;
		RenderSample clear = (RenderSample)0;
		clear.Color = float4(0.035, 0.045, 0.06, 1.0);
		return clear;
	}
	float3 position = place.xyz;
	float localX = xy.x - (int(patch) - 1) * PatchSpacing;
	float3 normal = patch == 2 ? normalize(float3(0.19, 0.54, -1)) :
		normalize(float3(localX, patch == 0 ? xy.y : 0, position.z - 5.4));
	float3 shapeNormal = normal;
	float3 albedo = BaseColor(uv);
	BodyFluids::Layer layer = BodyFluids::GetLayer(albedo, normal, shapeNormal, uv, position, normal, 0, 0, 0, FilmSampler);
	depth = mul(Projection(), float4(position, 1)).z;
	return Shade(albedo, normal, layer, BodyFluids::Height.SampleLevel(FilmSampler, uv, 0), 1, position.z);
}
#endif

#if !defined(BODY_FLUIDS_VOLUME)
#include "Reference.hlsli"
#endif

struct StrandVarying
{
	float4 Position : SV_Position;
	float3 World : TEXCOORD0;
	float3 Normal : TEXCOORD1;
	float3 Coordinate : TEXCOORD2;
	float3 Contact : TEXCOORD3;
	float2 UV : TEXCOORD4;
	float Thickness : TEXCOORD5;
	nointerpolation float Marker : TEXCOORD6;
};

StrandVarying StrandAttributes(BodyFluids::StrandVertex strand, float4x4 projection, uint segment)
{
	StrandVarying result;
	result.Position = strand.Valid ? mul(projection, float4(strand.Position, 1)) : float4(-3, -3, 0, 1);
	result.World = strand.Position;
	result.Normal = strand.Normal;
	result.Coordinate = strand.Coordinate;
	result.Contact = float3(strand.Contact, strand.OnSkin, strand.OverSkin);
	result.UV = strand.UV;
	result.Thickness = strand.Thickness;
	result.Marker = segment < 15 ? 2 : segment < 23 ? 3 : 4;
	return result;
}

StrandVarying StrandVS(uint id : SV_VertexID, uint instance : SV_InstanceID)
{
	float4x4 projection = Projection();
	uint width = BodyFluids::Sides + 1;
	return StrandAttributes(BodyFluids::GetStrandVertexOnGrid(instance, id / width, id % width, projection), projection, instance);
}

StrandVarying ExpandedVS(uint id : SV_VertexID)
{
	float4x4 projection = Projection();
	return StrandAttributes(BodyFluids::GetStrandVertex(id, projection), projection, id / BodyFluids::SegmentVertices);
}

#if defined(BODY_FLUIDS_VOLUME)
RenderSample StrandPS(StrandVarying input)
{
	float3 albedo = BaseColor(input.UV);
	float3 normal = normalize(input.Normal);
	float3 shapeNormal = normal;
	BodyFluids::Layer layer = BodyFluids::GetLayer(albedo, normal, shapeNormal, input.UV, input.World, normal, input.Thickness, input.Coordinate, input.Contact, FilmSampler);
	return Shade(albedo, normal, layer, input.Thickness, input.Marker, input.World.z);
}

struct OpticalStrandSample
{
	float4 Radiance : SV_Target0;
	float4 RayMotion : SV_Target1;
};

OpticalStrandSample OpticalStrandPS(StrandVarying input)
{
	float3 albedo = BaseColor(input.UV);
	float3 normal = normalize(input.Normal);
	float3 shapeNormal = normal;
	BodyFluids::Layer layer = BodyFluids::GetLayer(albedo, normal, shapeNormal, input.UV, input.World, normal, input.Thickness, input.Coordinate, input.Contact, FilmSampler);
	const float3 view = float3(0.0, 0.0, -1.0);
	float3 surface = dot(layer.Normal, view) >= 0.0 ? layer.Normal : -layer.Normal;
	float facing = saturate(dot(surface, view));
	float depth = 2.0 * layer.Thickness * lerp(facing, 0.5, input.Contact.y);
	float fresnel = layer.Wet * (BodyFluids::Reflectance.x + (1.0 - BodyFluids::Reflectance.x) * pow(1.0 - facing, 5));
	float3 scatter = albedo * layer.Milky * (0.22 + 1.6 * saturate(dot(normal, FixedLight())));
	float3 reflection = DirectSpecular(surface, FixedLight(), layer.Roughness, layer.Wet) + fresnel * 0.22;
	OpticalStrandSample result;
	result.Radiance = float4(scatter + reflection, FluidOptics::Transmission(layer.Milky, depth, fresnel));
	result.RayMotion = float4(FluidOptics::RefractionUV(input.World, -view, surface, depth, Projection()), 0.0, 0.0);
	return result;
}
#endif
