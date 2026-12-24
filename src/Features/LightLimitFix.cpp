#include "LightLimitFix.h"
#include "CSEditor/EditorWindow.h"
#include "Deferred.h"
#include "Effects11.h"
#include "GPUShadows.h"
#include "LightLimitFix/Common.h"
#include "LightLimitFix/LightAttach.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "Utils/ColorSpace.h"

#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Shadercache.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/Logging.h"
#include "Utils/VersionedRelocation.h"

#include <bit>
#include <numbers>

#define I18N_KEY_PREFIX "feature.light_limit_fix."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LightLimitFix::Settings,
	EnableParticleLights,
	EnableParticleLightsCulling,
	EnableLightsVisualisation,
	LightsVisualisationMode,
	EnableLocalShadows,
	LocalShadowSlots,
	LocalShadowResolution,
	LocalShadowSamples,
	LocalShadowFilterScale,
	ShadowNormalOffset,
	EnableGPULighting,
	SkipRedundantLightAttach,
	SkipSurfaceLightLists,
	LocalShadowMemory,
	LocalShadowStillMemory,
	LocalShadowUpdates)

namespace
{
	eastl::unique_ptr<Buffer> MakeStructuredBuffer(uint32_t a_stride, uint32_t a_count, bool a_writable, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (a_writable ? D3D11_BIND_UNORDERED_ACCESS : 0);
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = a_stride;
		desc.ByteWidth = a_stride * a_count;
		auto buffer = eastl::make_unique<Buffer>(desc, nullptr, a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.NumElements = a_count;
		buffer->CreateSRV(srvDesc);
		if (a_writable) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_UNKNOWN;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = a_count;
			buffer->CreateUAV(uavDesc);
		}
		return buffer;
	}

	/** @brief Uploads a run of elements of a_data into the same place of a default usage buffer. */
	template <class T>
	void UploadElements(const Buffer& a_buffer, const T* a_data, uint32_t a_first, uint32_t a_count)
	{
		if (!a_count)
			return;
		const D3D11_BOX box{ static_cast<UINT>(a_first * sizeof(T)), 0, 0, static_cast<UINT>((a_first + a_count) * sizeof(T)), 1, 1 };
		globals::d3d::context->UpdateSubresource(a_buffer.resource.get(), 0, &box, a_data + a_first, 0, 0);
	}
}

/** @brief Returns the index of the largest option not above a_value, or 0 when every option is above it. Options must be ascending. */
template <size_t N>
static int FindOptionIndex(const std::array<uint32_t, N>& a_options, uint32_t a_value)
{
	int index = 0;
	for (int i = 1; i < static_cast<int>(N); i++) {
		if (a_value >= a_options[i])
			index = i;
	}
	return index;
}

void LightLimitFix::DrawLocalShadowSettings()
{
	ImGui::SeparatorText(T(TKEY("local_shadows"), "Local Light Shadows"));

	ImGui::Checkbox(T(TKEY("enable_local_shadows"), "(Experimental) Enable Local Light Shadows"), &settings.EnableLocalShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_local_shadows_tooltip"),
							  "Keeps the shadow maps of shadow-casting point and spot lights in an atlas, so far more than four lights can cast shadows at once.\n"
							  "A map is only rendered again when its light, a character near it or anything else in it moves. Focus shadows on the player from spot lights are not drawn while this is on."));
	}

	if (settings.EnableLocalShadows && !localShadowHooksInstalled)
		ImGui::TextColored(globals::menu->GetTheme().StatusPalette.RestartNeeded, "%s", T(TKEY("local_shadows_restart_to_enable"), "Requires restart to enable Local Light Shadows."));

	if (settings.EnableLocalShadows) {
		if (localShadowHooksInstalled && !localShadowsManageable)
			Util::Text::WrappedWarning("%s", T(TKEY("local_shadows_limited"), "SPS Texture Streaming or Faster Shadows handles the game's own shadow maps, so each frame can only renew as many maps as the game renders itself."));

		ImGui::SliderInt(T(TKEY("local_shadow_slots"), "Shadow-Casting Lights"), (int*)&settings.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_slots_tooltip"), "The most lights that can hold a shadow map at the same time."));
		}

		{
			Util::DisableGuard limited(localShadowHooksInstalled && !localShadowsManageable);
			ImGui::SliderInt(T(TKEY("local_shadow_updates"), "Shadow Map Updates per Frame"), (int*)&settings.LocalShadowUpdates, 1, MAX_LOCAL_SHADOW_UPDATES, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("local_shadow_updates_tooltip"), "The most shadow maps rendered in one frame. Lights with movement near them go first. Higher values keep more moving shadows smooth at a higher cost in busy scenes."));
			}
		}

		// Dragging would recreate the atlas at every step
		const auto holdWhileEditing = [this] {
			if (ImGui::IsItemDeactivatedAfterEdit())
				localShadowMemoryEditing = false;
			else if (ImGui::IsItemActive())
				localShadowMemoryEditing = true;
		};
		ImGui::SliderInt(T(TKEY("local_shadow_memory"), "Shadow Map Memory"), (int*)&settings.LocalShadowMemory, MIN_LOCAL_SHADOW_MEMORY, MAX_LOCAL_SHADOW_MEMORY, T(TKEY("megabytes_format"), "%d MB"), ImGuiSliderFlags_AlwaysClamp);
		holdWhileEditing();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_memory_tooltip"), "Video memory for the shadow maps. Lights that cover less of the screen get smaller maps that look just as sharp. When the memory still runs out, every map is made smaller, which the Debug section shows."));
		}

		{
			Util::DisableGuard limited(localShadowHooksInstalled && !(localShadowsManageable && globals::features::gpuShadows.loaded));
			ImGui::SliderInt(T(TKEY("local_shadow_still_memory"), "Still Shadow Memory"), (int*)&settings.LocalShadowStillMemory, 0, MAX_LOCAL_SHADOW_STILL_MEMORY, T(TKEY("megabytes_format"), "%d MB"), ImGuiSliderFlags_AlwaysClamp);
			holdWhileEditing();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("local_shadow_still_memory_tooltip"), "Extra video memory that keeps the shadows of objects that stay put, so lights with movement near them only draw what moves. The shadows look the same either way. Needs GPU Shadows. 0 turns this off."));
			}
		}

		const char* resolutionOptions[] = { T(TKEY("local_shadow_resolution_match_game"), "Match Game"), "512", "1024", "2048" };
		int resolutionIndex = settings.LocalShadowResolution == 0 ? 0 : 1 + FindOptionIndex(LOCAL_SHADOW_RESOLUTION_OPTIONS, settings.LocalShadowResolution);
		if (ImGui::Combo(T(TKEY("local_shadow_resolution"), "Shadow Map Resolution"), &resolutionIndex, resolutionOptions, static_cast<int>(std::size(resolutionOptions))))
			settings.LocalShadowResolution = resolutionIndex == 0 ? 0u : LOCAL_SHADOW_RESOLUTION_OPTIONS[resolutionIndex - 1];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_resolution_tooltip"), "Resolution of the largest shadow maps. Match Game uses the shadow map resolution from the game INI, the same detail as the game's own shadow-casting lights. Lower values save video memory but soften shadows."));
		}

		static const char* sampleOptions[] = { "1", "4", "8" };
		int sampleIndex = FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples);
		if (ImGui::Combo(T(TKEY("local_shadow_samples"), "Shadow Filter Samples"), &sampleIndex, sampleOptions, static_cast<int>(std::size(sampleOptions))))
			settings.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[sampleIndex];
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_samples_tooltip"), "Filter taps per shadow lookup. More taps give softer edges at a higher cost per shadowed light."));
		}

		ImGui::SliderFloat(T(TKEY("local_shadow_filter_scale"), "Shadow Filter Scale"), &settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("local_shadow_filter_scale_tooltip"), "Scales the softening radius set by fPoissonRadiusScale in the game INI. 1.0 matches the game's own shadow-casting lights."));
		}
	}

	ImGui::Spacing();
}

void LightLimitFix::DrawShadowQualitySettings()
{
	ImGui::SeparatorText(T(TKEY("shadow_quality"), "Shadow Quality"));

	ImGui::SliderFloat(T(TKEY("shadow_normal_offset"), "Shadow Normal Offset"), &settings.ShadowNormalOffset, 0.0f, SHADOW_NORMAL_OFFSET_MAX, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shadow_normal_offset_tooltip"),
							  "Removes the striping and blocky triangles (shadow acne) on curved surfaces such as bodies, under the game's shadow-casting point and spot lights.\n"
							  "The shadow lookup is moved toward the light by as much as the surface's own slope needs, so the edges of shadows other objects cast stay in place. With this on, fShadowDirectionalBiasScale in the game INI can be set to 0.\n"
							  "0 turns it off. High values detach shadows and can leak light at edges."));
	}

	ImGui::Spacing();
}

void LightLimitFix::DrawLightAttachSettings()
{
	Util::DisableGuard disableUnsupported(!LightAttach::IsSupported());
	ImGui::Checkbox(T(TKEY("skip_redundant_light_attach"), "Skip Redundant Light Updates"), &settings.SkipRedundantLightAttach);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("skip_redundant_light_attach_tooltip"),
				"The game re-checks every dynamic light's nearby geometry each frame, which costs milliseconds in scenes with hundreds of lights. "
				"With this on, a light that has not moved or changed is only re-checked every 60 frames."));
	}
	ImGui::Checkbox(T(TKEY("skip_surface_light_lists"), "Skip Per-Object Light Lists"), &settings.SkipSurfaceLightLists);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("skip_surface_light_lists_tooltip"),
				"The game lists the lights near every object for its own shaders. With this on, objects other than characters, water and effects get no list, "
				"since their shaders find their lights on the GPU. Characters keep theirs, which stealth reads."));
	}
}

void LightLimitFix::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable_gpu_lighting"), "GPU Lighting"), &settings.EnableGPULighting);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s",
			T(TKEY("enable_gpu_lighting_tooltip"),
				"Turns the two light update settings below and Local Light Shadows on or off together, to compare performance without a restart. "
				"Off, the game does its own light updates and shadows up to four lights at a time. GPU Shadows has its own switch."));
	}

	ImGui::Checkbox(T(TKEY("enable_particle_lights"), "Enable Particle Lights"), &settings.EnableParticleLights);

	ImGui::Spacing();

	{
		Util::DisableGuard off(!settings.EnableGPULighting);
		DrawLightAttachSettings();
	}

	ImGui::Spacing();

	DrawShadowQualitySettings();

	Util::DisableGuard off(!settings.EnableGPULighting);
	DrawLocalShadowSettings();
}

uint64_t LightLimitFix::GetLightBufferBytes() const
{
	return uint64_t{ lightCapacity } * (2 * sizeof(LightData) + sizeof(float4)) + uint64_t{ clusterCapacity } * (averageClusterLights * sizeof(uint32_t) + sizeof(LightGrid));
}

uint64_t LightLimitFix::GetLocalShadowAtlasBytes() const
{
	return (localShadowAtlas.Pages() + localShadowStillAtlas.Pages()) * GetLocalShadowPageBytes(localShadowCacheResolution, localShadowCacheFormat);
}

double LightLimitFix::GetLocalShadowReuse() const
{
	return localShadowStatUses ? std::clamp(1.0 - static_cast<double>(localShadowStatRenders) / static_cast<double>(localShadowStatUses), 0.0, 1.0) : 0.0;
}

json LightLimitFix::GetStatistics() const
{
	const auto& registered = lightRegistry.GetStatistics();
	const auto attach = LightAttach::GetStatistics();
	const auto place = [](const RE::NiPoint3& a_point) { return json::array({ a_point.x, a_point.y, a_point.z }); };
	auto casters = json::array();
	for (const auto& caster : localShadowCasters) {
		casters.push_back({ { "form", std::format("{:08X}", caster.flickerLighFormId) }, { "position", place(caster.position) }, { "rendered", place(caster.renderedPosition) }, { "radius", caster.radius }, { "flicker", caster.flickerAmplitude },
			{ "steadied", caster.pinned }, { "cached", caster.lastRenderedFrame != 0 }, { "size", caster.tile ? static_cast<uint32_t>(localShadowCacheResolution * caster.tile->Scale()) : 0 }, { "importance", caster.importance } });
	}
	return {
		{ "lights", { { "registered", registered.registered }, { "visible", clusterStatistics[kVisibleLights] }, { "particles", particleLightCount }, { "added", registered.added }, { "changed", registered.updated }, { "removed", registered.removed }, { "rejected", registered.rejected }, { "uploadedBytes", registered.uploaded * sizeof(LightData) } } },
		{ "clusters", { { "count", clusterSize[0] * clusterSize[1] * clusterSize[2] }, { "occupied", clusterStatistics[kOccupiedClusters] }, { "largest", clusterStatistics[kLargestCluster] }, { "indices", clusterStatistics[kIndices] }, { "indexCapacity", clusterCapacity * averageClusterLights }, { "overflowFrames", clusterOverflows }, { "rooms", roomsInUse }, { "bytes", GetLightBufferBytes() } } },
		{ "attach", { { "skippedLists", attach.skippedLists }, { "walks", attach.walks }, { "skippedWalks", attach.skippedWalks }, { "ms", attach.milliseconds } } },
		{ "shadows", { { "active", IsLocalShadowCacheActive() }, { "managed", IsLocalShadowsManaged() }, { "tracked", localShadowStatTracked }, { "cached", localShadowStatCached }, { "capacity", localShadowCacheSlots }, { "animated", localShadowStatAnimated }, { "rendered", localShadowStatRendered }, { "merged", localShadowStatMerged }, { "storedStill", localShadowStatStored }, { "stillPages", localShadowStillAtlas.Pages() }, { "stillOccupancy", localShadowStillAtlas.Occupancy() }, { "budget", localShadowBudget }, { "waiting", localShadowStatWaiting }, { "renders", localShadowStatRenders }, { "uses", localShadowStatUses }, { "changes", localShadowStatChanges }, { "uploadedBytes", localShadowStatUploaded * sizeof(LocalShadowData) }, { "pages", localShadowAtlas.Pages() }, { "pageSize", localShadowCacheResolution }, { "occupancy", localShadowAtlas.Occupancy() }, { "reduction", localShadowReduction }, { "bytes", localShadowCache ? GetLocalShadowAtlasBytes() : 0 }, { "casters", std::move(casters) } } }
	};
}

