#include "DynamicSettings.h"

#include "EngineFixes/ShadowCascadeExtension.h"
#include "Globals.h"
#include "Util.h"
#include "Utils/UI.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "feature.dynamic_settings."

namespace
{
	// iShadowMapResolution accepts power-of-two sizes; -1 lets the engine pick.
	constexpr std::array<int, 8> ShadowMapResolutions{ 256, 512, 1024, 2048, 4096, 8192, 16384, -1 };
}

DynamicSettings* DynamicSettings::GetSingleton()
{
	return &globals::features::dynamicSettings;
}

RE::Setting* DynamicSettings::GetGameSetting(std::string_view a_name)
{
	RE::Setting* setting = RE::INIPrefSettingCollection::GetSingleton()->GetSetting(a_name);
	if (!setting)
		setting = RE::INISettingCollection::GetSingleton()->GetSetting(a_name);
	return setting;
}

template <typename T>
DynamicSettings::LiveSetting<T>::LiveSetting(std::string a_name, T a_min, T a_max, std::uint64_t a_seId, std::uint64_t a_aeId, std::string a_tooltip) :
	liveValue(reinterpret_cast<T*>(REL::RelocationID(a_seId, a_aeId).address())),
	name(std::move(a_name)),
	tooltip(std::move(a_tooltip)),
	seId(a_seId)
{
	initial = GetIniValue();
	// Widen the range so an already-customized INI value is never clamped away.
	max = initial > a_max ? initial : a_max;
	min = initial < a_min ? initial : a_min;
}

template <typename T>
T DynamicSettings::LiveSetting<T>::GetIniValue() const
{
	if (RE::Setting* setting = DynamicSettings::GetGameSetting(name)) {
		if constexpr (std::is_same_v<T, float>) {
			if (setting->GetType() == RE::Setting::Type::kFloat)
				return setting->GetFloat();
		} else {
			if (setting->GetType() == RE::Setting::Type::kInteger)
				return static_cast<T>(setting->GetInteger());
		}
	}
	logger::warn("[DynamicSettings] setting {} not found or wrong type; defaulting to 0", name);
	return T{};
}

template <typename T>
void DynamicSettings::LiveSetting<T>::WriteSetting() const
{
	RE::Setting* setting = DynamicSettings::GetGameSetting(name);
	if (!setting) {
		logger::warn("[DynamicSettings] cannot write {}: setting not found", name);
		return;
	}
	if constexpr (std::is_same_v<T, float>)
		setting->SetFloat(*liveValue);
	else
		setting->SetInteger(*liveValue);
	// Prefs collection owns user-facing settings (SkyrimPrefs.ini); fall back to
	// the base collection (Skyrim.ini) for settings it does not manage.
	if (!RE::INIPrefSettingCollection::GetSingleton()->WriteSetting(setting))
		RE::INISettingCollection::GetSingleton()->WriteSetting(setting);
}

