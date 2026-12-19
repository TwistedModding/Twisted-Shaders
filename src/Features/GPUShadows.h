#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

#include "Features/GPUShadows/SceneRegistry.h"

#include <atomic>
#include <functional>

/**
 * @brief Draws the game's shadow maps from a copy of the scene that lives on the GPU.
 *
 * The cull of every light that casts shadows hands its objects to the scene registry, which takes those it knows; the
 * engine neither walks their subtrees nor builds render passes for them. When one of the light's maps is drawn, compute
 * shaders pick the casters and triangles inside it and one indirect draw per batch renders them. What the registry does
 * not take is drawn by the engine into the same map.
 */
struct GPUShadows : Feature
{
	std::string GetName() override { return "GPU Shadows"; }
	std::string GetShortName() override { return "GPUShadows"; }
	std::string GetDisplayName() override { return T("feature.gpu_shadows.name", "GPU Shadows"); }
	std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	/** @brief Starts loaded even while in beta, so its setting can be toggled without a restart. */
	bool IsDisabledByDefault() const override { return false; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	struct Settings
	{
		bool Enabled = true;
	} settings;

	void LoadSettings(json& a_json) override;
	void SaveSettings(json& a_json) override;
	void RestoreDefaultSettings() override;
	void DrawSettings() override;
	bool HasDebugSection() const override { return true; }
	void DrawDebugSection() override;
	/** @brief The last frame's counts, for the devbench inspect tool. Render thread. */
	json GetStatistics() const;

	void SetupResources() override;
	void ClearShaderCache() override;
	const char* GetUnavailableMessage() const override { return conflictMessage.empty() ? nullptr : conflictMessage.c_str(); }
	/** @brief Installs the cull, lifetime and shadow map hooks, unless another plugin manages the shadow maps. */
	void PostPostLoad() override;

	/** @brief Which casters DrawShadowMap draws into a local light's maps. */
	enum class Layers
	{
		kAll,
		kStillFirst,  ///< The still ones, then a callback while the map holds nothing else, then the moving ones
		kMoving       ///< Only those that move, for a caller that has the still ones
	};

	/**
	 * @brief A number that stays the same while a light's still casters and their places do.
	 * @return Nothing when this feature does not draw the light this frame or finds no still casters.
	 */
	std::optional<uint64_t> GetStillKey(const RE::BSShadowLight& a_light) const;
	/** @brief Sets what is drawn for local lights until the next call. @param a_stillDrawn Runs with the shadow map still bound. */
	void SetLayers(Layers a_layers, std::function<void()> a_stillDrawn = {});

	bool WantsPostShadowMapsHook() const override { return true; }
	void PostShadowMaps() override;

private:
	struct Hooks;

	using Descriptor = RE::BSShadowLight::ShadowmapDescriptor;

	bool ShouldRun() const;
	void CompileShaders();
	/** @brief Opens the registry to the cull of a light that follows. @return False when the engine's path draws the light. */
	bool BeginCull(RE::BSShadowLight& a_light);
	/** @brief Opens it again for the second half of the sun's cull. @return False when BeginCull left the light to the engine. */
	bool ResumeCull(RE::BSShadowLight& a_light);
	void EndCull(RE::BSShadowLight& a_light);
	/** @brief True for a cull process working for the light the registry is open to. Any thread. */
	bool IsTakenCull(const RE::NiCullingProcess& a_process) const;
	/** @brief Draws the taken casters into the bound map if it belongs to a light of this frame. */
	void DrawShadowMap(const RE::BSShaderAccumulator* a_accumulator, uint32_t a_flags);
	void DrawCasters(const ShadowScene::SceneRegistry::View& a_view, RE::BSShadowLight& a_light, const Descriptor& a_map, bool a_volumetric);
	void DrawBatches(const ShadowScene::ViewCasters& a_casters, ShadowScene::Projection a_projection, ShadowScene::CasterSet a_set);

	ShadowScene::SceneRegistry registry;
	ShadowScene::CasterRenderer renderer;
	ShadowScene::ViewCasters someCasters;  // a view's, without those the map being drawn leaves out
	Layers layers = Layers::kAll;
	std::function<void()> stillDrawn;
	std::string conflictMessage;
	bool takesLocalLights = true;

	// Set while the registry knows objects, whose destruction it then has to hear about
	std::atomic<bool> tracking = false;
	// A taken light while its cull runs
	std::atomic<RE::BSShadowLight*> cullLight = nullptr;
	// Taken in frame openFrame, from their culls until the maps are drawn. The game may have freed them by the next
	// frame, and counts no reference to the sun's light, so holding one here would delete it.
	std::vector<RE::BSShadowLight*> lights;
	bool frameOpen = false;
	uint32_t openFrame = 0;
	bool uploaded = false;
	// A graphics resource could not be made; cleared when the shaders are compiled again
	bool failed = false;
};