void LightLimitFix::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	auto shaderCache = globals::shaderCache;

	constexpr float kMegabyte = 1024.0f * 1024.0f;
	const auto& registered = lightRegistry.GetStatistics();
	const uint32_t listCapacity = clusterCapacity * averageClusterLights;
	ImGui::Text(T(TKEY("debug_lights"), "Lights: %u registered, %u in view, %u from particles"), registered.registered, clusterStatistics[kVisibleLights], particleLightCount);
	ImGui::Text(T(TKEY("debug_light_changes"), "This frame: %u added, %u changed, %u removed, %.1f KB uploaded"), registered.added, registered.updated, registered.removed, registered.uploaded * sizeof(LightData) / 1024.0f);
	const auto attach = LightAttach::GetStatistics();
	ImGui::Text(T(TKEY("debug_light_attach"), "Light attachment by the game: %.2f ms, %u lights checked, %u unchanged, %u list entries left out"), attach.milliseconds, attach.walks, attach.skippedWalks, attach.skippedLists);
	ImGui::Text(T(TKEY("debug_clusters"), "Clusters: %u of %u lit, at most %u lights in one"), clusterStatistics[kOccupiedClusters], clusterSize[0] * clusterSize[1] * clusterSize[2], clusterStatistics[kLargestCluster]);
	ImGui::Text(T(TKEY("debug_light_list"), "Light list: %u of %u entries, too short in %llu frames"), clusterStatistics[kIndices], listCapacity, clusterOverflows);
	ImGui::Text(T(TKEY("debug_light_limit"), "Lights dropped over the limit of %u: %u"), MAX_LIGHTS, registered.rejected);
	ImGui::Text(T(TKEY("debug_rooms"), "Rooms lights are restricted to: %u of %u"), roomsInUse, MAX_ROOMS);
	ImGui::Text(T(TKEY("debug_light_memory"), "Light buffers: %.1f MB"), GetLightBufferBytes() / kMegabyte);
	if (localShadowCache) {
		ImGui::Text(T(TKEY("debug_shadow_casters"), "Shadow casters: %u tracked, %u of %u cached, %u with movement"), localShadowStatTracked, localShadowStatCached, localShadowCacheSlots, localShadowStatAnimated);
		ImGui::Text(T(TKEY("debug_shadow_updates"), "Shadow maps this frame: %u of %u rendered, %u more due, %.1f KB of data uploaded"), localShadowStatRendered, localShadowBudget, localShadowStatWaiting, localShadowStatUploaded * sizeof(LocalShadowData) / 1024.0f);
		ImGui::Text(T(TKEY("debug_shadow_cache"), "Shadow cache: %.1f%% of maps reused, %llu rendered, %llu of them had changed"), 100.0 * GetLocalShadowReuse(), localShadowStatRenders, localShadowStatChanges);
		ImGui::Text(T(TKEY("debug_shadow_atlas"), "Shadow atlas: %u pages of %ux%u, %.0f MB, %.0f%% in use, map sides halved %.2f times to fit"), localShadowAtlas.Pages(), localShadowCacheResolution, localShadowCacheResolution,
			GetLocalShadowAtlasBytes() / kMegabyte, 100.0f * localShadowAtlas.Occupancy(), localShadowReduction);
		ImGui::Text(T(TKEY("debug_shadow_still"), "Still shadows: %u maps this frame drew only what moves, %llu stored, %.0f%% of %u pages in use"), localShadowStatMerged, localShadowStatStored, 100.0f * localShadowStillAtlas.Occupancy(), localShadowStillAtlas.Pages());
	}

	ImGui::Spacing();

	ImGui::Checkbox(T(TKEY("enable_lights_vis"), "Enable Lights Visualisation"), &settings.EnableLightsVisualisation);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_lights_vis_tooltip"), "Enables visualization of the light limit\n"));
	}

	{
		const char* comboOptions[] = {
			T(TKEY("lights_vis_mode_light_limit"), "Light Limit"),
			T(TKEY("lights_vis_mode_strict_lights"), "Strict Lights Count"),
			T(TKEY("lights_vis_mode_clustered_lights"), "Clustered Lights Count"),
			T(TKEY("lights_vis_mode_shadow_mask"), "Shadow Mask")
		};
		ImGui::Combo(T(TKEY("lights_vis_mode"), "Lights Visualisation Mode"), (int*)&settings.LightsVisualisationMode, comboOptions, 4);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("lights_vis_mode_tooltip"),
								  " - Visualise the light limit. Red when the \"strict\" light limit is reached (portal-strict lights).\n"
								  " - Visualise the number of strict lights.\n"
								  " - Visualise the number of clustered lights.\n"
								  " - Visualize the Shadow Mask.\n"));
		}
	}
	currentEnableLightsVisualisation = settings.EnableLightsVisualisation;
	if (previousEnableLightsVisualisation != currentEnableLightsVisualisation) {
		globals::state->SetDefines(settings.EnableLightsVisualisation ? "LLFDEBUG" : "");
		shaderCache->Clear(RE::BSShader::Type::Lighting);
		previousEnableLightsVisualisation = currentEnableLightsVisualisation;
	}
}

void LightLimitFix::DrawOverlay()
{
	if (!settings.EnableLightsVisualisation)
		return;
	const float pos = ThemeManager::Constants::OVERLAY_WINDOW_POSITION * Util::GetUIScale();
	ImGui::SetNextWindowPos(ImVec2(pos, pos), ImGuiCond_Always);
	ImGui::Begin("##LLFDebug", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
	Util::Text::Error("%s", T(TKEY("debug_feature_enabled"), "DEBUG FEATURE - LIGHT LIMIT VISUALISATION ENABLED"));
	ImGui::End();
}

LightLimitFix::PerFrame LightLimitFix::GetCommonBufferData()
{
	PerFrame perFrame{};
	perFrame.EnableLightsVisualisation = settings.EnableLightsVisualisation;
	perFrame.LightsVisualisationMode = settings.LightsVisualisationMode;
	perFrame.ShadowNormalOffset = std::isfinite(settings.ShadowNormalOffset) ? std::clamp(settings.ShadowNormalOffset, 0.0f, SHADOW_NORMAL_OFFSET_MAX) : 0.0f;
	// Shaders skip the grid when this is 0. Uploads before Prepass rebuilds the grid would carry last frame's count
	// into passes that read the new grid, so they publish a count that never skips.
	perFrame.ClusteredLightCount = lightsUpdatedFrame == globals::state->frameCount ? lightCount : UINT32_MAX;
	std::copy(clusterSize, clusterSize + 3, perFrame.ClusterSize);
	if (!IsLocalShadowsEnabled())
		return perFrame;
	perFrame.EnableLocalShadows = true;

	auto sanitize = [](float a_value, float a_min, float a_max) {
		return std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_min;
	};

	if (!poissonRadiusScaleLookedUp && globals::game::iniSettingCollection) {
		poissonRadiusScaleLookedUp = true;
		poissonRadiusScaleSetting = globals::game::iniSettingCollection->GetSetting("fPoissonRadiusScale:Display");
		if (!poissonRadiusScaleSetting && globals::game::iniPrefSettingCollection)
			poissonRadiusScaleSetting = globals::game::iniPrefSettingCollection->GetSetting("fPoissonRadiusScale:Display");
	}
	const float poissonRadiusScale = poissonRadiusScaleSetting ? sanitize(poissonRadiusScaleSetting->data.f, 0.0f, LOCAL_SHADOW_MAX_POISSON_RADIUS) : LOCAL_SHADOW_DEFAULT_POISSON_RADIUS;
	const float filterRadius = poissonRadiusScale / static_cast<float>(std::max(localShadowEngineResolution, 1u));

	perFrame.LocalShadowSamples = LOCAL_SHADOW_SAMPLE_OPTIONS[FindOptionIndex(LOCAL_SHADOW_SAMPLE_OPTIONS, settings.LocalShadowSamples)];
	perFrame.LocalShadowFilterRadius = filterRadius * sanitize(settings.LocalShadowFilterScale, LOCAL_SHADOW_FILTER_SCALE_MIN, LOCAL_SHADOW_FILTER_SCALE_MAX);
	return perFrame;
}

void LightLimitFix::SetupResources()
{
	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	clusterSize[0] = ((uint)screenSize.x + 63) / 64;
	clusterSize[1] = ((uint)screenSize.y + 63) / 64;
	clusterSize[2] = 32;
	clusterCapacity = clusterSize[0] * clusterSize[1] * clusterSize[2];

	CompileClusterShaders();
	clusterCB = new ConstantBuffer(ConstantBufferDesc<ClusterCB>(), "LLF::ClusterCB");
	clusterCounters = MakeStructuredBuffer(sizeof(uint32_t), kCounterCount, true, "LLF::ClusterCounters");
	clusterReadback = std::make_unique<ReadbackRing<uint32_t>>(kCounterCount, "LLF::ClusterReadback");
	lightGrid = MakeStructuredBuffer(sizeof(LightGrid), clusterCapacity, true, "LLF::LightGrid");
	CreateLightIndexList();
	CreateLightBuffers(INITIAL_LIGHTS);

	strictLightDataCB = new ConstantBuffer(ConstantBufferDesc<StrictLightDataCB>(), "LLF::StrictLightDataCB");
}

void LightLimitFix::CompileClusterShaders()
{
	const std::vector<std::pair<const char*, const char*>> defines;
	lightUpdateCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\LightUpdateCS.hlsl", defines, "cs_5_0");
	clusterCullingCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl", defines, "cs_5_0");
}

void LightLimitFix::CreateLightBuffers(uint32_t a_capacity)
{
	lightCapacity = a_capacity;
	registeredLights = MakeStructuredBuffer(sizeof(LightData), a_capacity, false, "LLF::RegisteredLights");
	lights = MakeStructuredBuffer(sizeof(LightData), a_capacity, true, "LLF::Lights");
	lightBounds = MakeStructuredBuffer(sizeof(float4), a_capacity, true, "LLF::LightBounds");
}

void LightLimitFix::CreateLightIndexList()
{
	lightIndexList = MakeStructuredBuffer(sizeof(uint32_t), clusterCapacity * averageClusterLights, true, "LLF::LightIndexList");
}

void LightLimitFix::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LightLimitFix::LoadSettings(json& o_json)
{
	settings = o_json;
}

void LightLimitFix::RestoreDefaultSettings()
{
	settings = {};
}

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object)
{
	if (object == nullptr) {
		return nullptr;
	}

	static const auto* roomRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSMultiBoundRoom }.get();
	static const auto* portalRtti = REL::Relocation<const RE::NiRTTI*>{ RE::NiRTTI_BSPortalSharedNode }.get();

	const auto* rtti = object->GetRTTI();
	if (rtti == roomRtti || rtti == portalRtti) {
		return static_cast<RE::NiNode*>(object);
	}

	return GetParentRoomNode(object->parent);
}

void LightLimitFix::BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass)
{
	auto shaderCache = globals::shaderCache;

	if (!shaderCache->IsEnabled())
		return;

	strictLightDataTemp.NumStrictLights = 0;
	strictLightDataTemp.ShadowBitMask = 0;
	strictLightDataTemp.FirstPerson = localShadowFirstPersonPass ? 1u : 0u;

	strictLightDataTemp.RoomIndex = -1;
	if (roomsInUse) {
		if (RE::NiNode* roomNode = GetParentRoomNode(a_pass->geometry)) {
			if (const auto it = rooms.find(roomNode); it != rooms.end() && it->second.frame == roomFrame)
				strictLightDataTemp.RoomIndex = static_cast<int>(it->second.index);
		}
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass)
{
	auto accumulator = *globals::game::currentAccumulator.get();
	bool inWorld = accumulator->GetRuntimeData().activeShadowSceneNode == globals::game::smState->shadowSceneNode[0];

	strictLightDataTemp.NumStrictLights = inWorld ? 0 : (a_pass->numLights - 1);

	uint32_t writeIdx = 0;
	for (uint32_t i = 0; i < strictLightDataTemp.NumStrictLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto niLight = bsLight->light.get();
		if (!niLight)
			continue;

		auto light = ProcessLight(bsLight, niLight);

		light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow);
		light.fade *= bsLight->lodDimmer;

		SetLightPosition(light, niLight->world.translate, Util::GetEyePosition());

		if (i < a_pass->numShadowLights) {
			auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
			light.lightFlags.set(LightFlags::ShadowCaster);
			TryAssignShadowMask(light, shadowLight);
		}

		strictLightDataTemp.StrictLights[writeIdx++] = light;
	}
	strictLightDataTemp.NumStrictLights = writeIdx;

	for (uint32_t i = 0; i < a_pass->numShadowLights; i++) {
		auto bsLight = a_pass->sceneLights[i + 1];
		if (!bsLight)
			continue;
		auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
		const auto maskIndex = GetShadowMaskIndex(shadowLight);
		if (maskIndex < SHADOW_MASK_CHANNEL_COUNT)
			strictLightDataTemp.ShadowBitMask |= (1u << maskIndex);
	}
}

void LightLimitFix::BSLightingShader_SetupGeometry_After(RE::BSRenderPass*)
{
	if (!globals::shaderCache->IsEnabled())
		return;

	const auto& data = strictLightDataTemp;
	ID3D11Buffer* buffer;
	if (data.NumStrictLights == 0 && !data.FirstPerson) {
		auto& shared = sharedStrictLightData[(static_cast<size_t>(data.RoomIndex + 1) << SHADOW_MASK_CHANNEL_COUNT) + data.ShadowBitMask];
		if (!shared) {
			StrictLightDataCB contents{};
			contents.RoomIndex = data.RoomIndex;
			contents.ShadowBitMask = data.ShadowBitMask;
			shared = std::make_unique<ConstantBuffer>(ConstantBufferDesc<StrictLightDataCB>(false), "LLF::SharedStrictLightData");
			shared->Update(contents);
		}
		buffer = shared->CB();
	} else {
		buffer = strictLightDataCB->CB();
		if (data.NumStrictLights || std::memcmp(&data, strictLightDataHeader.data(), sizeof(strictLightDataHeader)) != 0) {
			strictLightDataCB->Update(data);
			std::memcpy(strictLightDataHeader.data(), &data, sizeof(strictLightDataHeader));
		}
	}

	if (frameChecker.IsNewFrame() || buffer != boundStrictLightData) {
		globals::d3d::context->PSSetConstantBuffers(3, 1, &buffer);
		boundStrictLightData = buffer;
	}
}

void LightLimitFix::SetLightPosition(LightData& a_light, const RE::NiPoint3& a_position, const RE::NiPoint3& a_origin)
{
	const auto position = a_position - a_origin;
	a_light.positionWS.data = { position.x, position.y, position.z };
}

void LightLimitFix::Prepass()
{
	auto context = globals::d3d::context;

	auto state = globals::state;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Prepass");
	state->BeginPerfEvent("LightLimitFix Prepass");
	UpdateLights();

	ID3D11ShaderResourceView* views[3]{};
	views[0] = lights->srv.get();
	views[1] = lightIndexList->srv.get();
	views[2] = lightGrid->srv.get();
	context->PSSetShaderResources(35, ARRAYSIZE(views), views);

	state->EndPerfEvent();
}

bool LightLimitFix::IsValidLight(RE::BSLight* a_light)
{
	return a_light && !a_light->light->GetFlags().any(RE::NiAVObject::Flag::kHidden);
}

bool LightLimitFix::IsGlobalLight(RE::BSLight* a_light)
{
	return !(a_light->portalStrict || !a_light->portalGraph);
}

void LightLimitFix::PostPostLoad()
{
	particleLightConfigs.Load();
	Hooks::Install();
	LightAttach::Install();
	if (settings.EnableLocalShadows) {
		Hooks::InstallLocalShadows();
		localShadowHooksInstalled = true;
		// SPS keeps the maps of still lights, and Faster Shadows renders the maps itself
		localShadowsManageable = !REL::Module::IsVR() && !GetModuleHandleW(L"SPS.dll") && !GetModuleHandleW(L"FasterShadows.dll");
	}

	stl::detour_thunk<CreatePointLight>(REL::RelocationID(17208, 17610));
	stl::detour_thunk<BSLight_GetLuminance>(REL::RelocationID(101303, 108292));
}

RE::NiPointLight* LightLimitFix::CreatePointLight::thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly)
{
	const auto niLight = func(ligh, refr, root, forceDynamic, useLightRadius, affectRequesterOnly);

	if (ligh && root && niLight)
		SetExtLightData(niLight, ligh);

	return niLight;
}

void LightLimitFix::SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh)
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);
	runtimeData->flags.set(LightFlags::Initialised);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kInverseSquare)))
		runtimeData->flags.set(LightFlags::InverseSquare);
	if (ligh->data.flags.any(static_cast<RE::TES_LIGHT_FLAGS>(LLFCommon::TES_LIGHT_FLAGS_EXT::kLinear)))
		runtimeData->flags.set(LightFlags::Linear);
	runtimeData->cutoffOverride = std::clamp(ligh->data.fallofExponent, 0.01f, 1.f);
	runtimeData->lighFormId = ligh->formID;
	const float size = ligh->data.fov >= 50.0f ? std::numbers::sqrt2_v<float> : ligh->data.fov;
	runtimeData->size = std::clamp(size, 0.01f, 50.0f);
}