void DynamicSettings::DataLoaded()
{
	// Address Library IDs (SE, AE) point at the engine's cached copies of these
	// settings — the values the renderer actually reads each frame.
	floatSettings.clear();
	floatSettings.emplace_back("fShadowDistance:Display", 0.0f, 10000.0f, 528314, 415263,
		T(TKEY("tooltip_shadow_distance"), "Default is 2500. Low is 2000. Medium is 2500. High is 4000. Ultra is 8000. Recommended is 4000."));
	floatSettings.emplace_back("fLODFadeOutMultObjects:LOD", 0.01f, 20.0f, 513144, 390868,
		T(TKEY("tooltip_lod_objects"), "Default is 5. Low is 2.5. Medium is 3.5. High is 4.5. Ultra is 15. [fences, signs, dirt cliffs, objects]"));
	floatSettings.emplace_back("fLODFadeOutMultObjects:LOD", 0.01f, 20.0f, 513147, 390871,
		T(TKEY("tooltip_lod_objects_2"), "Shared INI setting; the last one saved wins. [crops, shrubs, trees]"));
	floatSettings.emplace_back("fLODFadeOutMultItems:LOD", 0.01f, 20.0f, 513145, 390869,
		T(TKEY("tooltip_lod_items"), "Default is 3. Low is 1. Medium is 2.5. High is 7.5. Ultra is 15."));
	floatSettings.emplace_back("fLODFadeOutMultActors:LOD", 0.01f, 20.0f, 513146, 390870,
		T(TKEY("tooltip_lod_actors"), "Default is 6. Low is 2.5. Medium is 3. High is 6. Ultra is 15."));
	floatSettings.emplace_back("fLODFadeOutMultSkyCell:LOD", 0.001f, 1.0f, 513152, 390876,
		T(TKEY("tooltip_lod_skycell"), "Default is 1."));
	floatSettings.emplace_back("fGrassStartFadeDistance:Grass", 0.0f, 20000.0f, 527758, 414681,
		T(TKEY("tooltip_grass_fade"), "Default is 3500. Low is 0. Medium is 3000. High is 5000. Ultra is 7000."));
	// Binds the engine's live fade-length global (SetGrassFade's end-start result), which
	// equals fGrassFadeRange 1:1 unless start+range exceeds the grass cell-extent cap.
	// Traced + id-verified on both 1.5.97 and 1.6.1170 (same consumer as the start-fade
	// global the original mod already exposed).
	floatSettings.emplace_back("fGrassFadeRange:Grass", 0.0f, 20000.0f, 527759, 414682,
		T(TKEY("tooltip_grass_fade_range"), "Length of the fade band past the grass fade start distance. Default is 3000. Applies instantly; clamped by the loaded grass cell extent."));
	floatSettings.emplace_back("fTreeLoadDistance:TerrainManager", 12500.0f, 80000.0f, 508319, 379934,
		T(TKEY("tooltip_tree_load"), "Default is 25000. Low is 12500. Medium is 25000. High is 40000. Ultra is 75000."));
	floatSettings.emplace_back("fBlockLevel0Distance:TerrainManager", 15000.0f, 40000.0f, 508313, 379925,
		T(TKEY("tooltip_block_level0"), "Default is 20480. Low is 15000. Medium is 20480. High is 25000. Ultra is 35000."));
	floatSettings.emplace_back("fBlockLevel1Distance:TerrainManager", 25000.0f, 80000.0f, 508315, 379928,
		T(TKEY("tooltip_block_level1"), "Default is 32768. Low is 25000. Medium is 32768. High is 40000. Ultra is 70000."));
	floatSettings.emplace_back("fBlockMaximumDistance:TerrainManager", 12500.0f, 270000.0f, 508317, 379931,
		T(TKEY("tooltip_block_maximum"), "Default is 100000. Low is 75000. Medium is 100000. High is 150000. Ultra is 250000."));
	floatSettings.emplace_back("fFirstSliceDistance:Display", 0.01f, 8000.0f, 513795, 391848,
		T(TKEY("tooltip_first_slice"), "Distance of the first shadow cascade split. Recommended is 2896."));

	shadowMapResolution = std::make_unique<LiveSetting<int>>("iShadowMapResolution:Display", -1, 16384, 528318, 415268,
		T(TKEY("tooltip_shadow_map_resolution"), "Recommended is 1024 or higher, in texture-size increments. -1 and 16384 give the same result."));
	SetShadowMapResolution(shadowMapResolution->initial);

	// iMinGrassSize is a Type-A setting: the grass system reads the static Setting
	// object's value field directly (verified against the AE address library --
	// id 359422 resolves to that exact field), so the live write takes effect the
	// next time a cell streams its grass in. Changes are not retroactive on cells
	// already loaded around the player.
	intSettings.clear();
	intSettings.emplace_back("iMinGrassSize:Grass", 1, 400, 501114, 359422,
		T(TKEY("tooltip_min_grass_size"), "Default is 20; raising it to 40+ thins dense grass for a large performance gain. Only affects cells loaded after the change."));

	// The Setting object's value field (IDs verified on 1.5.97 / 1.6.1170) doubles as the
	// desired cascade count: ShadowCascadeExtension::EnforceCascadeCount applies it to the
	// live directional light every frame before shadowmap rendering, so the slider takes
	// effect instantly. The upper bound is what the engine allocated for at boot (4 with
	// the extension's patches, otherwise the value iNumSplits had at startup).
	intSettings.emplace_back("iNumSplits:Display", 1,
		static_cast<int>(ShadowCascadeExtension::RuntimeMaxCascades()), 513757, 391727,
		T(TKEY("tooltip_num_splits"), "Number of directional shadow cascades. Applies instantly. Default is 2; higher counts sharpen nearby shadows at the same shadowmap resolution and extend usable shadow distance, at the cost of extra shadowmap rendering."));
}

