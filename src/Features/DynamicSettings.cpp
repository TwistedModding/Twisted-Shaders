#include "DynamicSettings.h"

#include "EngineFixes/ShadowCascadeExtension.h"
#include "EngineFixes/ShadowResolution.h"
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
	if (!setting) {
		// A few settings are registered without their section suffix
		// (e.g. fSkyCellRefFadeDistance despite living under [MAIN]).
		if (auto colon = a_name.find(':'); colon != std::string_view::npos) {
			auto bare = std::string(a_name.substr(0, colon));
			setting = RE::INIPrefSettingCollection::GetSingleton()->GetSetting(bare);
			if (!setting)
				setting = RE::INISettingCollection::GetSingleton()->GetSetting(bare);
		}
	}
	return setting;
}

template <typename T>
DynamicSettings::LiveSetting<T>::LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::uint64_t a_seId, std::uint64_t a_aeId, std::string a_tooltip) :
	liveValue(reinterpret_cast<T*>(REL::RelocationID(a_seId, a_aeId).address())),
	setting(DynamicSettings::GetGameSetting(a_name)),
	name(std::move(a_name)),
	tooltip(std::move(a_tooltip)),
	group(std::move(a_group)),
	seId(a_seId)
{
	FinishInit(a_min, a_max);
}

template <typename T>
DynamicSettings::LiveSetting<T>::LiveSetting(std::string a_group, std::string a_name, T a_min, T a_max, std::string a_tooltip) :
	setting(DynamicSettings::GetGameSetting(a_name)),
	name(std::move(a_name)),
	tooltip(std::move(a_tooltip)),
	group(std::move(a_group))
{
	if (setting) {
		if constexpr (std::is_same_v<T, float>)
			liveValue = &setting->data.f;
		else if constexpr (std::is_same_v<T, bool>)
			liveValue = &setting->data.b;
		else
			liveValue = &setting->data.i;
	} else {
		logger::warn("[DynamicSettings] setting {} not found; hiding its entry", name);
	}
	FinishInit(a_min, a_max);
}

template <typename T>
void DynamicSettings::LiveSetting<T>::FinishInit(T a_min, T a_max)
{
	initial = liveValue ? *liveValue : GetIniValue();
	// Widen the range so an already-customized INI value is never clamped away.
	max = initial > a_max ? initial : a_max;
	min = initial < a_min ? initial : a_min;
}

template <typename T>
T DynamicSettings::LiveSetting<T>::GetIniValue() const
{
	if (setting) {
		if constexpr (std::is_same_v<T, float>) {
			if (setting->GetType() == RE::Setting::Type::kFloat)
				return setting->GetFloat();
		} else if constexpr (std::is_same_v<T, bool>) {
			if (setting->GetType() == RE::Setting::Type::kBool)
				return setting->GetBool();
		} else {
			if (setting->GetType() == RE::Setting::Type::kInteger)
				return static_cast<T>(setting->GetInteger());
			if (setting->GetType() == RE::Setting::Type::kUnsignedInteger)
				return static_cast<T>(setting->GetUnsignedInteger());
		}
	}
	logger::warn("[DynamicSettings] setting {} not found or wrong type; defaulting to 0", name);
	return T{};
}

template <typename T>
void DynamicSettings::LiveSetting<T>::SyncSettingObject() const
{
	if (!setting || !liveValue)
		return;
	if constexpr (std::is_same_v<T, float>)
		setting->data.f = *liveValue;
	else if constexpr (std::is_same_v<T, bool>)
		setting->data.b = *liveValue;
	else
		setting->data.i = *liveValue;
}

