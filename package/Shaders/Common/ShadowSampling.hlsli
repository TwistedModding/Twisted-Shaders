#ifndef __SHADOW_SAMPLING_DEPENDENCY_HLSL__
#define __SHADOW_SAMPLING_DEPENDENCY_HLSL__

#include "Common/Color.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif

#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#elif defined(SKYLIGHTING)
#	include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#endif

// Populated once per frame by Deferred::CopyShadowLightData from BSShadowDirectionalLight.
// Column-major float4x4 projections so HLSL `mul(proj, float4(pos, 1))` matches the
// XMMATRIX layout written by XMStoreFloat4x4 on the C++ side.
struct DirectionalShadowLightData
{
	column_major float4x4 ShadowProj[4];
	column_major float4x4 InvShadowProj[4];
	// World-space cascade split distances, one lane per cascade; lanes at or past
	// CascadeCount repeat the last cascade's values.
	float4 EndSplitDistances;
	float4 StartSplitDistances;
	// Post-projection depth equivalents (used by the Utility.hlsl shadow mask).
	float4 EndSplitDepths;
	float4 StartSplitDepths;
	// Focus shadow projections (per FocusShadowActor, max 4). Sample at
	// kSHADOWMAPS slice (4 + i) using FocusShadowProj[i]; only entries with
	// index < FocusShadowCount are valid.
	column_major float4x4 FocusShadowProj[4];
	uint FocusShadowCount;
	uint CascadeCount;  // directional cascade count in [1..4]; 0 = no directional shadows
	uint2 _pad0;
	// Per-cascade fade-in weight in [0,1]; 1 = fully faded in. A cascade newly activated by
	// raising the cascade count ramps from 0 so its shadows appear smoothly.
	float4 CascadeFade;
};

StructuredBuffer<DirectionalShadowLightData> DirectionalShadowLights : register(t98);

// World-space distance at which directional cascade shadows end.
float GetShadowCascadeFarDistance(DirectionalShadowLightData shadowData)
{
	return shadowData.EndSplitDistances[max(shadowData.CascadeCount, 1u) - 1];
}

// Selects the primary cascade for a linear view depth, the neighbouring cascade to blend
// toward, and the [0,1] blend factor inside the overlap region between them. Valid for any
// CascadeCount in [1..4]; callers reject depths past GetShadowCascadeFarDistance first.
// When no blend applies (deep inside a cascade, or in the last cascade) the secondary
// equals the primary and the factor is 0.
void SelectShadowCascades(DirectionalShadowLightData shadowData, float viewDepth,
	out uint primaryCascade, out uint secondaryCascade, out float cascadeBlendFactor)
{
	const uint cascadeCount = max(shadowData.CascadeCount, 1u);
	primaryCascade = 0;
	[unroll] for (uint i = 1; i < 4; i++) {
		if (i < cascadeCount && viewDepth > shadowData.EndSplitDistances[i - 1])
			primaryCascade = i;
	}
	secondaryCascade = min(primaryCascade + 1, cascadeCount - 1);
	if (secondaryCascade == primaryCascade) {
		cascadeBlendFactor = 0.0;
	} else {
		// The next cascade starts before the current one ends (fSplitOverlap); ramp
		// across that shared band.
		const float blendStart = shadowData.StartSplitDistances[secondaryCascade];
		const float blendEnd = shadowData.EndSplitDistances[primaryCascade];
		cascadeBlendFactor = saturate((viewDepth - blendStart) / max(blendEnd - blendStart, 1e-4));
	}
}

// Applies the per-cascade fade-in weight to a sampled shadow (1 = fully lit / visible,
// 0 = fully shadowed). A cascade freshly activated by raising the cascade count fades its
// shadow in from lit, so growing the count doesn't pop. Pass the same primary/secondary
// cascades and blend factor used to sample; established cascades have weight 1 (no-op).
float ApplyCascadeFadeIn(DirectionalShadowLightData shadowData, float shadowVisibility,
	uint primaryCascade, uint secondaryCascade, float cascadeBlendFactor)
{
	const float fade = lerp(shadowData.CascadeFade[primaryCascade], shadowData.CascadeFade[secondaryCascade], cascadeBlendFactor);
	return lerp(1.0, shadowVisibility, fade);
}

#if defined(VOLUMETRIC_SHADOWS)
#	include "VolumetricShadows/VolumetricShadows.hlsli"
#endif

