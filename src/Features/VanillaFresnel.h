#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

/**
 * @brief Gives vanilla (non-PBR) materials a Fresnel term so they pick up environment reflections.
 *
 * F0 and roughness are derived from each material's specular colour, glossiness and
 * environment map. Phong specular can optionally be replaced by GGX, and static cubemaps
 * by dynamic reflections.
 */
struct VanillaFresnel : Feature
{
	std::string GetName() override { return "Vanilla Fresnel"; }
	std::string GetDisplayName() override { return T("feature.vanilla_fresnel.name", "Vanilla Fresnel"); }
	std::string GetShortName() override { return "VanillaFresnel"; }
	std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	bool IsCore() const override { return true; }
	std::string_view GetShaderDefineName() override { return "VANILLA_FRESNEL"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.vanilla_fresnel.description", "Add realistic environmental reflections to vanilla materials."),
			{ T("feature.vanilla_fresnel.key_feature_1", "Add environmental reflections to all materials"),
				T("feature.vanilla_fresnel.key_feature_2", "Supports vanilla and complex materials"),
				T("feature.vanilla_fresnel.key_feature_3", "Optionally turn vanilla phong specular into GGX"),
				T("feature.vanilla_fresnel.key_feature_4", "Optionally turn static cubemaps into dynamic reflections") }
		};
	}

	/** @brief Hooks lighting geometry setup to flag eye materials for the shader. */
	void PostPostLoad() override;

	void RestoreDefaultSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void DrawSettings() override;

	/// Mirrored by SharedData::VanillaFresnelSettings.
	struct alignas(16) Settings
	{
		uint Enable = true;
		uint EnableGGX = false;
		uint EnableGGXOnGrass = false;
		uint EnableDynamicCubemapsConversion = false;
		uint EnableEyeSpecialHandling = true;
		float RoughnessMultiplier = 1.0f;
		float SpecularRoughnessBlend = 1.0f;
		float BaseF0Multiplier = 0.32f;
		float MinF0 = 0.02f;
		float CubemapToF0Multiplier = 1.0f;
		float ComplexMaterialF0Multiplier = 1.0f;
		float pad = 0.0f;
	} settings;
	STATIC_ASSERT_ALIGNAS_16(Settings);
};