LightLimitFix::LightData LightLimitFix::ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight) const
{
	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (runtimeData->flags.none(LightFlags::Initialised)) {
		const auto userData = niLight->GetUserData();
		logger::debug("[LLF] FormID: 0x{:08X} | Light*: {:p} | Name: {} - light uninitialised", userData ? userData->formID : 0, static_cast<void*>(niLight), niLight->name.c_str());
		runtimeData->flags.set(LightFlags::Initialised);
	}

	const auto& editorRef = EditorWindow::GetSingleton()->lightEditor;
	editorRef.ApplyOverrides(niLight, runtimeData);

	LightData light{};
	light.lightFlags = runtimeData->flags;
	const auto workingColor = globals::features::linearLighting.LightColorToWorking(niLight);
	light.color = { workingColor.red, workingColor.green, workingColor.blue };
	light.radius = runtimeData->radius;
	light.fade = runtimeData->fade;

	const bool isInvSq = light.lightFlags.any(LightFlags::InverseSquare);
	if (bsLight->pointLight && ((isInvSq && editorRef.disableInvSqLights) || (!isInvSq && editorRef.disableRegularLights)))
		light.lightFlags.set(LightFlags::Disabled);

	if (bsLight->pointLight && isInvSq) {
		light.fade *= 4;
		light.radius = CalculateRadius(light.fade, bsLight->IsShadowLight(), runtimeData->cutoffOverride, runtimeData->size);
		runtimeData->radius = light.radius;
		light.fadeZone = 1.f / (light.radius * std::clamp(FadeZoneBase / light.radius, 0.f, 1.f));
		light.sizeBias = ScaledUnitsSq * runtimeData->size * runtimeData->size * 0.5f;
	}
	light.invRadius = 1.f / light.radius;
	return light;
}

float LightLimitFix::CalculateRadius(const float intensity, const bool shadowCaster, const float cutoffOverride, const float size)
{
	float cutoff = shadowCaster ? DefaultShadowCasterCutoff : DefaultCutoff;
	cutoff = cutoffOverride == 1.f ? cutoff : cutoffOverride;
	const float radius = std::sqrt(ScaledUnitsSq * ((2 * intensity - cutoff * size * size) / (2 * cutoff)));
	return radius > 0.f ? radius : 1.f;
}

inline float LightLimitFix::SmoothStep(const float edge0, const float edge1, const float x)
{
	const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
	return t * t * (3.0f - 2.0f * t);
}

float LightLimitFix::GetAttenuation(const float distance, const float radius, const float size)
{
	const float attenuation = ScaledUnitsSq / (distance * distance + ScaledUnitsSq * size * size / 2);
	const float fadeZone = std::clamp(FadeZoneBase / radius, 0.0f, 1.0f);
	const float fade = SmoothStep(0, radius * fadeZone, radius - distance);
	return attenuation * fade;
}

float LightLimitFix::BSLight_GetLuminance::thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight)
{
	auto* niLight = bsLight->light.get();
	if (!niLight)
		return func(bsLight, targetPosition, refLight);

	const auto runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);

	if (refLight == niLight || runtimeData->flags.any(LightFlags::Disabled))
		return 0.0f;

	if (!bsLight->pointLight || runtimeData->flags.none(LightFlags::InverseSquare))
		return func(bsLight, targetPosition, refLight);

	const float dist = niLight->world.translate.GetDistance(*targetPosition);
	const float attenuation = GetAttenuation(dist, runtimeData->radius, runtimeData->size);
	const float luminance = (runtimeData->diffuse.red + runtimeData->diffuse.green + runtimeData->diffuse.blue) * runtimeData->fade * 4 * attenuation * (1.0f / 3.0f);
	bsLight->luminance = luminance;

	return luminance;
}

void LightLimitFix::DataLoaded()
{
	auto iMagicLightMaxCount = globals::game::gameSettingCollection->GetSetting("iMagicLightMaxCount");
	iMagicLightMaxCount->data.i = MAXINT32;
	logger::info("[LLF] Unlocked magic light limit");
}

void LightLimitFix::ClearShaderCache()
{
	if (lightUpdateCS) {
		lightUpdateCS->Release();
		lightUpdateCS = nullptr;
	}
	if (clusterCullingCS) {
		clusterCullingCS->Release();
		clusterCullingCS = nullptr;
	}
	if (localShadowCopyCS) {
		localShadowCopyCS->Release();
		localShadowCopyCS = nullptr;
	}
	localShadowCopyCSCompiled = false;
	CompileClusterShaders();
}

std::optional<uint32_t> LightLimitFix::UseRoom(RE::NiNode* a_node)
{
	if (const auto it = rooms.find(a_node); it != rooms.end()) {
		if (std::exchange(it->second.frame, roomFrame) != roomFrame)
			++roomsInUse;
		return it->second.index;
	}
	auto owner = std::ranges::find(roomOwners, nullptr);
	if (owner == roomOwners.end()) {
		owner = std::ranges::find_if(roomOwners, [&](RE::NiNode* a_owner) { return rooms.at(a_owner).frame != roomFrame; });
		if (owner == roomOwners.end())
			return std::nullopt;
		rooms.erase(*owner);
	}
	*owner = a_node;
	const auto index = static_cast<uint32_t>(owner - roomOwners.begin());
	rooms.emplace(a_node, Room{ index, roomFrame });
	++roomsInUse;
	return index;
}

void LightLimitFix::UpdateLights()
{
	auto smState = globals::game::smState;

	auto shadowSceneNode = smState->shadowSceneNode[0];

	// Cache camera position from the FrameBuffer snapshot; shadowState::posAdjust can be stale in first-person

	{
		auto eyePosition = globals::game::frameBufferCached.GetCameraPosAdjust();
		eyePositionCached = { eyePosition.x, eyePosition.y, eyePosition.z };
		if (IsLocalShadowsEnabled())
			strictLightDataTemp.WorldEyePosition = { eyePosition.x, eyePosition.y, eyePosition.z, 0.0f };
	}

	ZoneScoped;
	const Profiler::ScopedPass timing(*globals::profiler, "LightLimitFix::Lights");
	lightRegistry.BeginFrame();
	++roomFrame;
	roomsInUse = 0;
	contactLights.clear();

	auto addRoom = [&](RE::NiNode* node, LightData& light) {
		if (const auto room = UseRoom(node))
			light.roomFlags.SetBit(*room, 1);
	};

	// A held torch's light hangs under the player's third- or first-person 3D.
	auto* player = RE::PlayerCharacter::GetSingleton();
	const RE::NiAVObject* playerRoots[2] = { player ? player->Get3D(false) : nullptr, player ? player->Get3D(true) : nullptr };
	auto isPlayerAttached = [&](const RE::NiAVObject* a_object) {
		for (auto* parent = a_object->parent; parent; parent = parent->parent)
			if (parent == playerRoots[0] || parent == playerRoots[1])
				return true;
		return false;
	};

	auto addLight = [&](const RE::NiPointer<RE::BSLight>& e) {
		if (auto bsLight = e.get()) {
			if (auto niLight = bsLight->light.get()) {
				if (IsValidLight(bsLight)) {
					auto light = ProcessLight(bsLight, niLight);

					light.lightFlags.reset(LightFlags::Shadow, LightFlags::ShadowCaster, LightFlags::LocalShadow, LightFlags::NoWater, LightFlags::ContactShadow);
					if (!bsLight->affectWater)
						light.lightFlags.set(LightFlags::NoWater);
					// A shadow light's lodDimmer is zeroed past the shadow distance, which would drop demoted lights; use the light LOD fade instead.
					if (bsLight->IsShadowLight() && IsLocalShadowCacheActive()) {
						const float radius = niLight->GetLightRuntimeData().radius.x;
						light.fade *= GetLightLODDimmer(niLight->world.translate.GetSquaredDistance(eyePositionCached) - radius * radius);
					} else {
						light.fade *= bsLight->lodDimmer;
					}

					auto& effects11 = globals::features::effects11;
					if (effects11.enableEffect)
						effects11.OverridePointLightColor(light.color);

					if (!IsGlobalLight(bsLight)) {
						// List of BSMultiBoundRooms affected by a light
						for (const auto& roomPtr : bsLight->rooms) {
							addRoom(roomPtr, light);
						}
						// List of BSPortals affected by a light
						for (const auto& portalPtr : bsLight->portals) {
							addRoom(portalPtr->portalSharedNode.get(), light);
						}
						light.lightFlags.set(LightFlags::PortalStrict);
					}

					if (bsLight->IsShadowLight()) {
						auto* shadowLight = static_cast<RE::BSShadowLight*>(bsLight);
						light.lightFlags.set(LightFlags::ShadowCaster);
						if (!IsLocalShadowCacheActive()) {
							TryAssignShadowMask(light, shadowLight);
						} else if (const auto* caster = FindLocalShadowCaster(shadowLight); caster && caster->slot >= 0 && caster->lastRenderedFrame != 0) {
							light.localShadowIndex = static_cast<uint32_t>(caster->slot);
							light.lightFlags.set(LightFlags::LocalShadow);
							// Shadowless spots were dropped, so they fade in whole; other casters fade in their shadow instead.
							if (shadowLight->GetIsFrustumLight())
								light.fade *= GetLocalShadowFadeIn(*caster, localShadowFrame);
						} else if (IsShadowMapRendered(shadowSceneNode, shadowLight)) {
							// Lights without a cached map (atlas full or not yet copied) fall back to the engine shadow mask.
							TryAssignShadowMask(light, shadowLight);
						}
						// Shadowless spots would light their whole radius, so drop them; with the cache, other casters render unshadowed.
						if (light.lightFlags.none(LightFlags::LocalShadow, LightFlags::Shadow) && (!IsLocalShadowCacheActive() || shadowLight->GetIsFrustumLight()))
							return;
					}

					SetLightPosition(light, niLight->world.translate);

					if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
						// A light the player carries would shadow everything it lights with the player's body.
						if (light.lightFlags.none(LightFlags::Disabled) && !isPlayerAttached(niLight)) {
							// Intensity and radius decide which light a ray is traced to, so their flicker would shuffle the rays.
							const auto* runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);
							const float restScale = GetFlickerRestScale(niLight, runtimeData->fade);
							float radius = light.radius;
							if (bsLight->pointLight && light.lightFlags.any(LightFlags::InverseSquare))
								radius = CalculateRadius(4.0f * runtimeData->fade * restScale, bsLight->IsShadowLight(), runtimeData->cutoffOverride, runtimeData->size);
							if (radius < CONTACT_MAX_LIGHT_RADIUS) {
								light.lightFlags.set(LightFlags::ContactShadow);
								// At a shallow angle the jitter of a flickering light would sweep its shadows across the surface.
								const RE::NiPoint3 position = GetFlickerRestPosition(niLight, GetFlickerAmplitude(niLight)).value_or(niLight->world.translate) - eyePositionCached;
								contactLights.push_back({ { position.x, position.y, position.z }, radius, light.color.Dot({ 0.2126f, 0.7152f, 0.0722f }) * light.fade * restScale });
							}
						}
						lightRegistry.Submit(reinterpret_cast<uint64_t>(bsLight), light);
					}
				}
			}
		}
	};

	for (auto& e : shadowSceneNode->GetRuntimeData().activeLights) {
		addLight(e);
	}
	for (auto& e : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		addLight(e);
	}
	eastl::erase_if(contactLightFades, [](auto& entry) { return !std::exchange(entry.second.seen, false); });

	SubmitParticleLights();
	const auto& flash = globals::features::physicalSky.cbData;
	if (flash.enabled && flash.lightningControl.w > 0.f && flash.lightningColorIntensity.w > 0.f) {
		for (uint32_t i = 0; i < 2; ++i) {
			const auto source = i == 0 ? flash.lightningPositionRadius : flash.lightningChannelEmitter;
			if (source.w <= 0.f)
				continue;
			LightData light{};
			const float luminance = (i == 0 ? flash.lightningPhotometry.x : flash.lightningPhotometry.y) * flash.lightningColorIntensity.w;
			if (luminance <= 0.f)
				continue;
			light.color = float3(flash.lightningColorIntensity.x, flash.lightningColorIntensity.y, flash.lightningColorIntensity.z) *
			              luminance;
			if (!globals::features::linearLighting.IsLinearLightingActive())
				light.color = { Util::ColorSpace::LinearToGameGamma(light.color.x), Util::ColorSpace::LinearToGameGamma(light.color.y), Util::ColorSpace::LinearToGameGamma(light.color.z) };
			light.sizeBias = source.w * source.w;  // equivalent emitter radius squared, game units
			// Cull only below 0.1 lux; attenuation itself stays photometric.
			light.radius = source.w * std::sqrt(std::max(std::numbers::pi_v<float> * luminance / 0.1f - 1.f, 1.f));
			light.invRadius = 1.f / light.radius;
			light.lightFlags.set(LightFlags::PortalStrict, LightFlags::Lightning);
			SetLightPosition(light, { source.x, source.y, source.z });
			// Below every pointer, so never the key of another light
			lightRegistry.Submit(i + 1, light);
		}
	}

	const auto changed = lightRegistry.EndFrame();
	const auto* records = lightRegistry.Records().data();
	lightCount = lightRegistry.Count();
	lightsUpdatedFrame = globals::state->frameCount;

	if (lightCount > lightCapacity) {
		CreateLightBuffers(std::bit_ceil(lightCount));
		UploadElements(*registeredLights, records, 0, static_cast<uint32_t>(lightRegistry.Records().size()));
	} else {
		for (const auto& range : changed)
			UploadElements(*registeredLights, records, range.first, range.count);
	}

	UpdateStructure();
}

void LightLimitFix::ReadClusterCounters()
{
	clusterReadback->Poll([&](uint32_t a_capacity, std::span<const uint32_t> a_counters) {
		std::ranges::copy(a_counters, clusterStatistics.begin());
		const auto capacity = clusterCapacity * averageClusterLights;
		const auto used = a_counters[kIndices];
		if (used > a_capacity)
			++clusterOverflows;
		// Lengthened well before it is full, since the counters are a few frames old
		if (a_capacity != capacity || used <= capacity / 2 || averageClusterLights >= MAX_CLUSTER_LIGHTS)
			return;
		averageClusterLights *= 2;
		CreateLightIndexList();
		logger::info("[LLF] Light list lengthened to {} entries ({} in use)", clusterCapacity * averageClusterLights, used);
	});
}

void LightLimitFix::UpdateStructure()
{
	if (!lightUpdateCS || !clusterCullingCS) {
		lightCount = 0;
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Clusters");
	ReadClusterCounters();
	TracyPlot("LLF lights", static_cast<int64_t>(lightRegistry.GetStatistics().registered));
	TracyPlot("LLF light upload bytes", static_cast<int64_t>(lightRegistry.GetStatistics().uploaded * sizeof(LightData)));
	TracyPlot("LLF light list entries", static_cast<int64_t>(clusterStatistics[kIndices]));

	auto context = globals::d3d::context;

	lightsNear = *globals::game::cameraNear;
	lightsFar = *globals::game::cameraFar;

	auto renderSize = Util::ConvertToDynamic(float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight });
	clusterSize[0] = ((uint)renderSize.x + 63) / 64;
	clusterSize[1] = ((uint)renderSize.y + 63) / 64;
	clusterSize[2] = 32;

	ClusterCB data{};
	std::copy(clusterSize, clusterSize + 3, data.ClusterSize);
	data.LightCount = lightCount;
	data.EyePosition = { eyePositionCached.x, eyePositionCached.y, eyePositionCached.z };
	data.LightsNear = lightsNear;
	data.LightsFar = lightsFar;
	// Every cluster gets an equal share of a list that is too short, so that none loses all its lights
	data.ClusterLightLimit = clusterStatistics[kIndices] > clusterCapacity * averageClusterLights ? averageClusterLights : MAX_LIGHTS;
	clusterCB->Update(data);
	ID3D11Buffer* buffer = clusterCB->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);

	constexpr UINT zero[4]{};
	context->ClearUnorderedAccessViewUint(clusterCounters->uav.get(), zero);

	const auto run = [&](ID3D11ComputeShader* a_shader, const char* a_name, ID3D11ShaderResourceView* a_input, const std::array<ID3D11UnorderedAccessView*, 3>& a_outputs, uint32_t a_x, uint32_t a_y, uint32_t a_z) {
		constexpr std::array<ID3D11UnorderedAccessView*, 3> none{};
		// Outputs go first, or an input that was the last pass's output would not bind
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(none.size()), none.data(), nullptr);
		context->CSSetShaderResources(0, 1, &a_input);
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(a_outputs.size()), a_outputs.data(), nullptr);
		context->CSSetShader(a_shader, nullptr, 0);
		globals::profiler->BeginPass(a_name);
		context->Dispatch(a_x, a_y, a_z);
		globals::profiler->EndPass();
		ID3D11ShaderResourceView* noInput = nullptr;
		context->CSSetShaderResources(0, 1, &noInput);
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(none.size()), none.data(), nullptr);
	};
	if (lightCount)
		run(lightUpdateCS, "LightLimitFix::LightUpdate", registeredLights->srv.get(), { lights->uav.get(), lightBounds->uav.get(), clusterCounters->uav.get() }, (lightCount + 63) / 64, 1, 1);
	// Runs without lights too, which empties the grid
	run(clusterCullingCS, "LightLimitFix::ClusterCull", lightBounds->srv.get(), { clusterCounters->uav.get(), lightIndexList->uav.get(), lightGrid->uav.get() },
		(clusterSize[0] + 7) / 8, (clusterSize[1] + 7) / 8, (clusterSize[2] + 3) / 4);

	context->CSSetShader(nullptr, nullptr, 0);
	buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &buffer);

	clusterReadback->Request(clusterCounters->resource.get(), clusterCapacity * averageClusterLights);
}