template <typename T>
void DynamicSettings::LiveSetting<T>::WriteSetting() const
{
	if (!setting) {
		logger::warn("[DynamicSettings] cannot write {}: setting not found", name);
		return;
	}
	if (liveValue) {
		if constexpr (std::is_same_v<T, float>)
			setting->SetFloat(*liveValue);
		else if constexpr (std::is_same_v<T, bool>)
			setting->SetBool(*liveValue);
		else if (setting->GetType() == RE::Setting::Type::kUnsignedInteger)
			setting->SetUnsignedInteger(static_cast<std::uint32_t>(std::max(*liveValue, 0)));
		else
			setting->SetInteger(*liveValue);
	}
	// Prefs collection owns user-facing settings (SkyrimPrefs.ini); fall back to
	// the base collection (Skyrim.ini) for settings it does not manage.
	if (!RE::INIPrefSettingCollection::GetSingleton()->WriteSetting(setting))
		RE::INISettingCollection::GetSingleton()->WriteSetting(setting);
}

void DynamicSettings::DataLoaded()
{
	// Group headers (localized once; entries carry a copy).
	const std::string gShadows = T(TKEY("group_shadows"), "Shadows");
	const std::string gLOD = T(TKEY("group_lod"), "Object Fade & LOD");
	const std::string gTerrain = T(TKEY("group_terrain"), "Terrain & Snow");
	const std::string gTrees = T(TKEY("group_trees"), "Trees");
	const std::string gGrass = T(TKEY("group_grass"), "Grass");
	const std::string gLights = T(TKEY("group_lights"), "Lights");
	const std::string gMaterial = T(TKEY("group_material_fades"), "Material Fades");
	const std::string gDecals = T(TKEY("group_decals"), "Decals");
	const std::string gWater = T(TKEY("group_water"), "Water");
	const std::string gSky = T(TKEY("group_sky"), "Sky & Weather");
	const std::string gEffects = T(TKEY("group_effects"), "Effects & Post");
	groupOrder = { gShadows, gLOD, gTerrain, gTrees, gGrass, gLights, gMaterial, gDecals, gWater, gSky, gEffects };

	floatSettings.clear();
	intSettings.clear();
	boolSettings.clear();

	// ---- Shadows -------------------------------------------------------------
	// Address Library IDs (SE, AE) point at the engine's cached copies of these
	// settings -- the values the renderer actually reads each frame.
	floatSettings.emplace_back(gShadows, "fShadowDistance:Display", 0.0f, 10000.0f, 528314, 415263,
		T(TKEY("tooltip_shadow_distance"), "Default is 2500. Low is 2000. Medium is 2500. High is 4000. Ultra is 8000. Recommended is 4000."));
	floatSettings.emplace_back(gShadows, "fFirstSliceDistance:Display", 0.01f, 8000.0f, 513795, 391848,
		T(TKEY("tooltip_first_slice"), "Distance of the first shadow cascade split. Recommended is 2896."));
	// Read every frame by the sun-direction interpolator, so it applies instantly.
	floatSettings.emplace_back(gShadows, "fSunShadowUpdateTime:Display", 0.0f, 5.0f,
		T(TKEY("tooltip_sun_shadow_update_time"), "Seconds a sun-shadow transition takes once it starts. 0 makes the shadow jump instantly. Default is 1."));
	// The Setting object's value field (IDs verified on 1.5.97 / 1.6.1170) doubles as the
	// desired cascade count: ShadowCascadeExtension::EnforceCascadeCount applies it to the
	// live directional light every frame before shadowmap rendering, so the slider takes
	// effect instantly. The upper bound is what the engine allocated for at boot (4 with
	// the extension's patches, otherwise the value iNumSplits had at startup).
	intSettings.emplace_back(gShadows, "iNumSplits:Display", 1,
		static_cast<int>(ShadowCascadeExtension::RuntimeMaxCascades()), 513757, 391727,
		T(TKEY("tooltip_num_splits"), "Number of directional shadow cascades. Applies instantly. Default is 2; higher counts sharpen nearby shadows at the same shadowmap resolution and extend usable shadow distance, at the cost of extra shadowmap rendering."));
	// The renderer compares this against its current value each frame and recreates the
	// shadow-mask target itself when it changes, so the live write is safe.
	intSettings.emplace_back(gShadows, "iShadowMaskQuarter:Display", 1, 8,
		T(TKEY("tooltip_shadow_mask_quarter"), "Shadow mask resolution divider. Lower is sharper shadow filtering at higher cost; the engine rebuilds the target automatically on change. Default is 4."));

	shadowMapResolution = std::make_unique<LiveSetting<int>>(gShadows, "iShadowMapResolution:Display", -1, 16384, 528318, 415268,
		T(TKEY("tooltip_shadow_map_resolution"), "Directional shadow texture size. Applies instantly by recreating the shadowmaps. Higher is sharper at a memory and performance cost; recommended 2048-4096. -1 uses the boot resolution; values above 8192 are capped."));
	SetShadowMapResolution(shadowMapResolution->initial);

	// ---- Object fade & LOD ---------------------------------------------------
	floatSettings.emplace_back(gLOD, "fLODFadeOutMultObjects:LOD", 0.01f, 20.0f, 513144, 390868,
		T(TKEY("tooltip_lod_objects"), "Default is 5. Low is 2.5. Medium is 3.5. High is 4.5. Ultra is 15. [fences, signs, dirt cliffs, objects]"));
	floatSettings.emplace_back(gLOD, "fLODFadeOutMultObjects:LOD", 0.01f, 20.0f, 513147, 390871,
		T(TKEY("tooltip_lod_objects_2"), "Shared INI setting; the last one saved wins. [crops, shrubs, trees]"));
	floatSettings.emplace_back(gLOD, "fLODFadeOutMultItems:LOD", 0.01f, 20.0f, 513145, 390869,
		T(TKEY("tooltip_lod_items"), "Default is 3. Low is 1. Medium is 2.5. High is 7.5. Ultra is 15."));
	floatSettings.emplace_back(gLOD, "fLODFadeOutMultActors:LOD", 0.01f, 20.0f, 513146, 390870,
		T(TKEY("tooltip_lod_actors"), "Default is 6. Low is 2.5. Medium is 3. High is 6. Ultra is 15."));
	floatSettings.emplace_back(gLOD, "fLODFadeOutMultSkyCell:LOD", 0.001f, 1.0f, 513152, 390876,
		T(TKEY("tooltip_lod_skycell"), "Default is 1."));
	// Cached by the mesh-LOD fade cacher into single render globals (traced + id-verified
	// on 1.5.97 / 1.6.1170); the fade math reads the copies, so these apply live.
	floatSettings.emplace_back(gLOD, "fMeshLODFadeBoundDefault:Display", 32.0f, 1024.0f, 513158, 390882,
		T(TKEY("tooltip_mesh_lod_fade_bound"), "Mesh LOD fade bound. Lower values keep more detail on distant models. Default is 256."));
	floatSettings.emplace_back(gLOD, "fMeshLODFadePercentDefault:Display", 0.1f, 5.0f, 513159, 390883,
		T(TKEY("tooltip_mesh_lod_fade_percent"), "Mesh LOD fade percent. Higher values keep more detail on distant models. Default is 1.2."));
	floatSettings.emplace_back(gLOD, "fDistanceMultiplier:LOD", 0.5f, 3.0f, 513160, 390884,
		T(TKEY("tooltip_distance_multiplier"), "Multiplies many LOD fade distances at once. Default is 1."));
	// Registered by the engine without a section suffix; lives under [MAIN] in SkyrimPrefs.ini.
	// Read per frame by the fade-node distance math.
	floatSettings.emplace_back(gLOD, "fSkyCellRefFadeDistance", 10000.0f, 600000.0f,
		T(TKEY("tooltip_skycell_ref_fade"), "Draw distance for neverfade objects (mountain peaks, city silhouettes). Default is 150000."));

	// ---- Terrain & snow ------------------------------------------------------
	floatSettings.emplace_back(gTerrain, "fBlockLevel0Distance:TerrainManager", 15000.0f, 40000.0f, 508313, 379925,
		T(TKEY("tooltip_block_level0"), "Default is 20480. Low is 15000. Medium is 20480. High is 25000. Ultra is 35000."));
	floatSettings.emplace_back(gTerrain, "fBlockLevel1Distance:TerrainManager", 25000.0f, 80000.0f, 508315, 379928,
		T(TKEY("tooltip_block_level1"), "Default is 32768. Low is 25000. Medium is 32768. High is 40000. Ultra is 70000."));
	floatSettings.emplace_back(gTerrain, "fBlockMaximumDistance:TerrainManager", 12500.0f, 270000.0f, 508317, 379931,
		T(TKEY("tooltip_block_maximum"), "Default is 100000. Low is 75000. Medium is 100000. High is 150000. Ultra is 250000."));
	floatSettings.emplace_back(gTerrain, "fSplitDistanceMult:TerrainManager", 0.5f, 4.0f, 516185, 402336,
		T(TKEY("tooltip_split_distance_mult"), "Distance multiplier for landscape LOD levels. Default is 1.5."));
	floatSettings.emplace_back(gTerrain, "fLODSnowThresholdAngle:Terrain", 0.0f, 180.0f,
		T(TKEY("tooltip_lod_snow_threshold"), "Slope angle below which distant terrain is drawn snow-covered. Default is 100. Applies to newly built LOD blocks."));
	floatSettings.emplace_back(gTerrain, "fHDLODSnowThresholdAngle:Terrain", 0.0f, 180.0f,
		T(TKEY("tooltip_hdlod_snow_threshold"), "Slope angle for snow on high-detail LOD terrain. Default is 87. Applies to newly built LOD blocks."));
	floatSettings.emplace_back(gTerrain, "fLandTextureTilingMult:Landscape", 0.5f, 10.0f,
		T(TKEY("tooltip_land_texture_tiling"), "Landscape texture tiling multiplier. Default is 3. Applies to newly loaded cells."));
	floatSettings.emplace_back(gTerrain, "fProjectedUVDiffuseNormalTilingScale:Display", 0.05f, 5.0f,
		T(TKEY("tooltip_projected_uv_diffuse"), "Tiling scale of the projected snow/moss diffuse normals. Default is 0.5. Applies instantly."));
	floatSettings.emplace_back(gTerrain, "fProjectedUVNormalDetailTilingScale:Display", 0.05f, 5.0f,
		T(TKEY("tooltip_projected_uv_detail"), "Tiling scale of the projected snow/moss detail normals. Default is 1.2. Applies instantly."));
	boolSettings.emplace_back(gTerrain, "bDrawLandShadows:Display", false, true,
		T(TKEY("tooltip_draw_land_shadows"), "Terrain casts shadows. Default is off. Applies to newly loaded cells."));

	// ---- Trees ---------------------------------------------------------------
	floatSettings.emplace_back(gTrees, "fTreeLoadDistance:TerrainManager", 12500.0f, 80000.0f, 508319, 379934,
		T(TKEY("tooltip_tree_load"), "Default is 25000. Low is 12500. Medium is 25000. High is 40000. Ultra is 75000."));
	// Cached into single render globals by the mesh-LOD cacher (see above); live.
	floatSettings.emplace_back(gTrees, "fMeshLODLevel1FadeTreeDistance:Display", 500.0f, 20000.0f, 527619, 414547,
		T(TKEY("tooltip_tree_fade_l1"), "Primary tree mesh LOD fade distance. Default is 2844."));
	floatSettings.emplace_back(gTrees, "fMeshLODLevel2FadeTreeDistance:Display", 500.0f, 20000.0f, 527625, 414554,
		T(TKEY("tooltip_tree_fade_l2"), "Secondary tree mesh LOD fade distance. Default is 2048."));
	floatSettings.emplace_back(gTrees, "fUpdateBudget:Trees", 0.0f, 10.0f,
		T(TKEY("tooltip_tree_update_budget"), "Milliseconds budgeted for tree animation per frame. 0 freezes tree animation. Default is 1.5."));
	// Cached by the engine's INI cacher into leaf-animation globals (traced +
	// id-verified on 1.5.97 / 1.6.1170); binding the copies is live.
	floatSettings.emplace_back(gTrees, "fLeafAnimDampenDistStart:Display", 0.0f, 20000.0f, 513234, 390974,
		T(TKEY("tooltip_leaf_dampen_start"), "Distance where leaf animation starts damping down. Default is 3600."));
	floatSettings.emplace_back(gTrees, "fLeafAnimDampenDistEnd:Display", 0.0f, 20000.0f, 513235, 390975,
		T(TKEY("tooltip_leaf_dampen_end"), "Distance where leaf animation is fully damped. Default is 4600."));
	intSettings.emplace_back(gTrees, "uiMaxSkinnedTreesToRender:Trees", 1, 500,
		T(TKEY("tooltip_max_skinned_trees"), "Maximum fully animated (skinned) trees rendered at once. Default is 40."));
	boolSettings.emplace_back(gTrees, "bRenderSkinnedTrees:Trees", false, true,
		T(TKEY("tooltip_render_skinned_trees"), "Render close trees as animated skinned meshes. Default is on."));
	boolSettings.emplace_back(gTrees, "bTreesReceiveShadows:Display", false, true,
		T(TKEY("tooltip_trees_receive_shadows"), "Trees receive shadows on themselves. Default is on."));

	// ---- Grass ---------------------------------------------------------------
	floatSettings.emplace_back(gGrass, "fGrassStartFadeDistance:Grass", 0.0f, 20000.0f, 527758, 414681,
		T(TKEY("tooltip_grass_fade"), "Default is 3500. Low is 0. Medium is 3000. High is 5000. Ultra is 7000."));
	// Binds the engine's live fade-length global (SetGrassFade's end-start result), which
	// equals fGrassFadeRange 1:1 unless start+range exceeds the grass cell-extent cap.
	// Traced + id-verified on both 1.5.97 and 1.6.1170 (same consumer as the start-fade
	// global the original mod already exposed).
	floatSettings.emplace_back(gGrass, "fGrassFadeRange:Grass", 0.0f, 20000.0f, 527759, 414682,
		T(TKEY("tooltip_grass_fade_range"), "Length of the fade band past the grass fade start distance. Default is 3000. Applies instantly; clamped by the loaded grass cell extent."));
	// The grass manager ctor copies these into live wind globals the grass renderer reads
	// per frame (traced + id-verified on 1.5.97 / 1.6.1170).
	floatSettings.emplace_back(gGrass, "fGrassWindMagnitudeMin:Grass", 0.0f, 200.0f, 527803, 414754,
		T(TKEY("tooltip_grass_wind_min"), "Minimum wind strength on grass. 0 with max 0 freezes grass. Default is 5."));
	floatSettings.emplace_back(gGrass, "fGrassWindMagnitudeMax:Grass", 0.0f, 400.0f, 527804, 414755,
		T(TKEY("tooltip_grass_wind_max"), "Maximum wind strength on grass. Default is 125."));
	floatSettings.emplace_back(gGrass, "fTexturePctThreshold:Grass", 0.0f, 0.2f,
		T(TKEY("tooltip_texture_pct_threshold"), "Grass texture coverage threshold: 0 is full grass, 0.2 removes it. Applies to newly streamed cells. Default is 0."));
	// iMinGrassSize is a Type-A setting: the grass system reads the static Setting
	// object's value field directly (verified against the AE address library --
	// id 359422 resolves to that exact field), so the live write takes effect the
	// next time a cell streams its grass in. Changes are not retroactive on cells
	// already loaded around the player.
	intSettings.emplace_back(gGrass, "iMinGrassSize:Grass", 1, 400, 501114, 359422,
		T(TKEY("tooltip_min_grass_size"), "Default is 20; raising it to 40+ thins dense grass for a large performance gain. Only affects cells loaded after the change."));
	intSettings.emplace_back(gGrass, "iMaxGrassTypesPerTexure:Grass", 1, 15,
		T(TKEY("tooltip_max_grass_types"), "Grass variety per landscape texture. Higher helps grass mods (7 recommended with overhauls) at a small cost. Applies to newly streamed cells. Default is 2."));
	// The engine's INI cacher copies this into a render-state byte the grass shadow
	// pass reads (traced + id-verified on 1.5.97 / 1.6.1170); binding the copy is live.
	boolSettings.emplace_back(gGrass, "bShadowsOnGrass:Display", false, true, 513205, 390934,
		T(TKEY("tooltip_shadows_on_grass"), "Grass receives shadows. Default is on."));

	// ---- Lights --------------------------------------------------------------
	floatSettings.emplace_back(gLights, "fLightLODRange:Display", 100.0f, 50000.0f,
		T(TKEY("tooltip_light_lod_range"), "Length of the fade band past the light fade start distance (Light Fade slider / LightLimitFix). Default is 500; 50000 removes visible light pop. Applies instantly."));

	// ---- Material fades (BSLightingShaderProperty) ---------------------------
	// The engine copies these seven into per-frame render globals at init
	// (BSLightingShaderProperty::InitINISettings); the entries bind the copies
	// (traced + id-verified on 1.5.97 / 1.6.1170) so they apply instantly.
	floatSettings.emplace_back(gMaterial, "fSpecularLODFadeStart:LightingShader", 0.0f, 1.0f, 513302, 391064,
		T(TKEY("tooltip_specular_fade_start"), "Screen-size ratio where specular highlights start fading. Default is 0.09."));
	floatSettings.emplace_back(gMaterial, "fSpecularLODFadeEnd:LightingShader", 0.0f, 1.0f, 513303, 391065,
		T(TKEY("tooltip_specular_fade_end"), "Screen-size ratio where specular highlights finish fading. Default is 0.10."));
	floatSettings.emplace_back(gMaterial, "fEnvmapLODFadeStart:LightingShader", 0.0f, 1.0f, 513304, 391066,
		T(TKEY("tooltip_envmap_fade_start"), "Screen-size ratio where environment-map reflections (armor shine) start fading. Default is 0.09."));
	floatSettings.emplace_back(gMaterial, "fEnvmapLODFadeEnd:LightingShader", 0.0f, 1.0f, 513305, 391067,
		T(TKEY("tooltip_envmap_fade_end"), "Screen-size ratio where environment-map reflections finish fading. Default is 0.10."));
	floatSettings.emplace_back(gMaterial, "fDecalLODFadeStart:LightingShader", 0.0f, 2.0f, 513306, 391068,
		T(TKEY("tooltip_decal_fade_start"), "Screen-size ratio where decals start fading. Raising it keeps decals visible farther. Default is 0.05."));
	floatSettings.emplace_back(gMaterial, "fDecalLODFadeEnd:LightingShader", 0.0f, 2.0f, 513307, 391069,
		T(TKEY("tooltip_decal_fade_end"), "Screen-size ratio where decals finish fading. Default is 0.06."));
	floatSettings.emplace_back(gMaterial, "fEyeEnvmapLODEnd:LightingShader", 0.0f, 1.0f, 513308, 391070,
		T(TKEY("tooltip_eye_envmap_end"), "Screen-size ratio where eye reflections stop rendering. Default is 0.05."));
	floatSettings.emplace_back(gMaterial, "fRefractionLODFadeStart:LightingShader", 0.0f, 1.0f,
		T(TKEY("tooltip_refraction_fade_start"), "Screen-size ratio where refraction effects start fading. Default is 0.025. May only apply to newly loaded objects."));
	floatSettings.emplace_back(gMaterial, "fRefractionLODFadeEnd:LightingShader", 0.0f, 1.0f,
		T(TKEY("tooltip_refraction_fade_end"), "Screen-size ratio where refraction effects finish fading. Default is 0.03. May only apply to newly loaded objects."));

	// ---- Decals --------------------------------------------------------------
	floatSettings.emplace_back(gDecals, "fDecalLifetime:Display", 1.0f, 300.0f,
		T(TKEY("tooltip_decal_lifetime"), "Seconds temporary decals stay visible. Applies to newly created decals. Default is 30."));
	intSettings.emplace_back(gDecals, "iMaxDecalsPerFrame:Display", 0, 1000,
		T(TKEY("tooltip_max_decals_per_frame"), "Maximum decals displayed per frame. Default is 100."));
	intSettings.emplace_back(gDecals, "iMaxSkinDecalsPerFrame:Display", 0, 100,
		T(TKEY("tooltip_max_skin_decals_per_frame"), "Maximum skin (blood) decals displayed per frame. Default is 25."));
	intSettings.emplace_back(gDecals, "uMaxSkinDecals:Decals", 0, 500,
		T(TKEY("tooltip_max_skin_decals"), "Maximum total skin decals. Default is 100."));

	// ---- Water ---------------------------------------------------------------
	floatSettings.emplace_back(gWater, "fWadingWaterQuadSize:Water", 256.0f, 8192.0f,
		T(TKEY("tooltip_wading_quad_size"), "Size of the displacement patch created when wading. Applies to new ripples. Default is 2048."));
	boolSettings.emplace_back(gWater, "bUseWaterDisplacements:Water", false, true,
		T(TKEY("tooltip_water_displacements"), "Ripples and wakes when actors move through water. Default is on."));
	boolSettings.emplace_back(gWater, "bUseWaterReflections:Water", false, true,
		T(TKEY("tooltip_water_reflections"), "Water surface reflections. Default is on."));

	// ---- Sky & weather -------------------------------------------------------
	floatSettings.emplace_back(gSky, "fSunBaseSize:Weather", 0.0f, 2000.0f,
		T(TKEY("tooltip_sun_base_size"), "Size of the sun disc. 0 removes the sun (daylight remains). Default is 425. Applies instantly."));
	floatSettings.emplace_back(gSky, "fSunGlareSize:Weather", 0.0f, 2000.0f,
		T(TKEY("tooltip_sun_glare_size"), "Size of the sun glare halo. Default is 600. Applies instantly."));
	boolSettings.emplace_back(gSky, "bPrecipitation:Weather", false, true,
		T(TKEY("tooltip_precipitation"), "Rain and snow. Default is on. Applies on the next weather change."));
	// The precipitation object ctor copies this into a render global the occlusion-map
	// toggle reads (traced + id-verified on 1.5.97 / 1.6.1170); binding the copy is live.
	boolSettings.emplace_back(gSky, "bUsePrecipitationOcclusion:Display", false, true, 502538, 370126,
		T(TKEY("tooltip_precipitation_occlusion"), "Keeps rain and snow from falling through roofs. Default is on."));

	// ---- Effects & post ------------------------------------------------------
	floatSettings.emplace_back(gEffects, "fGamma:Display", 0.3f, 2.0f,
		T(TKEY("tooltip_gamma"), "Display brightness (the in-game Brightness slider). Default is 1.0. Applies instantly."));
	// Read per frame by the particle update job, so the cap applies immediately.
	intSettings.emplace_back(gEffects, "iMaxDesired:Particles", 0, 4000,
		T(TKEY("tooltip_max_desired_particles"), "Particle budget for smoke, sparks, and weather effects. Default is 750."));
	// The console ToggleLensFlare command pokes this same Setting, confirming the value
	// field is what the render path reads. Note the engine registers the section as
	// "ImageSpace" even though the INI section is [Imagespace].
	boolSettings.emplace_back(gEffects, "bLensFlare:ImageSpace", false, true,
		T(TKEY("tooltip_lens_flare"), "Lens flare effect. Default is on. Applies instantly."));
	boolSettings.emplace_back(gEffects, "bDoRadialBlur:Imagespace", false, true,
		T(TKEY("tooltip_radial_blur"), "Radial blur on shouts, staggers, and hits. Disable for cleaner screenshots. Default is on."));
}

