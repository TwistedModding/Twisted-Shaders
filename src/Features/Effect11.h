#pragma once

#include "Buffer.h"

#include <memory>
#include <winrt/base.h>

struct Effect11 : Feature
{
public:
	virtual inline std::string GetName() override { return "Effect11"; }
	virtual inline std::string GetShortName() override { return "Effect11"; }
	virtual std::string_view GetCategory() const override { return "Post-Processing"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Effect11 provides a framework for loading and executing ENBSeries-compatible FX effect files.\n"
			"This allows for advanced post-processing effects and visual enhancements using DirectX 11 Effect (.fx) files.",
			{ "ENBSeries-compatible FX support",
				"DirectX 11 Effect file loading",
				"Advanced post-processing pipeline",
				"Custom technique execution",
				"Dynamic UI variable system" }
		};
	}

	struct alignas(16) PerFrame
	{
		uint Enable;
		uint EnableSky;
		float ColorPow;
		float LightSpriteIntensity;

		float CloudsCurve;
		float CloudsDesaturation;
		float CloudsEdgeIntensity;
		float CloudsEdgeMoonMultiplier;

		uint EnableProceduralSun;
		float ProceduralSunDiskRadiusSq;
		float ProceduralSunDiskEdgeScale;
		float ProceduralSunGlowIntensity;

		float ProceduralSunCoronaFalloff;
		float ProceduralSunCoronaScale;
		uint UseProceduralGradientWeights;
		float ProceduralGradientWeightCurve;

		float ParticleIntensity;
		float ParticleLightingInfluence;
		float ParticleAmbientInfluence;
		float ParticlePointLightingInfluence;

		uint EnableVolumetricRays;
		float VolumetricRaysIntensity;
		float VolumetricRaysExtinction;
		float VolumetricRaysSkyColorAmount;

		float VolumetricRaysDesaturation;
		float3 VolumetricRaysColorFilter;

		uint EnableCloudsScattering;
		float SkyScatteringIntensity;
		float SkyScatteringAmount;
		float SkyScatteringColorFromSun;

		float3 SkyScatteringColor;
		float SkyScatteringCloudsLightingSunMultiplier;

		float SkyScatteringCloudsLightingMoonIntensity;
		uint EnableRain;
		float RainMotionStretch;
		float RainMotionTransparency;

		float FireIntensity;
		float FireCurve;
		uint pad0;

		uint EnableWater;
		float WaterWavesAmplitude;

		float WaterMuddiness;
		float WaterSunLightingMultiplier;
		float WaterSunSpecularMultiplier;
		float WaterFresnelMin;

		float WaterFresnelMax;
		float WaterFresnelMultiplier;
		float WaterReflectionAmount;
		float EnbPadding;

		// Keeps the field count a multiple of 4, so alignas(16) adds no implicit tail
		// padding (C4324 under /WX). pad1 replaces the removed EnableCloudsLightingFromMoon;
		// without it the struct lands at 220 bytes and the warning fires.
		float StructPadding0;
		float StructPadding1;
		uint pad1;
	};

	// FeatureData (b6) is a flat shared cbuffer, so this struct's size is load-bearing for
	// every feature declared after it. Lock it: alignas(16) makes a %16 assert vacuous, and
	// C4324 only catches the tail-padding case, so assert the exact size against the
	// SharedData.hlsli mirror instead.
	static_assert(sizeof(PerFrame) == 224, "Effect11::PerFrame must stay in sync with ENBSettings in SharedData.hlsli");

	bool enableEffect = false;

	ID3D11PixelShader* raymarchVolumetricRaysPS = nullptr;
	ID3D11PixelShader* applyVolumetricRaysPS = nullptr;
	ID3D11ComputeShader* blurHCS = nullptr;
	ID3D11ComputeShader* blurVCS = nullptr;
	ID3D11BlendState* additiveBlendState = nullptr;
	ID3D11BlendState* alphaBlendState = nullptr;

	std::unique_ptr<Texture2D> vlTexA;
	std::unique_ptr<Texture2D> vlTexB;
	std::unique_ptr<Texture2D> vlDepthHalf;
	std::unique_ptr<ConstantBuffer> vlBlurCB;

	winrt::com_ptr<ID3D11Texture2D> raindropTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> raindropSRV;
	std::string raindropStatus;
	void LoadRaindropTexture();

	PerFrame GetCommonBufferData();

	virtual void DrawSettings() override;
	virtual void SetupResources() override;
	virtual void Prepass() override;
	virtual void ClearShaderCache() override;

	void DrawVolumetricRays();

	void OnSkyUpdateColors(RE::Sky* a_sky);
	void OverrideWeather(RE::Sky* a_sky);
	void CheckCommonData();
	void OverridePointLightColor(float3& a_color);

	struct DirectionalAmbientColors
	{
		RE::NiColor directionalAmbientColors[3][2];
	};
	void OverrideAmbientLighting(DirectionalAmbientColors& DirectionalAmbientColors);

	void ModifySky(RE::BSRenderPass* Pass);
	__declspec(noinline) void ModifyParticle(RE::BSRenderPass* Pass);
	void ParticleShaderHacks();
	bool HandleTonemapRender(RE::RENDER_TARGET a_input, RE::RENDER_TARGET a_output);
};