void LightLimitFix::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	func(This, Pass, RenderFlags);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
}

void LightLimitFix::Hooks::BSEffectShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

void LightLimitFix::Hooks::BSWaterShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	func(This, Pass, RenderFlags);
	auto& singleton = globals::features::lightLimitFix;
	singleton.BSLightingShader_SetupGeometry_Before(Pass);
	singleton.BSLightingShader_SetupGeometry_After(Pass);
};

namespace
{
	struct VertexColor
	{
		std::uint8_t data[4];
	};

	bool TryGetAlphaWeightedVertexColor(const std::uint8_t* a_rawVertexData, std::uint32_t a_vertexSize, std::uint32_t a_colorOffset, std::uint32_t a_vertexCount, RE::NiColorA& a_outVertexColor)
	{
		if (!a_rawVertexData || a_vertexSize < sizeof(VertexColor) || a_vertexCount == 0)
			return false;
		if (a_colorOffset > (a_vertexSize - sizeof(VertexColor)))
			return false;

		float weightedR = 0.f, weightedG = 0.f, weightedB = 0.f;
		float totalAlpha = 0.f;
		std::uint8_t maxAlpha = 0;

		for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
			const auto byteOffset = static_cast<std::size_t>(a_vertexSize) * v + a_colorOffset;
			const auto* vertex = reinterpret_cast<const VertexColor*>(a_rawVertexData + byteOffset);
			const float alpha = vertex->data[3];
			float color[]{ vertex->data[0] / 255.0f, vertex->data[1] / 255.0f, vertex->data[2] / 255.0f };
			globals::features::linearLighting.SRGBToWorking(color);
			weightedR += color[0] * alpha;
			weightedG += color[1] * alpha;
			weightedB += color[2] * alpha;
			totalAlpha += alpha;
			if (vertex->data[3] > maxAlpha)
				maxAlpha = vertex->data[3];
		}

		if (totalAlpha == 0.f)
			return false;

		a_outVertexColor = { weightedR / totalAlpha, weightedG / totalAlpha, weightedB / totalAlpha, maxAlpha / 255.0f };
		return true;
	}

	std::optional<std::string> GetLowercaseStem(const char* a_path)
	{
		std::filesystem::path p(a_path);
		auto stem = p.stem().string();
		if (stem.empty())
			return std::nullopt;
		std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return stem;
	}
}

void LightLimitFix::ParticleLightConfigStore::Load()
{
	configs.clear();

	configs["default"] = ParticleLightConfig{};
	logger::info("[LLF] Particle lights config conflict policy: first-win");

	if (std::filesystem::exists("Data\\ParticleLights")) {
		logger::info("[LLF] Loading particle lights configs");

		std::vector<std::string> iniFiles;
		std::error_code ec;
		for (std::filesystem::directory_iterator it("Data\\ParticleLights", ec), end; !ec && it != end; it.increment(ec)) {
			const auto& path = it->path();
			if (path.extension() != ".ini")
				continue;
			// A name outside the system code page can't match a texture name, which the game stores as narrow text.
			try {
				iniFiles.push_back(path.string());
			} catch (const std::exception&) {
				logger::warn("[LLF] Skipping {}: its name is outside the system code page", Util::PathHelpers::ToUtf8(path));
			}
		}
		if (ec)
			logger::error("[LLF] Could not list Data\\ParticleLights: {}", ec.message());
		std::ranges::sort(iniFiles);

		if (iniFiles.empty()) {
			logger::warn("[LLF] No .ini files in Data\\ParticleLights");
			return;
		}

		logger::info("[LLF] {} matching inis found", iniFiles.size());

		for (auto& path : iniFiles) {
			logger::info("[LLF] loading ini: {}", path);

			CSimpleIniA ini;
			ini.SetUnicode();
			ini.SetMultiKey();

			if (const auto rc = ini.LoadFile(path.c_str()); rc < 0) {
				logger::error("\t\t[LLF] couldn't read INI");
				continue;
			}

			ParticleLightConfig data{};
			data.cull = ini.GetBoolValue("Light", "Cull", false);

			const auto filename = GetLowercaseStem(path.c_str());
			if (!filename)
				continue;

			if (configs.contains(*filename)) {
				logger::warn("[LLF] Duplicate config '{}'; keeping first, ignoring {}", *filename, path);
				continue;
			}

			logger::debug("[LLF] Inserting {}", *filename);
			configs.emplace(*filename, data);
		}
	}
}

LightLimitFix::VertexColorCacheEntry LightLimitFix::GetParticleLightConfig(const RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return {};

	if (!settings.EnableParticleLights)
		return {};

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty || shaderProperty->lightData)
		return {};

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return {};

	auto parent = a_pass->geometry->parent;
	if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get())
		return {};

	auto* node = a_pass->geometry;
	auto& linearLighting = globals::features::linearLighting;
	const bool colorManagementEnabled = linearLighting.IsLinearLightingActive();
	const bool acesCgEnabled = colorManagementEnabled && linearLighting.IsACEScgActive();

	{
		std::shared_lock lock{ particleLightsMutex };
		auto it = vertexColorCache.find(node);
		if (it != vertexColorCache.end() &&
			(!it->second.valid || (it->second.colorManagementEnabled == colorManagementEnabled && it->second.acescgEnabled == acesCgEnabled))) {
			return it->second;
		}
	}

	auto cacheInvalid = [&](RE::BSGeometry* a_node) {
		VertexColorCacheEntry invalid{};
		invalid.valid = false;
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[a_node] = invalid;
		return invalid;
	};

	if (material->sourceTexturePath.empty())
		return cacheInvalid(node);

	auto textureName = GetLowercaseStem(material->sourceTexturePath.c_str());
	if (!textureName)
		return cacheInvalid(node);

	auto& configs = particleLightConfigs.configs;
	auto configIt = configs.find(*textureName);
	if (configIt == configs.end())
		return cacheInvalid(node);

	ParticleLightConfig config = configIt->second;

	VertexColorCacheEntry entry{};
	entry.valid = true;
	entry.colorManagementEnabled = colorManagementEnabled;
	entry.acescgEnabled = acesCgEnabled;
	entry.config = config;
	entry.baseColor = { 1, 1, 1, 1 };
	if (auto rendererData = a_pass->geometry->GetGeometryRuntimeData().rendererData) {
		if (auto triShape = a_pass->geometry->AsTriShape()) {
			const std::uint32_t vertexSize = rendererData->vertexDesc.GetSize();
			if (rendererData->vertexDesc.HasFlag(RE::BSGraphics::Vertex::Flags::VF_COLORS) && rendererData->rawVertexData && vertexSize > 0u) {
				const std::uint32_t offset = rendererData->vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::Attribute::VA_COLOR);
				const std::uint32_t vertexCount = static_cast<std::uint32_t>(triShape->GetTrishapeRuntimeData().vertexCount);

				RE::NiColorA weightedVC{};
				if (TryGetAlphaWeightedVertexColor(rendererData->rawVertexData, vertexSize, offset, vertexCount, weightedVC)) {
					entry.baseColor.red *= weightedVC.red;
					entry.baseColor.green *= weightedVC.green;
					entry.baseColor.blue *= weightedVC.blue;
					if (shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kVertexAlpha))
						entry.baseColor.alpha *= weightedVC.alpha;
				}
			}
		}
	}

	{
		std::unique_lock lock{ particleLightsMutex };
		vertexColorCache[node] = entry;
	}
	return entry;
}

bool LightLimitFix::QueueParticleLight(const RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference)
{
	if (!a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;

	auto shaderProperty = a_pass->shaderProperty->GetRTTI() == globals::rtti::BSEffectShaderPropertyRTTI.get() ?
	                          static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty) :
	                          nullptr;
	if (!shaderProperty)
		return false;

	auto material = static_cast<RE::BSEffectShaderMaterial*>(shaderProperty->GetMaterial());
	if (!material)
		return false;

	RE::NiColorA color = a_reference.baseColor;
	auto materialColor = globals::features::linearLighting.SRGBToWorking({ material->baseColor.red, material->baseColor.green, material->baseColor.blue });
	color.red *= materialColor.red * material->baseColorScale;
	color.green *= materialColor.green * material->baseColorScale;
	color.blue *= materialColor.blue * material->baseColorScale;

	if (auto emittance = shaderProperty->emittanceColor) {
		auto emittanceColor = globals::features::linearLighting.SRGBToWorking(*emittance);
		color.red *= emittanceColor.red;
		color.green *= emittanceColor.green;
		color.blue *= emittanceColor.blue;
	}

	ResolvedParticleLight resolved;
	resolved.key = reinterpret_cast<uint64_t>(a_pass->geometry);
	resolved.position = a_pass->geometry->world.translate;
	resolved.color = color;
	resolved.radius = a_pass->geometry->worldBound.radius;

	std::unique_lock lock{ particleLightsMutex };
	queuedParticleLights.push_back(resolved);

	return true;
}

bool LightLimitFix::ShouldSkipRenderPass(const RE::BSRenderPass* a_pass)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (!settings.EnableParticleLights || !a_pass || !a_pass->geometry || !a_pass->shaderProperty ||
		!a_pass->shaderProperty->flags.all(Flag::kSoftEffect, Flag::kZBufferTest))
		return false;

	return ShouldCullParticleLight(a_pass);
}

bool LightLimitFix::ShouldCullParticleLight(const RE::BSRenderPass* a_pass)
{
	auto* alphaProperty = static_cast<RE::NiAlphaProperty*>(a_pass->geometry->GetGeometryRuntimeData().alphaProperty.get());
	if (!alphaProperty || alphaProperty->alphaFlags != 4109)
		return false;

	auto reference = GetParticleLightConfig(a_pass);
	if (!reference.valid || !QueueParticleLight(a_pass, reference))
		return false;
	return settings.EnableParticleLightsCulling && reference.config.cull;
}

void LightLimitFix::SubmitParticleLights()
{
	particleLightCount = 0;
	if (!settings.EnableParticleLights)
		return;

	std::unique_lock lock{ particleLightsMutex };

	currentParticleLights.clear();
	std::swap(currentParticleLights, queuedParticleLights);

	auto& effects11 = globals::features::effects11;

	for (const auto& pl : currentParticleLights) {
		LightData light{};
		constexpr float invPI = 1.f / std::numbers::pi_v<float>;
		light.color.x = pl.color.red;
		light.color.y = pl.color.green;
		light.color.z = pl.color.blue;

		if (effects11.enableEffect)
			effects11.OverridePointLightColor(light.color);

		light.color *= invPI * pl.color.alpha;

		light.radius = pl.radius * 0.5f;

		light.lightFlags.set(LightFlags::Simple);
		SetLightPosition(light, pl.position);

		light.fade = GetLightLODDimmer(pl.position.GetSquaredDistance(eyePositionCached) - light.radius * light.radius);
		if ((light.color.x + light.color.y + light.color.z) * light.fade > 1e-4 && light.radius > 1e-4) {
			light.invRadius = 1.f / light.radius;
			// A geometry drawn in several passes queues a light for each; pointers are aligned, so the next keys are free
			auto key = pl.key;
			while (lightRegistry.IsSubmitted(key))
				++key;
			if (lightRegistry.Submit(key, light))
				particleLightCount++;
		}
	}
}

void LightLimitFix::Hooks::BSGeometry_Destroy::thunk(RE::BSGeometry* This)
{
	{
		std::unique_lock lock{ globals::features::lightLimitFix.particleLightsMutex };
		globals::features::lightLimitFix.vertexColorCache.erase(This);
	}
	func(This);
}

namespace
{
	struct LocalShadowRenderInfo
	{
		uint32_t engineSlice = UINT32_MAX;
		uint32_t maskIndex = LightLimitFix::NO_SHADOW_MASK_INDEX;
		int32_t renderTarget = -1;
		float biasScale = 0.0f;
		DirectX::XMFLOAT4X4 lightTransform{};
	};

	bool ReadLocalShadowRenderInfo(RE::BSShadowLight* a_light, LocalShadowRenderInfo& a_info)
	{
		auto& runtimeData = a_light->GetRuntimeData();
		if (runtimeData.shadowmapDescriptors.empty())
			return false;
		auto& descriptor = runtimeData.shadowmapDescriptors[0];
		a_info.engineSlice = descriptor.shadowmapIndex;
		a_info.renderTarget = static_cast<int32_t>(descriptor.renderTarget);
		a_info.maskIndex = runtimeData.maskIndex;
		a_info.biasScale = runtimeData.shadowBiasScale;
		static_assert(sizeof(a_info.lightTransform) == sizeof(descriptor.lightTransform));
		std::memcpy(&a_info.lightTransform, &descriptor.lightTransform, sizeof(a_info.lightTransform));
		return true;
	}
}

uint32_t LightLimitFix::GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight)
{
	return a_shadowLight ? a_shadowLight->GetRuntimeData().maskIndex : NO_SHADOW_MASK_INDEX;
}

float LightLimitFix::GetLightLODDimmer(float a_distanceSquared)
{
	static float& lightFadeStart = *reinterpret_cast<float*>(REL::RelocationID(527668, 414582).address());
	static float& lightFadeEnd = *reinterpret_cast<float*>(REL::RelocationID(527669, 414583).address());

	if (a_distanceSquared < lightFadeStart || lightFadeEnd == 0.0f || lightFadeEnd <= lightFadeStart)
		return 1.0f;
	return a_distanceSquared <= lightFadeEnd ? 1.0f - (a_distanceSquared - lightFadeStart) / (lightFadeEnd - lightFadeStart) : 0.0f;
}

bool LightLimitFix::IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight)
{
	if (GetShadowMaskIndex(a_shadowLight) >= SHADOW_MASK_CHANNEL_COUNT)
		return false;
	// RemoveLight nulls a light's accumulator entries without resetting maskIndex, so a re-added light keeps a stale channel.
	const auto& accumulated = a_shadowSceneNode->GetRuntimeData().shadowLightsAccum;
	return std::find(accumulated.begin(), accumulated.end(), a_shadowLight) != accumulated.end();
}