namespace ShadowSampling
{
	static const float MinDirectionalLightMultiplier = 1e-5;
	static const float3 LightingSampleNormal = float3(0, 0, 1);
	static const float3 ImageBasedLightingNormal = float3(0, 0, -1);

	bool HasDirectionalShadows()
	{
		return SharedData::HasDirectionalShadows;
	}

	float GetWorldShadow(float3 positionWS, float3 offset)
	{
		if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
			return 1.0;

		float worldShadow = 1.0;
#if defined(TERRAIN_SHADOWS)
		worldShadow = TerrainShadows::GetTerrainShadow(positionWS + offset, LinearSampler);
#endif

#if defined(CLOUD_SHADOWS)
		worldShadow *= CloudShadows::GetCloudShadowMult(positionWS, LinearSampler);
#endif

		return worldShadow;
	}

	float Get3DFilteredShadow(float3 positionWS, float3 viewDirection, float2 screenPosition, out float surfaceShadow)
	{
#if defined(EFFECT)
		float viewRayLength = min(Permutation::EffectRadius * 0.2, 256);
		float3 startPosition = positionWS - viewDirection * viewRayLength;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#elif defined(UNDERWATER)
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS - viewDirection * viewRayLength;
#else
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#endif

		float totalRayLength = distance(endPosition, startPosition);

		const float stepSize = 32.0;  // Fixed step size in world units

		uint sampleCount = clamp(uint(totalRayLength / stepSize + 0.5), 1, 4);
		float rcpSampleCount = rcp(sampleCount);

		float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);

		float worldShadow = 0.0;
		for (uint i = 0; i < sampleCount; i++) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 sampledPositionWS = lerp(endPosition, startPosition, t);
			float worldShadowSample = ShadowSampling::GetWorldShadow(sampledPositionWS, FrameBuffer::CameraPosAdjust.xyz);
			surfaceShadow = worldShadowSample;
			worldShadow += worldShadowSample;
		}

		if (worldShadow == 0.0 && surfaceShadow == 0.0)
			return 0.0;

		worldShadow *= rcpSampleCount;

#if defined(VOLUMETRIC_SHADOWS)
		if (HasDirectionalShadows()) {
			float vsmSurfaceShadow;
			float shadow = VolumetricShadows::GetVSMShadow3D(startPosition, endPosition, noise, sampleCount, vsmSurfaceShadow);
			surfaceShadow *= vsmSurfaceShadow;
			return worldShadow * shadow;
		}
#else
		return worldShadow;
#endif

		return worldShadow;
	}

	float GetLightingShadow(float3 worldPosition, out float detailedShadow)
	{
		if (!HasDirectionalShadows()) {
			detailedShadow = 1.0;
			return 1.0;
		}

#if defined(VOLUMETRIC_SHADOWS)
		float shadow = VolumetricShadows::GetVSMShadow2D(worldPosition, detailedShadow);
		return shadow;
#else
		detailedShadow = 1.0;
		return 1.0;
#endif
	}

	float3 GetRawAmbientLighting()
	{
		return max(0, SharedData::GetAmbient(LightingSampleNormal));
	}

	float3 GetAmbientLighting()
	{
		float3 ambientColor = GetRawAmbientLighting();

#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, ImageBasedLightingNormal);
		}
#endif

		return ambientColor;
	}

	float3 GetDirectionalLighting()
	{
		float llDirLightMult = (SharedData::linearLightingSettings.enableLinearLighting && !SharedData::linearLightingSettings.isDirLightLinear) ? SharedData::linearLightingSettings.dirLightMult : 1.0f;
		return Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, MinDirectionalLightMultiplier), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;
	}

	float3 GetSceneLightingColor()
	{
		return GetAmbientLighting() + GetDirectionalLighting();
	}

	void ExtractLighting(float3 inputColor, out float3 dirColor, out float3 ambientColor)
	{
		float3 ambientColorAmb = GetAmbientLighting();
		float3 dirLightColorDir = GetDirectionalLighting();

		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColorAmb);
		float dirLightLuma = Color::RGBToLuminance(dirLightColorDir);

		float totalLuma = ambientLuma + dirLightLuma;

		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColorAmb *= inputLuma / totalLuma;

		float3 dirLightColorAmb = max(0.0, inputColor - ambientColorAmb);

		dirColor = dirLightColorAmb;
		ambientColor = ambientColorAmb;
	}
}

#endif  // __SHADOW_SAMPLING_DEPENDENCY_HLSL__
