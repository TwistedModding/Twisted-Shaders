#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

/**
 * @brief Adjusts engine INI settings while playing.
 *
 * The engine reads a setting in one of two ways, and each entry binds accordingly:
 * - Through a cached copy made at startup. Writing the Setting does nothing until the copy
 *   is refreshed, so the entry binds the copy itself through an SE/AE Address Library ID
 *   pair, and mirrors each edit into the Setting so a refresh does not undo it.
 * - From the Setting directly. The entry binds the Setting by name and needs no ID.
 *
 * Values can be written back to the INIs or restored to what they were at load.
 */
struct DynamicSettings : Feature
{
public:
	/** @brief One engine setting exposed for live adjustment. */
	template <typename T>
	struct LiveSetting
	{
		T* liveValue = nullptr;          ///< What the engine reads: the cached copy, or the Setting's own value
		RE::Setting* setting = nullptr;  ///< Null if the engine has no setting by this name
		T initial{};
		T min{};
		T max{};
		std::string name;     ///< INI key, e.g. "fShadowDistance:Display"
		std::string tooltip;  ///< Localized
		std::string group;    ///< Localized header this entry is drawn under
		std::uint64_t seId = 0;

		/** @brief Binds the engine's cached copy at an SE/AE Address Library ID pair. */
		LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::uint64_t a_seId, std::uint64_t a_aeId, std::string a_tooltip);
		/** @brief Binds the Setting's own value. */
		LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::string a_tooltip);

		/** @brief Puts back the value from load. */
		void RestoreInitial()
		{
			if (liveValue) {
				*liveValue = initial;
				SyncSettingObject();
			}
		}
		/** @brief The value held by the Setting. */
		T GetIniValue() const;
		/** @brief Copies the live value into the Setting and saves it to the INI that owns it. */
		void WriteSetting() const;
		/** @brief Copies the live value into the Setting without saving. */
		void SyncSettingObject() const;

	private:
		void FinishInit(T a_min, T a_max);
	};

	std::string GetName() override { return "Dynamic Settings"; }
	std::string GetDisplayName() override { return T("feature.dynamic_settings.name", "Dynamic Settings"); }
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

	/** @brief Writes every exposed setting to the INI files. */
	void WriteSettings();
	/** @brief Restores every exposed setting to the value it had when the game loaded. */
	void RestoreInitial();

	/** @brief Finds a setting in the prefs collection, then the base one, retrying without the section suffix. */
	static RE::Setting* GetGameSetting(std::string_view a_name);

private:
	void DrawGroup(const std::string& a_group);

	/** @brief Calls a_function with every float, int and bool entry. */
	void ForEachSetting(auto&& a_function)
	{
		for (auto& setting : floatSettings)
			a_function(setting);
		for (auto& setting : intSettings)
			a_function(setting);
		for (auto& setting : boolSettings)
			a_function(setting);
	}

	std::vector<LiveSetting<float>> floatSettings;
	std::vector<LiveSetting<int>> intSettings;
	std::vector<LiveSetting<bool>> boolSettings;
	std::vector<std::string> groupOrder;
	std::unique_ptr<LiveSetting<int>> shadowMapResolution;
	int shadowMapResolutionIndex = 0;
};