void LightLimitFix::TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight)
{
	const auto maskIndex = GetShadowMaskIndex(a_shadowLight);
	if (maskIndex < SHADOW_MASK_CHANNEL_COUNT) {
		a_light.shadowMaskIndex = maskIndex;
		a_light.lightFlags.set(LightFlags::Shadow);
	}
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindLocalShadowCaster(RE::BSShadowLight* a_light)
{
	if (auto it = localShadowCasterLookup.find(a_light); it != localShadowCasterLookup.end() && it->second < localShadowCasters.size())
		return &localShadowCasters[it->second];
	return nullptr;
}

uint32_t LightLimitFix::GetEngineLocalShadowBudget()
{
	static const auto& sunShadowSkipped = *reinterpret_cast<const uint8_t*>(REL::RelocationID(528095, 415040).address());
	return sunShadowSkipped ? SHADOW_MASK_CHANNEL_COUNT : SHADOW_MASK_CHANNEL_COUNT - 1;
}

bool LightLimitFix::IsLocalShadowsManaged() const
{
	return localShadowsManageable && IsLocalShadowCacheActive() && globals::shaderCache->IsEnabled();
}

void LightLimitFix::ScheduleLocalShadowCasters()
{
	localShadowAllowed.clear();
	localShadowSelection = LocalShadowSelection::kEngine;

	if (!loaded)
		return;

	if (!IsLocalShadowCacheActive())
		return;

	auto smState = globals::game::smState;
	if (!smState)
		return;
	auto shadowSceneNode = smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	ZoneScoped;
	const Profiler::ScopedPass timing(*globals::profiler, "LightLimitFix::ShadowSchedule");

	localShadowFrame++;
	const uint32_t frame = localShadowFrame;
	const bool managed = IsLocalShadowsManaged();
	ReadLocalShadowSignatures();
	UpdateLocalShadowReduction();

	if (frame == 1) {
		auto eyePosition = globals::game::frameBufferCached.GetCameraPosAdjust();
		localShadowCameraPosition = { eyePosition.x, eyePosition.y, eyePosition.z };
	}

	localShadowActors.clear();
	localShadowActorHistoryNext.clear();
	auto addActor = [&](RE::Actor* a_actor) {
		if (!a_actor || !a_actor->Get3D())
			return;
		const auto formID = a_actor->GetFormID();
		const auto position = a_actor->GetPosition();
		float speed = 0.0f;
		if (auto it = localShadowActorHistory.find(formID); it != localShadowActorHistory.end())
			speed = std::min(it->second.GetDistance(position), LOCAL_SHADOW_ACTOR_MAX_SPEED);
		localShadowActorHistoryNext.insert_or_assign(formID, position);
		if (a_actor->IsDead() && speed < LOCAL_SHADOW_ACTOR_REST_SPEED)
			return;
		localShadowActors.push_back({ position, speed });
	};
	addActor(RE::PlayerCharacter::GetSingleton());
	if (auto processLists = RE::ProcessLists::GetSingleton()) {
		for (auto& handle : processLists->highActorHandles) {
			if (auto actor = handle.get())
				addActor(actor.get());
		}
	}
	std::swap(localShadowActorHistory, localShadowActorHistoryNext);

	const auto* camera = RE::Main::WorldRootCamera();
	RE::NiFrustumPlanes viewFrustum{};
	if (camera)
		Util::ComputeFrustumPlanes(viewFrustum, camera->GetRuntimeData2().viewFrustum, camera->world);

	for (auto& entry : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		auto light = entry.get();
		if (!light || light->GetIsDirectionalLight())
			continue;
		auto niLight = light->light.get();
		if (!niLight)
			continue;

		LocalShadowCaster* caster = FindLocalShadowCaster(light);
		if (!caster) {
			localShadowCasterLookup[light] = static_cast<uint32_t>(localShadowCasters.size());
			caster = &localShadowCasters.emplace_back();
			caster->light = light;
		}

		const bool newLight = caster->niLight != niLight;
		// The light editor can swap an attached bulb's LIGH without replacing its NiLight, and a light seen before
		// it is initialised has no LIGH yet, so the cached amplitude is keyed by the initialised LIGH form.
		const auto* runtimeData = LLFCommon::RuntimeLightDataExt::Get(niLight);
		const RE::FormID flickerLighFormId = runtimeData->flags.any(LightFlags::Initialised) ? runtimeData->lighFormId : 0;
		const float flickerAmplitude = newLight || flickerLighFormId != caster->flickerLighFormId ? GetFlickerAmplitude(niLight) : caster->flickerAmplitude;
		const auto restPosition = managed || localShadowPinInstalled ? GetFlickerRestPosition(niLight, flickerAmplitude) : std::nullopt;
		RE::NiPoint3 origin = restPosition.value_or(niLight->world.translate);
		const bool pinned = restPosition.has_value();

		const float teleportDistance = std::max(LOCAL_SHADOW_TELEPORT_DISTANCE, niLight->GetLightRuntimeData().radius.x * LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION);
		const bool teleported = caster->lastRenderedFrame != 0 &&
		                        caster->renderedPosition.GetSquaredDistance(origin) > teleportDistance * teleportDistance;
		if (newLight || teleported) {
			const int32_t slot = caster->slot;
			const auto tile = caster->tile;
			const uint32_t epoch = caster->signatureEpoch + 1;
			FreeLocalShadowStill(*caster);
			*caster = LocalShadowCaster{};
			caster->light = light;
			caster->slot = slot;
			caster->tile = tile;
			caster->signatureEpoch = epoch;
		}
		caster->niLight = niLight;
		caster->flickerAmplitude = flickerAmplitude;
		caster->flickerLighFormId = flickerLighFormId;
		caster->pinned = pinned;

		caster->lastSeenFrame = frame;
		if (pinned && caster->anchorFrame && caster->anchor.GetDistance(origin) <= GetFlickerReach(niLight, flickerAmplitude)) {
			const uint32_t age = frame - caster->anchorFrame;
			if (age < LOCAL_SHADOW_ANCHOR_FRAMES)
				caster->anchor += (origin - caster->anchor) / static_cast<float>(age + 1);
			else
				origin = caster->anchor;
		} else {
			caster->anchor = origin;
			caster->anchorFrame = frame;
		}
		caster->position = origin;
		caster->rotation = niLight->world.rotate;
		caster->radius = niLight->GetLightRuntimeData().radius.x;
		if (!managed || caster->mapRadius <= 0.0f)
			caster->mapRadius = caster->radius;
		else if (caster->radius > caster->mapRadius || caster->mapRadius > caster->radius * LOCAL_SHADOW_RADIUS_SLACK)
			caster->mapRadius = caster->radius * LOCAL_SHADOW_RADIUS_ROOM;
		caster->hidden = niLight->GetFlags().any(RE::NiAVObject::Flag::kHidden);
		if (!camera || Util::IsSphereInFrustum(viewFrustum, caster->position, caster->radius))
			caster->lastOnScreenFrame = frame;
		// The engine does not test the lights of a managed selection, so they stay eligible until their own test fails
		if (managed && frame >= caster->rejectUntilFrame)
			caster->lastEligibleFrame = frame;

		caster->dynamic = false;
		caster->actorImportance = 0.0f;
		caster->actorSpeed = 0.0f;
		const float radiusSquared = std::max(caster->radius * caster->radius, 1.0f);
		const float actorRange = caster->radius + LOCAL_SHADOW_ACTOR_EXTENT;
		const float actorRangeSquared = actorRange * actorRange;
		for (const auto& actor : localShadowActors) {
			const float distanceSquared = actor.position.GetSquaredDistance(caster->position);
			if (distanceSquared >= actorRangeSquared)
				continue;
			caster->dynamic = true;
			caster->actorSpeed = std::max(caster->actorSpeed, actor.speed);
			const float falloff = std::clamp(1.0f - distanceSquared / radiusSquared, 0.0f, 1.0f);
			const float proximity = LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE / std::max(actor.position.GetDistance(localShadowCameraPosition), LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE);
			caster->actorImportance = std::max(caster->actorImportance, std::lerp(LOCAL_SHADOW_ACTOR_EDGE_WEIGHT, 1.0f, falloff) * proximity);
		}
	}

	for (size_t i = 0; i < localShadowCasters.size();) {
		auto& caster = localShadowCasters[i];
		if (caster.lastSeenFrame == frame) {
			i++;
			continue;
		}
		DropLocalShadow(caster);
		localShadowCasterLookup.erase(caster.light);
		if (i + 1 < localShadowCasters.size()) {
			caster = std::move(localShadowCasters.back());
			localShadowCasterLookup[caster.light] = static_cast<uint32_t>(i);
		}
		localShadowCasters.pop_back();
	}

	localShadowStatTracked = static_cast<uint32_t>(localShadowCasters.size());

	const bool limitAdmission = !localShadowSlotOwner.empty();
	size_t admissionBudget = 0;
	bool hasFreeSlot = false;
	for (auto owner : localShadowSlotOwner) {
		auto* ownerCaster = owner ? FindLocalShadowCaster(owner) : nullptr;
		hasFreeSlot |= !ownerCaster;
		if (IsLocalShadowReclaimable(ownerCaster, frame))
			admissionBudget++;
	}

	auto byScore = [&](uint32_t a_lhs, uint32_t a_rhs) {
		const auto& lhs = localShadowCasters[a_lhs];
		const auto& rhs = localShadowCasters[a_rhs];
		return lhs.score != rhs.score ? lhs.score > rhs.score : lhs.importance > rhs.importance;
	};

	static eastl::vector<uint32_t> order;
	static eastl::vector<uint32_t> newcomers;
	order.clear();
	newcomers.clear();
	bool needsSweep = false;
	localShadowStatAnimated = 0;
	for (uint32_t i = 0; i < localShadowCasters.size(); i++) {
		auto& caster = localShadowCasters[i];
		caster.score = -1.0f;
		const auto& light = caster.niLight->GetLightRuntimeData();
		const float intensity = std::clamp((light.diffuse.red + light.diffuse.green + light.diffuse.blue) * light.fade * (1.0f / 3.0f), LOCAL_SHADOW_MIN_INTENSITY, 1.0f);
		caster.importance = std::sqrt(intensity) * caster.radius / std::max(caster.position.GetDistance(localShadowCameraPosition), caster.radius);
		if (caster.hidden || caster.radius <= 0.0f)
			continue;
		if (caster.lastEvaluatedFrame == 0 || frame - caster.lastEvaluatedFrame > LOCAL_SHADOW_SWEEP_INTERVAL)
			needsSweep = true;
		if (!IsLocalShadowCasterInView(caster, frame))
			continue;

		const bool everRendered = caster.slot >= 0 && caster.lastRenderedFrame != 0;
		const bool onScreen = IsLocalShadowCasterOnScreen(caster, frame);
		// Off-screen casters only pre-warm free slots; cached ones refresh once they are back on screen.
		if (!onScreen && (everRendered || !hasFreeSlot))
			continue;
		const bool animated = caster.lastChangedFrame != 0 && frame - caster.lastChangedFrame < LOCAL_SHADOW_ANIMATED_FRAMES;
		if (everRendered) {
			localShadowStatUses++;
			localShadowStatAnimated += animated;
		}
		const float staleness = everRendered ? static_cast<float>(frame - caster.lastRenderedFrame) : 0.0f;
		const float importance = caster.importance;
		const float moveThreshold = std::max(LOCAL_SHADOW_MOVE_THRESHOLD, caster.radius * LOCAL_SHADOW_MOVE_RADIUS_FRACTION);
		float axisDelta = 0.0f;
		for (uint32_t row = 0; row < 3; row++)
			for (uint32_t column = 0; column < 3; column++)
				axisDelta = std::max(axisDelta, std::abs(caster.rotation.entry[row][column] - caster.renderedRotation.entry[row][column]));
		const bool moved = everRendered &&
		                   (caster.position.GetSquaredDistance(caster.renderedPosition) > moveThreshold * moveThreshold ||
							   caster.radius * axisDelta > moveThreshold || (managed && caster.mapRadius != caster.renderedMapRadius));

		if (frame < caster.rejectUntilFrame && !(moved && caster.rejectStreak <= 1))
			continue;

		if (!everRendered) {
			caster.score = (onScreen ? LOCAL_SHADOW_NEWCOMER_SCORE : 0.0f) + importance;
			newcomers.push_back(i);
			continue;
		}
		if (managed && !moved && !caster.dynamic && !animated && staleness < static_cast<float>(LOCAL_SHADOW_STATIC_INTERVAL) &&
			caster.tile && caster.tile->level == GetLocalShadowLevel(caster))
			continue;
		if (moved) {
			caster.score = LOCAL_SHADOW_MOVED_SCORE + importance;
		} else if (caster.dynamic || (managed && animated)) {
			const float sticky = staleness <= 1.0f ? LOCAL_SHADOW_ACTOR_STICKY_BONUS : 0.0f;
			caster.score = LOCAL_SHADOW_ACTOR_SCORE + (managed && animated ? std::max(caster.actorImportance, importance) : caster.actorImportance) * (1.0f + LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT * staleness + sticky);
		} else {
			const float urgency = LOCAL_SHADOW_AGE_URGENCY * staleness * (LOCAL_SHADOW_STATIC_IMPORTANCE_BASE + importance);
			caster.score = LOCAL_SHADOW_ACTOR_SCORE * urgency / (urgency + LOCAL_SHADOW_ACTOR_SCORE);
		}
		order.push_back(i);
	}

	if (limitAdmission && newcomers.size() > admissionBudget) {
		std::sort(newcomers.begin(), newcomers.end(), byScore);
		const auto& next = localShadowCasters[newcomers[admissionBudget]];
		newcomers.resize(admissionBudget + (FindDisplaceableLocalShadow(next, frame) ? 1 : 0));
	}
	order.insert(order.end(), newcomers.begin(), newcomers.end());

	localShadowBudget = managed ? std::clamp(settings.LocalShadowUpdates, 1u, MAX_LOCAL_SHADOW_UPDATES) : GetEngineLocalShadowBudget();
	size_t capacity = localShadowBudget;
	// The engine stops evaluating lights once its budget fills, so a sweep leaves one channel free to reach every light.
	if (!managed && needsSweep && order.size() >= capacity && capacity > 1)
		capacity--;
	const size_t allowedCount = std::min<size_t>(order.size(), capacity);
	// A managed selection ranks more lights than it has maps for, since some turn out to be out of range
	const size_t rankedCount = managed ? std::min(order.size(), capacity * 4) : allowedCount;
	std::partial_sort(order.begin(), order.begin() + rankedCount, order.end(), byScore);
	localShadowStatWaiting = static_cast<uint32_t>(order.size() - allowedCount);

	if (allowedCount > 1 && order.size() > allowedCount) {
		bool staticAllowed = false;
		for (size_t i = 0; i < allowedCount && !staticAllowed; i++)
			staticAllowed = localShadowCasters[order[i]].score < LOCAL_SHADOW_ACTOR_SCORE;

		auto& lastAllowed = localShadowCasters[order[allowedCount - 1]];
		if (!staticAllowed && lastAllowed.score < LOCAL_SHADOW_MOVED_SCORE) {
			size_t best = order.size();
			uint32_t bestStaleness = LOCAL_SHADOW_STATIC_STARVE_FRAMES - 1;
			for (size_t i = allowedCount; i < order.size(); i++) {
				const auto& caster = localShadowCasters[order[i]];
				if (caster.score >= LOCAL_SHADOW_ACTOR_SCORE || caster.lastRenderedFrame == 0)
					continue;
				const uint32_t staleness = frame - caster.lastRenderedFrame;
				if (staleness > bestStaleness) {
					bestStaleness = staleness;
					best = i;
				}
			}
			if (best != order.size())
				std::swap(order[allowedCount - 1], order[best]);
		}
	}

	uint32_t still = 0;
	for (size_t i = 0; i < rankedCount; i++) {
		const auto& caster = localShadowCasters[order[i]];
		if (managed && caster.lastRenderedFrame != 0 && caster.score < LOCAL_SHADOW_ACTOR_SCORE && still++ >= LOCAL_SHADOW_STATIC_UPDATES)
			continue;
		localShadowAllowed.push_back(caster.light);
	}

	localShadowSelection = managed ? LocalShadowSelection::kExcluded : LocalShadowSelection::kRotation;
}

void LightLimitFix::PrepareManagedShadowCasters()
{
	auto* node = globals::game::smState->shadowSceneNode[0];
	auto* sceneGraph = RE::BSSceneGraph::GetWorldSceneGraph();
	const auto* camera = sceneGraph ? sceneGraph->GetRuntimeData().camera.get() : nullptr;
	if (!camera)
		return;

	ZoneScoped;
	const Profiler::ScopedPass timing(*globals::profiler, "LightLimitFix::ShadowPrepare");
	localShadowCameraPosition = camera->world.translate;
	localShadowSelection = LocalShadowSelection::kManaged;
	for (auto* light : localShadowAllowed) {
		if (localShadowQueue.size() >= localShadowBudget)
			break;
		auto* caster = FindLocalShadowCaster(light);
		if (!caster)
			continue;
		if (PrepareManagedShadowCaster(node, *caster, camera))
			localShadowQueue.emplace_back(light);
		else
			caster->rejectUntilFrame = localShadowFrame + LOCAL_SHADOW_REJECT_BASE_FRAMES;
	}
	// The engine queues the flares of the lights it selects, which are none of these
	for (const auto& caster : localShadowCasters) {
		if (caster.light->lensFlareData && !caster.hidden && caster.slot >= 0 && caster.lastEligibleFrame == localShadowFrame && caster.lastOnScreenFrame == localShadowFrame)
			caster.light->QueueLensFlare();
	}
}

bool LightLimitFix::PrepareManagedShadowCaster(RE::ShadowSceneNode* a_node, LocalShadowCaster& a_caster, const RE::NiCamera* a_camera)
{
	auto* light = a_caster.light;
	auto& runtimeData = light->GetRuntimeData();
	const auto steadyRadius = UseMapRadius(a_caster);
	// Only lights in the engine's own selection have a channel of the shadow mask
	runtimeData.maskIndex = NO_SHADOW_MASK_INDEX;

	const auto& views = RE::BSGeometryListCullingProcess::GetGlobalCullingProcesses();
	auto* viewRooms = views.empty() ? nullptr : views[0]->portalGraphEntry;
	bool visible = viewRooms && light->UpdateCamera(a_camera) && !runtimeData.shadowmapDescriptors.empty();
	if (visible) {
		const auto* lightCulling = runtimeData.shadowmapDescriptors[0].cullingProcess;
		visible = lightCulling && lightCulling->portalGraphEntry && viewRooms->HasSharedRoomVisibility(lightCulling->portalGraphEntry);
	}
	if (!visible || !AcquireLocalShadowMap(a_caster, localShadowFrame)) {
		if (light->cullingProcess && light->cullingProcess->portalGraphEntry)
			light->cullingProcess->portalGraphEntry->ClearVisibility();
		light->ReturnShadowmaps();
		return false;
	}

	{
		RE::NiPoint3 saved;
		auto* pinned = PinLocalShadowOrigin(light, saved);
		a_node->EnableLight(light);
		if (pinned)
			pinned->world.translate = saved;
	}
	// Past the last bit of activeLightMask the engine culls without marking geometry as lit by this light, which only its
	// own shadow mask reads. The count is this call's alone, so the engine's lights keep theirs.
	uint32_t count = ENGINE_MASKED_SHADOW_LIGHTS;
	light->Accumulate(count, 0, nullptr);
	return true;
}

void LightLimitFix::RenderManagedShadowMaps()
{
	localShadowStatMerged = 0;
	if (localShadowQueue.empty())
		return;

	ZoneScoped;
	const Profiler::ScopedPass timing(*globals::profiler, "LightLimitFix::ShadowRender");
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Managed Shadow Maps");
	globals::state->BeginPerfEvent("LightLimitFix Managed Shadow Maps");
	const auto& shadowMaps = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	for (const auto& light : localShadowQueue) {
		auto* caster = FindLocalShadowCaster(light.get());
		if (!caster)
			continue;
		if (!light->light) {
			DropLocalShadow(*caster);
			continue;
		}
		const auto steadyRadius = UseMapRadius(*caster);
		// Takes a free engine map, which goes back as soon as it is copied, so one serves every light in turn
		uint32_t index = 0;
		const bool merge = PrepareLocalShadowLayers(light.get(), *caster, REX::W32::AsReal(shadowMaps.depthSRV));
		light->Render(index);
		globals::features::gpuShadows.SetLayers(GPUShadows::Layers::kAll);
		if (caster->stillParts && caster->stillParts == light->shadowMapCount) {
			caster->stillStored = caster->stillSeen;
			localShadowStatStored++;
		}
		globals::d3d::context->OMSetRenderTargets(0, nullptr, nullptr);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		if (!StoreLocalShadowMap(light.get(), *caster, REX::W32::AsReal(shadowMaps.depthSRV), merge))
			DropLocalShadow(*caster);
		light->ReturnShadowmaps();
	}
	localShadowQueue.clear();
	globals::state->EndPerfEvent();
}

bool LightLimitFix::FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result)
{
	if (localShadowSelection != LocalShadowSelection::kRotation || !a_light)
		return a_result;

	if (a_camera)
		localShadowCameraPosition = a_camera->world.translate;

	auto* caster = FindLocalShadowCaster(a_light);
	if (!caster)
		return a_result;

	caster->lastEvaluatedFrame = localShadowFrame;
	if (a_result)
		caster->lastEligibleFrame = localShadowFrame;

	if (!a_result)
		return false;

	for (auto allowed : localShadowAllowed) {
		if (allowed == a_light)
			return true;
	}
	return false;
}

