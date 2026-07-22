#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

/**
 * @brief Live editor for engine INI settings that the game caches in static globals.
 *
 * Each entry binds directly to the engine's cached value (resolved through the
 * Address Library), so slider changes apply immediately in-game without a restart.
 * Values can optionally be written back to the INIs or restored to their at-load
 * state. Ported from the standalone "Dynamic Settings" SKSE plugin; the original
 * SKSEMenuFramework UI is replaced by the native settings menu.
 */
struct DynamicSettings : Feature
{
public:
	static DynamicSettings* GetSingleton();

	/**
	 * @brief One engine setting exposed for live adjustment.
	 *
	 * `liveValue` points at the engine's cached copy of the INI setting (NOT the
	 * RE::Setting object), so writes take effect on the next frame that reads it.
	 */
	template <typename T>
	struct LiveSetting
	{
		T* liveValue = nullptr;
		T initial{};
		T min{};
		T max{};
		std::string name;     ///< INI key, e.g. "fShadowDistance:Display" (not translated)
		std::string tooltip;  ///< Localized guidance text (captured at DataLoaded)
		std::uint64_t seId = 0;

		LiveSetting(std::string a_name, T a_min, T a_max, std::uint64_t a_seId, std::uint64_t a_aeId, std::string a_tooltip);

		void RestoreInitial() { *liveValue = initial; }
		/// Reads the current INI/prefs value through the settings collections.
		T GetIniValue() const;
		/// Copies the live value into the RE::Setting and persists it to the INIs.
		void WriteSetting() const;
	};

	// Feature overrides
	std::string GetName() override { return "Dynamic Settings"; }
	virtual std::string GetDisplayName() override { return T("feature.dynamic_settings.name", "Dynamic Settings"); }
	std::string GetShortName() override { return "DynamicSettings"; }
	std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	bool IsCore() const override { return true; }

	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.dynamic_settings.description", "Adjust engine INI settings live, without restarting the game."),
			{ T("feature.dynamic_settings.key_feature_1", "Shadow, LOD, grass, and terrain draw distances applied instantly"),
				T("feature.dynamic_settings.key_feature_2", "Shadow map resolution switching"),
				T("feature.dynamic_settings.key_feature_3", "Save tweaked values back to the INIs, or restore the at-load values") } };
	}

	void DrawSettings() override;
	void DataLoaded() override;

	/// Writes every exposed setting back to the INI files.
	void WriteSettings();
	/// Restores every exposed setting to the value it had when the game loaded.
	void RestoreInitial();

private:
	/// Looks a setting up in the prefs collection first, then the base collection.
	static RE::Setting* GetGameSetting(std::string_view a_name);
	void SetShadowMapResolution(int a_value);

	std::vector<LiveSetting<float>> floatSettings;
	std::vector<LiveSetting<int>> intSettings;
	std::unique_ptr<LiveSetting<int>> shadowMapResolution;
	int shadowMapResolutionIndex = 0;
};
