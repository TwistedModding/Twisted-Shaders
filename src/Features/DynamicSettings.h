#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

/**
 * @brief Live editor for engine INI settings that the game caches in static globals.
 *
 * Two binding modes:
 * - Cached (Type B): the renderer reads a separate cached copy of the INI value, so the
 *   entry binds directly to that copy through the Address Library (SE/AE id pair) and
 *   writes apply immediately. The RE::Setting object is kept in sync so engine cache
 *   refreshes (e.g. RefreshINI or LightLimitFix's shadow-distance refresh) don't undo
 *   the slider.
 * - Setting-bound (Type A): the renderer reads the static RE::Setting object's value
 *   field every frame, so the entry binds to the Setting resolved by name -- no Address
 *   Library id needed, and it works unchanged on every game version.
 * Values can optionally be written back to the INIs or restored to their at-load state.
 * Ported from the standalone "Dynamic Settings" SKSE plugin; the original
 * SKSEMenuFramework UI is replaced by the native settings menu.
 */
struct DynamicSettings : Feature
{
public:
	static DynamicSettings* GetSingleton();

	/**
	 * @brief One engine setting exposed for live adjustment.
	 *
	 * `liveValue` points at whatever the renderer actually reads each frame: the
	 * engine's cached copy for Address-Library-bound entries (seId != 0), or the
	 * RE::Setting object's own value field for name-bound entries (seId == 0).
	 */
	template <typename T>
	struct LiveSetting
	{
		T* liveValue = nullptr;
		RE::Setting* setting = nullptr;  ///< Backing RE::Setting (null if not found)
		T initial{};
		T min{};
		T max{};
		std::string name;     ///< INI key, e.g. "fShadowDistance:Display" (not translated)
		std::string tooltip;  ///< Localized guidance text (captured at DataLoaded)
		std::string group;    ///< Localized section header this entry renders under
		std::uint64_t seId = 0;

		/// Cached-global binding (Type B): live value lives at the SE/AE Address Library id.
		LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::uint64_t a_seId, std::uint64_t a_aeId, std::string a_tooltip);
		/// Setting-bound (Type A): live value is the RE::Setting's own data field.
		LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::string a_tooltip);

		void RestoreInitial()
		{
			if (liveValue) {
				*liveValue = initial;
				SyncSettingObject();
			}
		}
		/// Reads the current INI/prefs value through the settings collections.
		T GetIniValue() const;
		/// Copies the live value into the RE::Setting and persists it to the INIs.
		void WriteSetting() const;
		/// Mirrors the live value into the RE::Setting's data field (no file write), so
		/// engine-side cache refreshes re-derive from the edited value instead of the
		/// stale INI one.
		void SyncSettingObject() const;

	private:
		void FinishInit(T a_min, T a_max);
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
			{ T("feature.dynamic_settings.key_feature_1", "Shadow, LOD, grass, tree, water, decal, and terrain settings applied instantly"),
				T("feature.dynamic_settings.key_feature_2", "Shadow map resolution switching and engine effect toggles"),
				T("feature.dynamic_settings.key_feature_3", "Save tweaked values back to the INIs, or restore the at-load values") } };
	}

	void DrawSettings() override;
	void DataLoaded() override;

	/// Writes every exposed setting back to the INI files.
	void WriteSettings();
	/// Restores every exposed setting to the value it had when the game loaded.
	void RestoreInitial();

	/// Looks a setting up in the prefs collection first, then the base collection.
	/// Falls back to the bare name (before ':') for settings the engine registers
	/// without a section suffix (e.g. fSkyCellRefFadeDistance).
	static RE::Setting* GetGameSetting(std::string_view a_name);

private:
	void SetShadowMapResolution(int a_value);
	void DrawGroup(const std::string& a_group);

	std::vector<LiveSetting<float>> floatSettings;
	std::vector<LiveSetting<int>> intSettings;
	std::vector<LiveSetting<bool>> boolSettings;
	std::vector<std::string> groupOrder;
	std::unique_ptr<LiveSetting<int>> shadowMapResolution;
	int shadowMapResolutionIndex = 0;
};