RE::NiLight* LightLimitFix::PinLocalShadowOrigin(RE::BSShadowLight* a_light, RE::NiPoint3& a_saved)
{
	if (localShadowSelection == LocalShadowSelection::kEngine || !a_light)
		return nullptr;
	auto* caster = FindLocalShadowCaster(a_light);
	auto* niLight = a_light->light.get();
	if (!caster || !caster->pinned || !niLight || niLight != caster->niLight)
		return nullptr;
	a_saved = niLight->world.translate;
	niLight->world.translate = caster->position;
	return niLight;
}

float LightLimitFix::GetFlickerAmplitude(RE::NiLight* a_niLight)
{
	const auto* runtimeData = LLFCommon::RuntimeLightDataExt::Get(a_niLight);
	if (runtimeData->flags.none(LightFlags::Initialised) || !runtimeData->lighFormId)
		return 0.0f;
	const auto* ligh = RE::TESForm::LookupByID<RE::TESObjectLIGH>(runtimeData->lighFormId);
	// The game never moves a kFlickerSlow light.
	if (!ligh || !ligh->data.flags.any(RE::TES_LIGHT_FLAGS::kFlicker, RE::TES_LIGHT_FLAGS::kPulse, RE::TES_LIGHT_FLAGS::kPulseSlow))
		return 0.0f;
	const float amplitude = std::abs(ligh->data.flickerMovementAmplitude);
	return std::isfinite(amplitude) ? amplitude : 0.0f;
}

float LightLimitFix::GetFlickerRestScale(const RE::NiLight* a_niLight, float a_fade)
{
	static constexpr float kSeconds = 2.0f;  // Well above the period of a candle's flicker
	auto [it, isNew] = contactLightFades.try_emplace(a_niLight, AverageFade{ a_fade, true });
	auto& average = it->second;
	average.seen = true;
	// Far from the average the light was switched or replaced, not flickering.
	if (isNew || !(a_fade > 0.5f * average.fade && a_fade < 2.0f * average.fade))
		average.fade = a_fade;
	else
		average.fade += (a_fade - average.fade) * std::clamp(*globals::game::deltaTime / kSeconds, 0.0f, 1.0f);
	return a_fade > 0.0f ? average.fade / a_fade : 1.0f;
}

std::optional<RE::NiPoint3> LightLimitFix::GetFlickerRestPosition(const RE::NiLight* a_niLight, float a_amplitude)
{
	if (a_amplitude <= 0.0f || !a_niLight->parent)
		return std::nullopt;
	const auto& position = a_niLight->parent->world.translate;
	if (position.GetDistance(a_niLight->world.translate) > GetFlickerReach(a_niLight, a_amplitude))
		return std::nullopt;
	return position;
}

float LightLimitFix::GetFlickerReach(const RE::NiLight* a_niLight, float a_amplitude)
{
	return a_amplitude * LOCAL_SHADOW_FLICKER_REACH * a_niLight->parent->world.scale + 1.0f;
}

void LightLimitFix::ReleaseLocalShadowResources()
{
	if (localShadowCache || localShadowBuffer) {
		ID3D11ShaderResourceView* nullViews[2] = {};
		globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(nullViews), nullViews);
	}
	localShadowCache = nullptr;
	localShadowStill = nullptr;
	localShadowBuffer = nullptr;
	localShadowCacheSlots = 0;
	localShadowRequestedSlots = 0;
	localShadowCacheResolution = 0;
	localShadowEngineResolution = 0;
	localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	localShadowRequestedPages = 0;
	localShadowRequestedStillPages = 0;
	localShadowQueue.clear();
	for (auto& caster : localShadowCasters)
		DropLocalShadow(caster);
	localShadowSlotOwner.clear();
	localShadowUploaded.clear();
	localShadowAtlas.Reset(0, 1);
	localShadowStillAtlas.Reset(0, 1);
	localShadowReduction = 0.0f;
}

void LightLimitFix::EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps)
{
	D3D11_TEXTURE2D_DESC engineDesc{};
	a_engineShadowMaps->GetDesc(&engineDesc);

	const uint32_t engineResolution = std::max(engineDesc.Width, 1u);
	const uint32_t requestedResolution = settings.LocalShadowResolution == 0 ? engineResolution : std::max(settings.LocalShadowResolution, LOCAL_SHADOW_MIN_RESOLUTION);
	uint32_t cacheResolution = std::min(requestedResolution, engineResolution);
	// LocalShadowCopyCS tree-reduces, so the downsample ratio must be a power of two.
	if (engineResolution % cacheResolution != 0 || !std::has_single_bit(engineResolution / cacheResolution))
		cacheResolution = engineResolution;
	const uint32_t requestedSlots = std::clamp(settings.LocalShadowSlots, MIN_LOCAL_SHADOW_SLOTS, MAX_LOCAL_SHADOW_SLOTS);

	auto device = globals::d3d::device;

	DXGI_FORMAT cacheFormat = DXGI_FORMAT_R32_FLOAT;
	if (engineDesc.Format == DXGI_FORMAT_R16_TYPELESS || engineDesc.Format == DXGI_FORMAT_D16_UNORM || engineDesc.Format == DXGI_FORMAT_R16_UNORM) {
		UINT formatSupport = 0;
		if (SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &formatSupport)) && (formatSupport & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW))
			cacheFormat = DXGI_FORMAT_R16_UNORM;
	}

	localShadowEngineSlices = engineDesc.ArraySize;
	if (localShadowMemoryEditing && localShadowCache)
		return;
	const uint64_t budget = static_cast<uint64_t>(std::clamp(settings.LocalShadowMemory, MIN_LOCAL_SHADOW_MEMORY, MAX_LOCAL_SHADOW_MEMORY)) << 20;
	const uint32_t requestedPages = static_cast<uint32_t>(std::clamp<uint64_t>(budget / GetLocalShadowPageBytes(cacheResolution, cacheFormat), 1, requestedSlots));

	const uint64_t stillBudget = IsLocalShadowsManaged() && globals::features::gpuShadows.loaded ? uint64_t{ std::min(settings.LocalShadowStillMemory, MAX_LOCAL_SHADOW_STILL_MEMORY) } << 20 : 0;
	const uint32_t requestedStillPages = static_cast<uint32_t>(stillBudget / GetLocalShadowPageBytes(cacheResolution, cacheFormat));

	// Without LocalShadowCopyCS the atlas can never be filled, so don't hold its memory
	if (engineDesc.Width != engineDesc.Height || !EnsureLocalShadowCopyShader()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	const uint32_t renderFrame = globals::state->frameCount;
	const bool retryDue = !localShadowCache && renderFrame - localShadowAllocFailedFrame >= LOCAL_SHADOW_ALLOC_RETRY_FRAMES;
	if (!retryDue && requestedSlots == localShadowRequestedSlots && requestedPages == localShadowRequestedPages && requestedStillPages == localShadowRequestedStillPages && cacheResolution == localShadowCacheResolution && engineResolution == localShadowEngineResolution && cacheFormat == localShadowCacheFormat)
		return;

	ReleaseLocalShadowResources();

	// Settles for fewer pages when the memory runs out
	const auto makePages = [&](uint32_t& a_pages, const char* a_name) -> eastl::unique_ptr<Texture2D> {
		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = cacheResolution;
		texDesc.Height = cacheResolution;
		texDesc.MipLevels = 1;
		texDesc.Format = cacheFormat;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		ID3D11Texture2D* texture = nullptr;
		for (; a_pages; a_pages /= 2) {
			texDesc.ArraySize = a_pages;
			if (SUCCEEDED(device->CreateTexture2D(&texDesc, nullptr, &texture)) && texture)
				break;
			texture = nullptr;
		}
		if (!texture)
			return nullptr;
		auto result = eastl::make_unique<Texture2D>(texture, a_name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = cacheFormat;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		srvDesc.Texture2DArray.MipLevels = 1;
		srvDesc.Texture2DArray.ArraySize = a_pages;
		result->CreateSRV(srvDesc);

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = cacheFormat;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.ArraySize = a_pages;
		result->CreateUAV(uavDesc);
		return result;
	};

	uint32_t pages = requestedPages;
	localShadowCache = makePages(pages, "LightLimitFix::LocalShadowAtlas");

	localShadowRequestedSlots = requestedSlots;
	localShadowRequestedPages = requestedPages;
	localShadowRequestedStillPages = requestedStillPages;
	localShadowCacheResolution = cacheResolution;
	localShadowEngineResolution = engineResolution;
	localShadowCacheFormat = cacheFormat;

	if (!localShadowCache) {
		localShadowAllocFailedFrame = renderFrame;
		logger::warn("[LLF] Local shadow cache: could not allocate {} pages at {}x{}; using the game's shadow masks instead", requestedPages, cacheResolution, cacheResolution);
		return;
	}

	uint32_t stillPages = requestedStillPages;
	localShadowStill = makePages(stillPages, "LightLimitFix::LocalShadowStillAtlas");

	localShadowBuffer = MakeStructuredBuffer(sizeof(LocalShadowData), requestedSlots, false, "LightLimitFix::LocalShadowData");
	localShadowUploaded.assign(requestedSlots, LocalShadowData{});
	UploadElements(*localShadowBuffer, localShadowUploaded.data(), 0, requestedSlots);
	if (!localShadowSignatures) {
		localShadowSignatures = MakeStructuredBuffer(sizeof(uint32_t), MAX_LOCAL_SHADOW_UPDATES, true, "LightLimitFix::LocalShadowSignatures");
		localShadowSignatureReadback = std::make_unique<ReadbackRing<std::vector<LocalShadowSignature>>>(MAX_LOCAL_SHADOW_UPDATES, "LightLimitFix::LocalShadowSignatureReadback");
	}

	localShadowSlotOwner.assign(requestedSlots, nullptr);
	localShadowCacheSlots = requestedSlots;
	const uint32_t levels = std::bit_width(std::max(cacheResolution / LOCAL_SHADOW_MIN_TILE, 1u));
	localShadowAtlas.Reset(pages, levels);
	localShadowStillAtlas.Reset(stillPages, levels);

	logger::info("[LLF] Local shadow atlas: up to {} maps in {} pages (requested {}) and {} for still casters at {}x{} ({}), engine shadow maps {}x{} (format {}, {} slices), {}", requestedSlots, pages, requestedPages, stillPages, cacheResolution, cacheResolution,
		cacheFormat == DXGI_FORMAT_R16_UNORM ? "R16_UNORM" : "R32_FLOAT", engineResolution, engineResolution, static_cast<uint32_t>(engineDesc.Format), engineDesc.ArraySize,
		localShadowsManageable ? "managed here" : "limited to the engine's lights");
}

bool LightLimitFix::IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame)
{
	return a_caster.lastEligibleFrame != 0 && a_frame - a_caster.lastEligibleFrame <= LOCAL_SHADOW_CAMERA_HOLD_FRAMES;
}