void DynamicSettings::SetShadowMapResolution(int a_value)
{
	if (auto it = std::ranges::find(ShadowMapResolutions, a_value); it != ShadowMapResolutions.end()) {
		shadowMapResolutionIndex = static_cast<int>(std::distance(ShadowMapResolutions.begin(), it));
	} else {
		shadowMapResolutionIndex = static_cast<int>(ShadowMapResolutions.size()) - 1;
		a_value = -1;
	}
	// Hand the request to ShadowResolution instead of writing the engine's cached copy
	// here: it recreates the textures at the frame boundary, then updates both cached
	// copies and the renderer's stored target descs to the concrete resolved size — so
	// the live global never briefly holds -1 or a size the textures don't have yet.
	ShadowResolution::Request(a_value);
}

void DynamicSettings::DrawGroup(const std::string& a_group)
{
	for (auto& setting : floatSettings) {
		if (setting.group != a_group || !setting.liveValue)
			continue;
		if (ImGui::SliderFloat(std::format("{}##{}", setting.name, setting.seId).c_str(), setting.liveValue, setting.min, setting.max))
			setting.SyncSettingObject();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", setting.tooltip.c_str());
			ImGui::Text(T(TKEY("at_load_format"), "At load: %.2f"), setting.initial);
		}
	}

	for (auto& setting : intSettings) {
		if (setting.group != a_group || !setting.liveValue)
			continue;
		if (ImGui::SliderInt(std::format("{}##{}", setting.name, setting.seId).c_str(), setting.liveValue, setting.min, setting.max))
			setting.SyncSettingObject();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", setting.tooltip.c_str());
			ImGui::Text(T(TKEY("at_load_int_format"), "At load: %d"), setting.initial);
		}
	}

	for (auto& setting : boolSettings) {
		if (setting.group != a_group || !setting.liveValue)
			continue;
		if (ImGui::Checkbox(std::format("{}##{}", setting.name, setting.seId).c_str(), setting.liveValue))
			setting.SyncSettingObject();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", setting.tooltip.c_str());
			ImGui::Text("%s", setting.initial ? T(TKEY("at_load_on"), "At load: on") : T(TKEY("at_load_off"), "At load: off"));
		}
	}
}