void DynamicSettings::SetShadowMapResolution(int a_value)
{
	*shadowMapResolution->liveValue = a_value;
	if (auto it = std::ranges::find(ShadowMapResolutions, a_value); it != ShadowMapResolutions.end()) {
		shadowMapResolutionIndex = static_cast<int>(std::distance(ShadowMapResolutions.begin(), it));
	} else {
		shadowMapResolutionIndex = static_cast<int>(ShadowMapResolutions.size()) - 1;
		*shadowMapResolution->liveValue = -1;
	}
}

void DynamicSettings::DrawSettings()
{
	if (floatSettings.empty() || !shadowMapResolution) {
		ImGui::TextDisabled("%s", T(TKEY("not_initialized"), "Engine settings are not resolved until the game data has loaded."));
		return;
	}

	for (auto& setting : floatSettings) {
		ImGui::SliderFloat(std::format("{}##{}", setting.name, setting.seId).c_str(), setting.liveValue, setting.min, setting.max);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", setting.tooltip.c_str());
			ImGui::Text(T(TKEY("at_load_format"), "At load: %.2f"), setting.initial);
		}
	}

	for (auto& setting : intSettings) {
		ImGui::SliderInt(std::format("{}##{}", setting.name, setting.seId).c_str(), setting.liveValue, setting.min, setting.max);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", setting.tooltip.c_str());
			ImGui::Text(T(TKEY("at_load_int_format"), "At load: %d"), setting.initial);
		}
	}

	ImGui::Spacing();
	if (ImGui::BeginCombo(shadowMapResolution->name.c_str(), std::to_string(ShadowMapResolutions[shadowMapResolutionIndex]).c_str())) {
		for (int i = 0; i < static_cast<int>(ShadowMapResolutions.size()); ++i) {
			const bool isSelected = (shadowMapResolutionIndex == i);
			if (ImGui::Selectable(std::to_string(ShadowMapResolutions[i]).c_str(), isSelected))
				SetShadowMapResolution(ShadowMapResolutions[i]);
			if (isSelected)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", shadowMapResolution->tooltip.c_str());
		ImGui::Text(T(TKEY("at_load_int_format"), "At load: %d"), shadowMapResolution->initial);
	}

	ImGui::Spacing();
	if (ImGui::Button(T(TKEY("save_to_inis"), "Save all to INIs")))
		WriteSettings();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("save_to_inis_tooltip"), "Writes the current values into the game's INI files so they persist across restarts."));
	ImGui::SameLine();
	if (ImGui::Button(T(TKEY("restore_initial"), "Restore at-load values")))
		RestoreInitial();

	ImGui::Spacing();
	Util::Text::WrappedInfo("%s", T(TKEY("ini_note"),
		"Note: other mods can ship INIs that override the game's. Saved values take full effect after RefreshINI in the console or a restart."));
}

void DynamicSettings::WriteSettings()
{
	for (const auto& setting : floatSettings)
		setting.WriteSetting();
	for (const auto& setting : intSettings)
		setting.WriteSetting();
	shadowMapResolution->WriteSetting();
	logger::info("[DynamicSettings] wrote {} settings to the INI collections", floatSettings.size() + 1);
}

void DynamicSettings::RestoreInitial()
{
	for (auto& setting : floatSettings)
		setting.RestoreInitial();
	for (auto& setting : intSettings)
		setting.RestoreInitial();
	SetShadowMapResolution(shadowMapResolution->initial);
}

#undef I18N_KEY_PREFIX