bool LightLimitFix::IsLocalShadowReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame)
{
	if (a_owner && a_owner->acquiredFrame == a_frame)
		return false;
	if (!a_owner || a_owner->lastRenderedFrame == 0 || !IsLocalShadowCasterOnScreen(*a_owner, a_frame))
		return true;
	if (a_frame - a_owner->lastRenderedFrame < LOCAL_SHADOW_EVICT_AGE)
		return false;
	return !IsLocalShadowCasterInView(*a_owner, a_frame) || a_owner->hidden || a_owner->radius <= 0.0f || a_frame < a_owner->rejectUntilFrame;
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindReclaimableLocalShadow(const LocalShadowCaster& a_for, uint32_t a_frame)
{
	LocalShadowCaster* oldest = nullptr;
	for (auto* owner : localShadowSlotOwner) {
		auto* caster = owner ? FindLocalShadowCaster(owner) : nullptr;
		if (caster && caster != &a_for && IsLocalShadowReclaimable(caster, a_frame) && (!oldest || caster->lastRenderedFrame < oldest->lastRenderedFrame))
			oldest = caster;
	}
	return oldest;
}

LightLimitFix::LocalShadowCaster* LightLimitFix::FindDisplaceableLocalShadow(const LocalShadowCaster& a_for, uint32_t a_frame)
{
	if (!IsLocalShadowCasterOnScreen(a_for, a_frame))
		return nullptr;
	LocalShadowCaster* least = nullptr;
	for (auto* owner : localShadowSlotOwner) {
		auto* caster = owner ? FindLocalShadowCaster(owner) : nullptr;
		if (caster && caster != &a_for && caster->acquiredFrame != a_frame && (!least || caster->importance < least->importance))
			least = caster;
	}
	return least && a_for.importance > least->importance * LOCAL_SHADOW_DISPLACE_RATIO ? least : nullptr;
}

void LightLimitFix::DropLocalShadow(LocalShadowCaster& a_caster)
{
	if (a_caster.slot >= 0 && static_cast<size_t>(a_caster.slot) < localShadowSlotOwner.size())
		localShadowSlotOwner[a_caster.slot] = nullptr;
	if (a_caster.tile)
		localShadowAtlas.Free(*a_caster.tile);
	FreeLocalShadowStill(a_caster);
	a_caster.slot = -1;
	a_caster.tile.reset();
	a_caster.lastRenderedFrame = 0;
	a_caster.signatureValid = false;
	a_caster.signatureEpoch++;
}

bool LightLimitFix::AcquireLocalShadowMap(LocalShadowCaster& a_caster, uint32_t a_frame)
{
	if (!AcquireLocalShadowSlot(a_caster, a_frame) || !AcquireLocalShadowTile(a_caster, a_frame)) {
		DropLocalShadow(a_caster);
		return false;
	}
	a_caster.acquiredFrame = a_frame;
	return true;
}

bool LightLimitFix::AcquireLocalShadowSlot(LocalShadowCaster& a_caster, uint32_t a_frame)
{
	if (a_caster.slot >= 0)
		return true;

	auto free = std::ranges::find(localShadowSlotOwner, nullptr);
	if (free == localShadowSlotOwner.end()) {
		if (!IsLocalShadowCasterOnScreen(a_caster, a_frame))
			return false;
		auto* victim = FindReclaimableLocalShadow(a_caster, a_frame);
		if (!victim)
			victim = FindDisplaceableLocalShadow(a_caster, a_frame);
		if (!victim)
			return false;
		free = localShadowSlotOwner.begin() + victim->slot;
		DropLocalShadow(*victim);
	}
	*free = a_caster.light;
	a_caster.slot = static_cast<int32_t>(free - localShadowSlotOwner.begin());
	return true;
}

float LightLimitFix::GetLocalShadowHalvings(const LocalShadowCaster& a_caster) const
{
	const float nearest = std::max(a_caster.position.GetDistance(localShadowCameraPosition) - a_caster.radius, 1.0f);
	const float pixel = nearest * 2.0f * std::tan(Util::GetVerticalFOVRad() * 0.5f) / static_cast<float>(globals::game::graphicsState->screenHeight);
	// Half a map's side spans the half circle around a point light
	const float neededSide = 2.0f * std::numbers::pi_v<float> * a_caster.radius / (pixel * LOCAL_SHADOW_TEXEL_PIXELS);
	return std::max(std::log2(static_cast<float>(localShadowCacheResolution) / std::max(neededSide, 1.0f)), 0.0f);
}

uint32_t LightLimitFix::GetLocalShadowLevel(const LocalShadowCaster& a_caster) const
{
	const float smallest = static_cast<float>(localShadowAtlas.Levels() - 1);
	const float halvings = GetLocalShadowHalvings(a_caster) + localShadowReduction;
	if (a_caster.tile) {
		const float current = static_cast<float>(a_caster.tile->level);
		if (halvings > current - LOCAL_SHADOW_SIZE_HYSTERESIS && (current >= smallest || halvings < current + 1.0f + LOCAL_SHADOW_SIZE_HYSTERESIS))
			return a_caster.tile->level;
	}
	return static_cast<uint32_t>(std::min(halvings, smallest));
}

bool LightLimitFix::AcquireLocalShadowTile(LocalShadowCaster& a_caster, uint32_t a_frame)
{
	const uint32_t wanted = GetLocalShadowLevel(a_caster);
	if (a_caster.tile && a_caster.tile->level == wanted)
		return true;

	const auto assign = [&](const ShadowAtlas::Tile& a_tile) {
		a_caster.tile = a_tile;
		a_caster.signatureValid = false;
		a_caster.signatureEpoch++;
		return true;
	};
	// A smaller map fits in the tile it replaces, so a full atlas can always shrink
	if (a_caster.tile && a_caster.tile->level < wanted) {
		localShadowAtlas.Free(*a_caster.tile);
		return assign(*localShadowAtlas.Allocate(wanted));
	}

	const uint32_t end = a_caster.tile ? a_caster.tile->level : localShadowAtlas.Levels();
	while (true) {
		for (uint32_t level = wanted; level < end; ++level) {
			if (const auto tile = localShadowAtlas.Allocate(level)) {
				if (a_caster.tile)
					localShadowAtlas.Free(*a_caster.tile);
				return assign(*tile);
			}
		}
		if (a_caster.tile)
			return true;
		auto* victim = FindReclaimableLocalShadow(a_caster, a_frame);
		if (!victim)
			return false;
		DropLocalShadow(*victim);
	}
}

void LightLimitFix::UpdateLocalShadowReduction()
{
	if (!localShadowAtlas.Pages())
		return;
	static eastl::vector<float> sizes;
	sizes.clear();
	for (const auto& caster : localShadowCasters) {
		if (!caster.hidden && caster.radius > 0.0f)
			sizes.push_back(GetLocalShadowHalvings(caster));
	}
	const float smallest = static_cast<float>(localShadowAtlas.Levels() - 1);
	const auto share = [&](float a_reduction) {
		float used = 0.0f;
		for (const float size : sizes)
			used += std::exp2(-2.0f * std::floor(std::min(size + a_reduction, smallest)));
		return used / static_cast<float>(localShadowAtlas.Pages());
	};
	while (localShadowReduction < smallest && share(localShadowReduction) > LOCAL_SHADOW_SHARE_MAX)
		localShadowReduction += LOCAL_SHADOW_REDUCTION_STEP;
	while (localShadowReduction > 0.0f && share(localShadowReduction - LOCAL_SHADOW_REDUCTION_STEP) < LOCAL_SHADOW_SHARE_RELEASE)
		localShadowReduction -= LOCAL_SHADOW_REDUCTION_STEP;
}

void LightLimitFix::FreeLocalShadowStill(LocalShadowCaster& a_caster)
{
	if (a_caster.stillTile)
		localShadowStillAtlas.Free(*a_caster.stillTile);
	a_caster.stillTile.reset();
	a_caster.stillStored = 0;
}

bool LightLimitFix::AcquireLocalShadowStill(LocalShadowCaster& a_caster)
{
	const uint32_t level = a_caster.tile->level;
	if (a_caster.stillTile && a_caster.stillTile->level != level)
		FreeLocalShadowStill(a_caster);
	while (!a_caster.stillTile) {
		a_caster.stillTile = localShadowStillAtlas.Allocate(level);
		if (a_caster.stillTile)
			break;
		LocalShadowCaster* oldest = nullptr;
		for (auto& caster : localShadowCasters) {
			if (caster.stillTile && localShadowFrame - caster.stillUsedFrame > LOCAL_SHADOW_STILL_HOLD_FRAMES && (!oldest || caster.stillUsedFrame < oldest->stillUsedFrame))
				oldest = &caster;
		}
		if (!oldest)
			return false;
		FreeLocalShadowStill(*oldest);
	}
	a_caster.stillUsedFrame = localShadowFrame;
	return true;
}

bool LightLimitFix::PrepareLocalShadowLayers(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps)
{
	auto& gpuShadows = globals::features::gpuShadows;
	a_caster.stillParts = 0;
	const auto& maps = a_light->GetRuntimeData().shadowmapDescriptors;
	const auto casters = localShadowStill && a_caster.tile ? gpuShadows.GetStillKey(*a_light) : std::nullopt;
	if (!casters || maps.empty() || !maps[0].camera) {
		a_caster.stillSeen = 0;
		return false;
	}

	uint64_t key = *casters;
	const auto add = [&key](const void* a_data, size_t a_size) {
		using namespace ankerl::unordered_dense::detail;
		key = wyhash::hash(key ^ wyhash::hash(a_data, a_size)) | 1;
	};
	const auto& camera = *maps[0].camera;
	add(&camera.world, sizeof(camera.world));
	add(&camera.GetRuntimeData2().viewFrustum, offsetof(RE::NiFrustum, bOrtho));
	add(&a_light->light->GetLightRuntimeData().radius.x, sizeof(float));
	add(&a_caster.tile->level, sizeof(uint32_t));

	if (a_caster.stillTile && a_caster.stillStored == key) {
		a_caster.stillUsedFrame = localShadowFrame;
		gpuShadows.SetLayers(GPUShadows::Layers::kMoving);
		return true;
	}
	// A light or neighbourhood that changes between renders would be stored for nothing
	const bool settled = std::exchange(a_caster.stillSeen, key) == key && localShadowFrame - a_caster.lastRenderedFrame < LOCAL_SHADOW_ANIMATED_FRAMES;
	if (settled && AcquireLocalShadowStill(a_caster)) {
		a_caster.stillStored = 0;
		gpuShadows.SetLayers(GPUShadows::Layers::kStillFirst, [=, this, &a_caster] { StoreLocalShadowStill(a_light, a_caster, a_engineShadowMaps); });
	}
	return false;
}

void LightLimitFix::StoreLocalShadowStill(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps)
{
	auto* context = globals::d3d::context;
	LocalShadowRenderInfo info{};
	// A point light's halves share the map, and the first already holds its moving casters when the second gets here
	D3D11_VIEWPORT viewport{};
	UINT count = 1;
	context->RSGetViewports(&count, &viewport);
	if (!count || !ReadLocalShadowRenderInfo(a_light, info))
		return;
	a_caster.stillParts++;

	const auto& tile = *a_caster.stillTile;
	const float size = static_cast<float>(localShadowCacheResolution >> tile.level);
	const float toTile = size / static_cast<float>(localShadowEngineResolution);
	const auto lowTexel = [&](float a_edge) { return static_cast<uint32_t>(std::clamp(std::floor(a_edge * toTile), 0.0f, size)); };
	const auto highTexel = [&](float a_edge) { return static_cast<uint32_t>(std::clamp(std::ceil(a_edge * toTile), 0.0f, size)); };
	const uint32_t left = lowTexel(viewport.TopLeftX);
	const uint32_t top = lowTexel(viewport.TopLeftY);

	winrt::com_ptr<ID3D11RenderTargetView> color;
	winrt::com_ptr<ID3D11DepthStencilView> depth;
	context->OMGetRenderTargets(1, color.put(), depth.put());
	context->OMSetRenderTargets(0, nullptr, nullptr);
	CopyLocalShadowMap(a_engineShadowMaps, info.engineSlice, tile, *localShadowStill, nullptr, { left, top, highTexel(viewport.TopLeftX + viewport.Width) - left, highTexel(viewport.TopLeftY + viewport.Height) - top });
	ID3D11RenderTargetView* colorView = color.get();
	context->OMSetRenderTargets(colorView ? 1 : 0, colorView ? &colorView : nullptr, depth.get());
}

void LightLimitFix::CopyLocalShadowMap(ID3D11ShaderResourceView* a_engineShadowMaps, uint32_t a_slice, const ShadowAtlas::Tile& a_tile, const Texture2D& a_target, const ShadowAtlas::Tile* a_still, const std::array<uint32_t, 4>& a_region)
{
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Shadow Copy");
	auto* context = globals::d3d::context;
	const uint32_t size = localShadowCacheResolution >> a_tile.level;
	const uint32_t scale = localShadowEngineResolution / size;
	assert(std::has_single_bit(scale));

	LocalShadowCopyCB copyData{ a_slice, a_tile.page, scale, NO_LOCAL_SHADOW_STILL, { a_tile.x * size, a_tile.y * size } };
	if (a_still) {
		copyData.StillSlice = a_still->page;
		copyData.StillOffset[0] = a_still->x * size;
		copyData.StillOffset[1] = a_still->y * size;
	}
	std::copy_n(a_region.begin(), 2, copyData.RegionOffset);
	std::copy_n(a_region.begin() + 2, 2, copyData.RegionSize);
	copyData.SignatureIndex = static_cast<uint32_t>(localShadowCopied.size());
	const bool paired = scale == 4 || (scale <= 2 && a_region[2] % 2 == 0 && a_region[3] % 2 == 0);
	static const bool gatherR16 = [] {
		UINT support = 0;
		return SUCCEEDED(globals::d3d::device->CheckFormatSupport(DXGI_FORMAT_R16_UNORM, &support)) && (support & D3D11_FORMAT_SUPPORT_SHADER_GATHER);
	}();
	auto* sampler = paired && scale == 1 && gatherR16 && localShadowCacheFormat == DXGI_FORMAT_R16_UNORM ? globals::deferred->linearSampler : nullptr;
	copyData.Paired = sampler ? 2u : static_cast<uint32_t>(paired);
	localShadowCopyCB->Update(copyData);

	// Only what lights sample is compared between frames
	std::array<ID3D11UnorderedAccessView*, 2> outputs{ a_target.uav.get(), &a_target == localShadowCache.get() ? localShadowSignatures->uav.get() : nullptr };
	std::array<ID3D11ShaderResourceView*, 2> inputs{ a_engineShadowMaps, a_still ? localShadowStill->srv.get() : nullptr };
	ID3D11Buffer* buffer = localShadowCopyCB->CB();
	context->CSSetShaderResources(0, static_cast<UINT>(inputs.size()), inputs.data());
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
	context->CSSetConstantBuffers(0, 1, &buffer);
	winrt::com_ptr<ID3D11SamplerState> previousSampler;
	if (sampler) {
		context->CSGetSamplers(0, 1, previousSampler.put());
		context->CSSetSamplers(0, 1, &sampler);
	}
	context->CSSetShader(localShadowCopyCS, nullptr, 0);
	const uint32_t threadsPerTexel = paired ? 1u : std::min(scale, LOCAL_SHADOW_COPY_GROUP_SIZE);
	const auto groups = [&](uint32_t a_texels) {
		const auto threads = paired && scale == 1 ? a_texels / 2 : a_texels * threadsPerTexel;
		return (threads + LOCAL_SHADOW_COPY_GROUP_SIZE - 1) / LOCAL_SHADOW_COPY_GROUP_SIZE;
	};
	globals::profiler->BeginPass(&a_target != localShadowCache.get() ? "LightLimitFix::ShadowCopyStill" :
		a_still ? "LightLimitFix::ShadowCopyMerge" : "LightLimitFix::ShadowCopyDirect");
	context->Dispatch(groups(a_region[2]), groups(a_region[3]), 1);
	globals::profiler->EndPass();
	if (sampler) {
		sampler = previousSampler.get();
		context->CSSetSamplers(0, 1, &sampler);
	}

	inputs = {};
	outputs = {};
	buffer = nullptr;
	context->CSSetShaderResources(0, static_cast<UINT>(inputs.size()), inputs.data());
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetShader(nullptr, nullptr, 0);
}

bool LightLimitFix::StoreLocalShadowMap(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps, bool a_merge)
{
	LocalShadowRenderInfo info{};
	if (!a_caster.tile || localShadowCopied.size() >= MAX_LOCAL_SHADOW_UPDATES || !ReadLocalShadowRenderInfo(a_light, info) ||
		info.renderTarget != static_cast<int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS) || info.engineSlice >= std::min(ENGINE_SHADOW_MAP_SLICES, localShadowEngineSlices)) {
		static Util::FrameThrottle missingSliceLog{ LOCAL_SHADOW_LOG_INTERVAL_FRAMES };
		if (missingSliceLog.Ready(localShadowFrame))
			logger::debug("[LLF] Shadow caster without a usable engine slice (shadowmapIndex {}, maskIndex {}, renderTarget {})", info.engineSlice, info.maskIndex, info.renderTarget);
		return false;
	}

	ZoneScoped;
	const uint32_t frame = localShadowFrame;
	const auto& tile = *a_caster.tile;
	const uint32_t size = localShadowCacheResolution >> tile.level;

	constexpr UINT zero[4]{};
	if (localShadowCopied.empty())
		globals::d3d::context->ClearUnorderedAccessViewUint(localShadowSignatures->uav.get(), zero);
	CopyLocalShadowMap(a_engineShadowMaps, info.engineSlice, tile, *localShadowCache, a_merge ? &*a_caster.stillTile : nullptr, { 0, 0, size, size });
	localShadowStatMerged += a_merge;

	uint32_t type = LOCAL_SHADOW_TYPE_SPOT;
	float spotFalloff = LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF;
	if (a_light->GetIsParabolicLight()) {
		type = a_light->shadowMapCount == 2 ? LOCAL_SHADOW_TYPE_OMNI : LOCAL_SHADOW_TYPE_HEMISPHERE;
	} else if (a_light->GetIsFrustumLight()) {
		const float falloff = static_cast<RE::BSShadowFrustumLight*>(a_light)->GetShadowFrustumLightRuntimeData().falloff;
		if (std::isfinite(falloff) && falloff > 0.0f)
			spotFalloff = falloff;
	}

	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	auto& data = a_caster.data;
	std::memcpy(&data.ShadowProj, &info.lightTransform, sizeof(data.ShadowProj));
	for (int column = 0; column < 4; column++)
		data.ShadowProj.m[3][column] = static_cast<float>(static_cast<double>(eye.x) * info.lightTransform.m[0][column] + static_cast<double>(eye.y) * info.lightTransform.m[1][column] + static_cast<double>(eye.z) * info.lightTransform.m[2][column] + static_cast<double>(info.lightTransform.m[3][column]));
	// Depths are in units of the map's radius, the bias in units of the light's
	const float depthBias = info.biasScale * LOCAL_SHADOW_DEPTH_BIAS * static_cast<float>(localShadowEngineResolution / size) * a_caster.radius / a_caster.mapRadius;
	data.Params = { static_cast<float>(type), a_caster.mapRadius, depthBias, 1.0f };
	data.Params2 = { spotFalloff, 0.0f, static_cast<float>(tile.page), 1.0f / static_cast<float>(size) };
	data.Origin = { eye.x, eye.y, eye.z, 0.0f };
	data.Tile = { static_cast<float>(tile.x) * tile.Scale(), static_cast<float>(tile.y) * tile.Scale(), tile.Scale(), 0.0f };

	if (a_caster.lastRenderedFrame == 0)
		a_caster.shadowReadyFrame = frame;
	if (a_caster.lastRenderedFrame == 0 || !a_caster.dynamic)
		a_caster.intervalEma = 1.0f;
	else
		a_caster.intervalEma += LOCAL_SHADOW_INTERVAL_EMA_WEIGHT * (std::min(static_cast<float>(frame - a_caster.lastRenderedFrame), LOCAL_SHADOW_INTERVAL_EMA_MAX) - a_caster.intervalEma);
	a_caster.lastRenderedFrame = frame;
	a_caster.renderedPosition = a_caster.position;
	a_caster.renderedRotation = a_caster.rotation;
	if (std::exchange(a_caster.renderedMapRadius, a_caster.mapRadius) != a_caster.mapRadius) {
		a_caster.signatureValid = false;
		a_caster.signatureEpoch++;
	}
	a_caster.rejectStreak = 0;
	localShadowCopied.push_back({ a_light, a_caster.signatureEpoch });
	return true;
}