void DynamicSettings::DrawSettings()
{
	if (floatSettings.empty() || !shadowMapResolution) {
		ImGui::TextDisabled("%s", T(TKEY("not_initialized"), "Engine settings are not resolved until the game data has loaded."));
		return;
	}

	for (size_t i = 0; i < groupOrder.size(); ++i) {
		const auto& group = groupOrder[i];
		ImGui::SeparatorText(group.c_str());
		DrawGroup(group);

		// The shadow map resolution combo belongs to the first (Shadows) group.
		if (i == 0) {
			if (ImGui::BeginCombo(shadowMapResolution->name.c_str(), std::to_string(ShadowMapResolutions[shadowMapResolutionIndex]).c_str())) {
				for (int j = 0; j < static_cast<int>(ShadowMapResolutions.size()); ++j) {
					const bool isSelected = (shadowMapResolutionIndex == j);
					if (ImGui::Selectable(std::to_string(ShadowMapResolutions[j]).c_str(), isSelected))
						SetShadowMapResolution(ShadowMapResolutions[j]);
					if (isSelected)
						ImGui::SetItemDefaultFocus();
				}
				ImGui::EndCombo();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", shadowMapResolution->tooltip.c_str());
				ImGui::Text(T(TKEY("at_load_int_format"), "At load: %d"), shadowMapResolution->initial);
			}
		}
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
	for (const auto& setting : boolSettings)
		setting.WriteSetting();
	shadowMapResolution->WriteSetting();
	logger::info("[DynamicSettings] wrote {} settings to the INI collections",
		floatSettings.size() + intSettings.size() + boolSettings.size() + 1);
}

void DynamicSettings::RestoreInitial()
{
	for (auto& setting : floatSettings)
		setting.RestoreInitial();
	for (auto& setting : intSettings)
		setting.RestoreInitial();
	for (auto& setting : boolSettings)
		setting.RestoreInitial();
	SetShadowMapResolution(shadowMapResolution->initial);
}

#undef I18N_KEY_PREFIX