void LightLimitFix::ReadLocalShadowSignatures()
{
	if (!localShadowSignatureReadback)
		return;
	localShadowSignatureReadback->Poll([&](const std::vector<LocalShadowSignature>& a_copied, std::span<const uint32_t> a_signatures) {
		for (size_t i = 0; i < a_copied.size(); ++i) {
			auto* caster = FindLocalShadowCaster(a_copied[i].light);
			if (!caster || caster->signatureEpoch != a_copied[i].epoch)
				continue;
			if (caster->signatureValid && caster->signature != a_signatures[i]) {
				caster->lastChangedFrame = localShadowFrame;
				localShadowStatChanges++;
			}
			caster->signature = a_signatures[i];
			caster->signatureValid = true;
		}
	});
}

void LightLimitFix::CopyEngineShadowMaps()
{
	auto shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;

	const auto& shadowMaps = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	const uint32_t frame = localShadowFrame;

	static eastl::vector<RE::BSShadowLight*> rendered;
	rendered.clear();
	uint32_t sliceClaims[ENGINE_SHADOW_MAP_SLICES] = {};
	for (auto& entry : shadowSceneNode->GetRuntimeData().activeShadowLights) {
		auto* light = entry.get();
		if (!light || light->GetIsDirectionalLight() || !IsShadowMapRendered(shadowSceneNode, light))
			continue;
		LocalShadowRenderInfo info{};
		if (!ReadLocalShadowRenderInfo(light, info) || info.engineSlice >= ENGINE_SHADOW_MAP_SLICES)
			continue;
		sliceClaims[info.engineSlice]++;
		rendered.push_back(light);
	}

	for (auto* light : rendered) {
		auto* caster = FindLocalShadowCaster(light);
		if (!caster || caster->lastRenderedFrame == frame || sliceClaims[light->GetRuntimeData().shadowmapDescriptors[0].shadowmapIndex] > 1)
			continue;
		if (!AcquireLocalShadowMap(*caster, frame))
			caster->slotDeniedFrame = frame;
		else if (!StoreLocalShadowMap(light, *caster, REX::W32::AsReal(shadowMaps.depthSRV)))
			DropLocalShadow(*caster);
	}

	if (localShadowCopied.size() >= localShadowBudget)
		return;
	for (auto* allowed : localShadowAllowed) {
		auto* caster = FindLocalShadowCaster(allowed);
		if (!caster || caster->lastRenderedFrame == frame || caster->slotDeniedFrame == frame)
			continue;
		caster->rejectStreak = std::min(caster->rejectStreak + 1, LOCAL_SHADOW_REJECT_MAX_STREAK);
		caster->rejectUntilFrame = frame + std::min(LOCAL_SHADOW_REJECT_BASE_FRAMES << caster->rejectStreak, LOCAL_SHADOW_REJECT_MAX_FRAMES);
	}
}

void LightLimitFix::UploadLocalShadowData()
{
	const uint32_t frame = localShadowFrame;
	const float frameTime = globals::game::deltaTime ? std::clamp(*globals::game::deltaTime, 0.0f, LOCAL_SHADOW_MAX_FRAME_TIME) : 0.0f;
	uint32_t first = localShadowCacheSlots;
	uint32_t end = 0;
	localShadowStatCached = 0;
	for (auto& caster : localShadowCasters) {
		if (caster.slot < 0 || caster.lastRenderedFrame == 0)
			continue;
		localShadowStatCached++;
		auto& data = caster.data;
		if (static_cast<uint32_t>(data.Params.x) != LOCAL_SHADOW_TYPE_SPOT)
			data.Params.w = GetLocalShadowFadeIn(caster, frame);
		data.Params2.y = 0.0f;
		if (caster.dynamic) {
			const float expectedInterval = std::max(caster.intervalEma, static_cast<float>(frame - caster.lastRenderedFrame) + 1.0f);
			data.Params2.y = std::min((expectedInterval - 1.0f) * (caster.actorSpeed + LOCAL_SHADOW_ANIMATION_SPEED * frameTime), LOCAL_SHADOW_MAX_SLACK);
		}
		const auto slot = static_cast<uint32_t>(caster.slot);
		if (std::memcmp(&localShadowUploaded[slot], &data, sizeof(data)) == 0)
			continue;
		localShadowUploaded[slot] = data;
		first = std::min(first, slot);
		end = std::max(end, slot + 1);
	}
	localShadowStatUploaded = end > first ? end - first : 0;
	UploadElements(*localShadowBuffer, localShadowUploaded.data(), first, localShadowStatUploaded);
}

void LightLimitFix::BindLocalShadowResources()
{
	if (!localShadowCache || !localShadowBuffer)
		return;
	ID3D11ShaderResourceView* views[2] = { localShadowBuffer->srv.get(), localShadowCache->srv.get() };
	globals::d3d::context->PSSetShaderResources(102, ARRAYSIZE(views), views);
}

bool LightLimitFix::EnsureLocalShadowCopyShader()
{
	if (!localShadowCopyCSCompiled) {
		localShadowCopyCSCompiled = true;
		std::vector<std::pair<const char*, const char*>> defines;
		localShadowCopyCS = (ID3D11ComputeShader*)Util::CompileShader(L"Data\\Shaders\\LightLimitFix\\LocalShadowCopyCS.hlsl", defines, "cs_5_0");
		if (!localShadowCopyCB)
			localShadowCopyCB = new ConstantBuffer(ConstantBufferDesc<LocalShadowCopyCB>(), "LightLimitFix::LocalShadowCopyCB");
	}
	return localShadowCopyCS && localShadowCopyCB;
}

void LightLimitFix::EarlyPrepass()
{
	if (!IsLocalShadowsEnabled()) {
		if (localShadowCache)
			ReleaseLocalShadowResources();
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "LightLimitFix Local Shadows");
	globals::state->BeginPerfEvent("LightLimitFix Local Shadows");
	const auto& shadowMaps = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS];
	if (shadowMaps.texture && shadowMaps.depthSRV) {
		// Recreating the atlas forgets this frame's maps, which leaves the shadows to the next frame
		EnsureLocalShadowResources(REX::W32::AsReal(shadowMaps.texture));
		if (localShadowCache) {
			if (!localShadowManagedFrame)
				CopyEngineShadowMaps();
			UploadLocalShadowData();
		}
	}
	localShadowStatRendered = static_cast<uint32_t>(localShadowCopied.size());
	localShadowStatRenders += localShadowCopied.size();
	TracyPlot("LLF shadow casters", static_cast<int64_t>(localShadowStatTracked));
	TracyPlot("LLF shadow maps cached", static_cast<int64_t>(localShadowStatCached));
	TracyPlot("LLF shadow maps drawn", static_cast<int64_t>(localShadowStatRendered));
	TracyPlot("LLF shadow maps merged", static_cast<int64_t>(localShadowStatMerged));
	TracyPlot("LLF shadow atlas bytes", static_cast<int64_t>(localShadowCache ? GetLocalShadowAtlasBytes() : 0));
	if (!localShadowCopied.empty()) {
		localShadowSignatureReadback->Request(localShadowSignatures->resource.get(), std::move(localShadowCopied));
		localShadowCopied.clear();
	}
	BindLocalShadowResources();
	globals::state->EndPerfEvent();
}

void LightLimitFix::Hooks::CalculateActiveShadowCasterLights::thunk()
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	// Lights still queued were never drawn, so their new tiles hold nothing of theirs
	for (const auto& light : lightLimitFix.localShadowQueue) {
		if (auto* caster = lightLimitFix.FindLocalShadowCaster(light.get()))
			lightLimitFix.DropLocalShadow(*caster);
	}
	lightLimitFix.localShadowQueue.clear();
	lightLimitFix.ScheduleLocalShadowCasters();
	lightLimitFix.localShadowManagedFrame = lightLimitFix.localShadowSelection == LocalShadowSelection::kExcluded;
	func();
	if (lightLimitFix.localShadowManagedFrame)
		lightLimitFix.PrepareManagedShadowCasters();
	lightLimitFix.localShadowSelection = LocalShadowSelection::kEngine;
}

void LightLimitFix::Hooks::Main_RenderFirstPersonView::thunk(bool a1, bool a2)
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	lightLimitFix.localShadowFirstPersonPass = lightLimitFix.IsLocalShadowCacheActive();
	func(a1, a2);
	lightLimitFix.localShadowFirstPersonPass = false;
}

bool LightLimitFix::Hooks::BSShadowParabolicLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	if (lightLimitFix.localShadowSelection == LocalShadowSelection::kExcluded)
		return false;
	RE::NiPoint3 saved;
	auto* pinned = lightLimitFix.PinLocalShadowOrigin(This, saved);
	const bool result = func(This, a_camera);
	if (pinned)
		pinned->world.translate = saved;
	return lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

bool LightLimitFix::Hooks::BSShadowFrustumLight_UpdateCamera::thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera)
{
	auto& lightLimitFix = globals::features::lightLimitFix;
	if (lightLimitFix.localShadowSelection == LocalShadowSelection::kExcluded)
		return false;
	RE::NiPoint3 saved;
	auto* pinned = lightLimitFix.PinLocalShadowOrigin(This, saved);
	const bool result = func(This, a_camera);
	if (pinned)
		pinned->world.translate = saved;
	return lightLimitFix.FilterLocalShadowCaster(This, a_camera, result);
}

void LightLimitFix::Hooks::ShadowSceneNode_EnableLight::thunk(RE::ShadowSceneNode* This, RE::BSShadowLight* a_light)
{
	RE::NiPoint3 saved;
	auto* pinned = globals::features::lightLimitFix.PinLocalShadowOrigin(a_light, saved);
	func(This, a_light);
	if (pinned)
		pinned->world.translate = saved;
}

void LightLimitFix::Hooks::Install()
{
	stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x6, BSEffectShader_SetupGeometry>(RE::VTABLE_BSEffectShader[0]);
	stl::write_vfunc<0x6, BSWaterShader_SetupGeometry>(RE::VTABLE_BSWaterShader[0]);

	stl::write_thunk_call<ValidLight1>(REL::RelocationID(100994, 107781).address() + 0x92);
	stl::write_thunk_call<ValidLight2>(REL::RelocationID(100997, 107784).address() + REL::Relocate(0x139, 0x12A));
	stl::write_thunk_call<ValidLight3>(REL::RelocationID(101296, 108283).address() + REL::Relocate(0xB7, 0x7E));

	stl::detour_thunk<BSGeometry_Destroy>(REL::RelocationID(69535, 70936));

	logger::info("[LLF] Installed hooks");
}

void LightLimitFix::Hooks::InstallLocalShadows()
{
	stl::detour_thunk<CalculateActiveShadowCasterLights>(REL::RelocationID(100419, 107137));
	stl::write_vfunc<0x10, BSShadowParabolicLight_UpdateCamera>(RE::VTABLE_BSShadowParabolicLight[0]);
	stl::write_vfunc<0x10, BSShadowFrustumLight_UpdateCamera>(RE::VTABLE_BSShadowFrustumLight[0]);
	stl::detour_thunk<Main_RenderFirstPersonView>(REL::RelocationID(100411, 107129));

	const auto enableLightCall = REL::RelocationID(100419, 107137).address() + Util::VersionedRelocation::Select(0x259, 0x259, 0x239);
	if (Util::VersionedRelocation::IsCallHookedByPlugin(enableLightCall) || Util::VersionedRelocation::IsCallTo(enableLightCall, REL::RelocationID(99708, 106342).address())) {
		stl::write_thunk_call<ShadowSceneNode_EnableLight>(enableLightCall);
		globals::features::lightLimitFix.localShadowPinInstalled = true;
	} else {
		logger::warn("[LLF] Unexpected code at the shadow light enable call, flickering shadows are not pinned");
	}

	logger::info("[LLF] Installed local shadow hooks");
}

#undef I18N_KEY_PREFIX
