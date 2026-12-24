#include "GPUShadows.h"

#include "Features/InteriorSun.h"
#include "Globals.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <algorithm>

#define I18N_KEY_PREFIX "feature.gpu_shadows."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GPUShadows::Settings,
	Enabled)

namespace
{
	// BSShaderAccumulator's shadow map finish handler draws only the shapes that cast into volumetric lighting
	constexpr uint32_t kVolumetricLightingMaps = 0x100;

	constexpr uint32_t kCullNone = 0;
	constexpr uint32_t kCullBack = RE::BSGraphics::RasterStateCullMode::RASTER_STATE_CULL_MODE_BACK;

	/**
	 * @brief Commits the bound shadow map, its clear, viewport, raster state, textures and samplers. The compute variant leaves
	 * the vertex layout, which belongs to the engine's current shader, for the engine's next draw.
	 */
	void CommitState(bool a_compute)
	{
		static REL::Relocation<void (*)(bool)> func{ REL::RelocationID(75580, 77386) };
		func(a_compute);
	}

	/** @brief The engine's culling volume of a cascade. Without one, everything in the sun's reach is drawn. */
	ShadowScene::CullVolume GetCascadeVolume(const RE::BSCullingProcess* a_process)
	{
		ShadowScene::CullVolume result;
		if (!a_process || !a_process->doCustomCullPlanes)
			return result;
		const auto& planes = a_process->customCullPlanes;
		for (size_t i = 0; i < result.planes.size(); ++i) {
			const auto& plane = planes.cullingPlanes[i];
			result.planes[i] = { plane.normal.x, plane.normal.y, plane.normal.z, plane.constant };
		}
		result.activePlanes = planes.activePlanes.underlying();
		return result;
	}

	/** @brief The half of a local light's reach that one of its maps covers. @param a_side 1 in front of the light, -1 behind it. */
	ShadowScene::CullVolume GetLocalVolume(const RE::NiCamera& a_camera, float a_radius, float a_side)
	{
		// The paraboloid pixel shader keeps what is up to a unit behind the light
		constexpr float kMargin = 1.0f;

		const auto& eye = a_camera.world.translate;
		const auto& rotation = a_camera.world.rotate.entry;
		const RE::NiPoint3 forward{ rotation[0][0] * a_side, rotation[1][0] * a_side, rotation[2][0] * a_side };
		ShadowScene::CullVolume result;
		result.planes[0] = { forward.x, forward.y, forward.z, forward.Dot(eye) - kMargin };
		result.activePlanes = 1;
		result.reach = { eye.x, eye.y, eye.z, a_radius };
		return result;
	}
}

struct GPUShadows::Hooks
{
	/** @brief Gathers what the sun may light: its jobs list whole objects, which CullLight then walks for each cascade. */
	struct CollectSun
	{
		static void thunk(RE::BSShadowDirectionalLight* a_sun, RE::BSTArray<RE::BSTArray<RE::NiPointer<RE::NiAVObject>>>& a_jobs, RE::BSTArray<RE::NiPointer<RE::NiAVObject>>& a_nodes)
		{
			auto& self = globals::features::gpuShadows;
			self.BeginCull(*a_sun);
			func(a_sun, a_jobs, a_nodes);
			self.cullLight.store(nullptr, std::memory_order_release);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief A light's cull for each of its maps, which runs on the calling thread from start to end. */
	template <class T>
	struct CullLight
	{
		static void thunk(T* a_light, uint32_t& a_lightCount, uint32_t a_maskChannel, RE::NiAVObject* a_scene)
		{
			auto& self = globals::features::gpuShadows;
			const bool active = std::is_same_v<T, RE::BSShadowDirectionalLight> ? self.ResumeCull(*a_light) : self.BeginCull(*a_light);
			func(a_light, a_lightCount, a_maskChannel, a_scene);
			if (active)
				self.EndCull(*a_light);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief BSFadeNode::OnVisible, which every kind of object root goes through on its way to its children. */
	struct VisitRoot
	{
		static void thunk(RE::BSFadeNode* a_node, RE::NiCullingProcess& a_process, int32_t a_alphaGroup)
		{
			auto& self = globals::features::gpuShadows;
			if (!self.IsTakenCull(a_process) || !self.registry.TakeRoot(a_node))
				func(a_node, a_process, a_alphaGroup);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief AppendNonAccum: adds what is visible to the cull's list, whole objects while the sun's are gathered. */
	template <class T>
	struct Append
	{
		static void thunk(T* a_process, RE::NiAVObject& a_object, int32_t a_alphaGroup)
		{
			auto& self = globals::features::gpuShadows;
			if (!self.IsTakenCull(*a_process) || !self.registry.Take(a_object))
				func(a_process, a_object, a_alphaGroup);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <class T>
	struct Destroy
	{
		static T* thunk(T* a_object, uint32_t a_flags)
		{
			auto& self = globals::features::gpuShadows;
			if (self.tracking.load(std::memory_order_acquire))
				self.registry.OnDestroyed(a_object);
			return func(a_object, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief The accumulator's finish handler for every shadow render mode: draws its passes into the bound map. */
	struct RenderShadowGeometry
	{
		static void thunk(RE::BSShaderAccumulator* a_accumulator, uint32_t a_flags)
		{
			globals::features::gpuShadows.DrawShadowMap(a_accumulator, a_flags);
			func(a_accumulator, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
};

std::pair<std::string, std::vector<std::string>> GPUShadows::GetFeatureSummary()
{
	return {
		T(TKEY("description"), "Keeps the objects that cast shadows on the graphics card and lets it decide what to draw, so the processor has much less to prepare."),
		{ T(TKEY("key_feature_1"), "Still objects skip the game's shadow culling and preparation"),
			T(TKEY("key_feature_2"), "Moving objects and characters are drawn the same way"),
			T(TKEY("key_feature_3"), "Objects of all kinds share a handful of draw calls in each shadow map") }
	};
}

void GPUShadows::LoadSettings(json& a_json)
{
	settings = a_json;
}

void GPUShadows::SaveSettings(json& a_json)
{
	a_json = settings;
}

void GPUShadows::RestoreDefaultSettings()
{
	settings = {};
}

void GPUShadows::PostPostLoad()
{
	// Both take over shadow map rendering
	if (GetModuleHandleW(L"FasterShadows.dll")) {
		conflictMessage = T(TKEY("faster_shadows_conflict"), "Faster Shadows is installed and manages the game's shadow maps itself, so GPU Shadows stays off.");
		logger::info("[GPU Shadows] {}", conflictMessage);
		return;
	}
	stl::detour_thunk<Hooks::CollectSun>(REL::RelocationID(101498, 108492));
	stl::detour_thunk<Hooks::VisitRoot>(REL::RelocationID(98848, 105485));
	stl::detour_thunk<Hooks::RenderShadowGeometry>(REL::RelocationID(99947, 106592));
	stl::write_vfunc<0x9, Hooks::CullLight<RE::BSShadowDirectionalLight>>(RE::VTABLE_BSShadowDirectionalLight[0]);
	// SPS keeps the maps of still lights and picks what to redraw from the engine's passes
	takesLocalLights = !GetModuleHandleW(L"SPS.dll");
	if (takesLocalLights) {
		stl::write_vfunc<0x9, Hooks::CullLight<RE::BSShadowFrustumLight>>(RE::VTABLE_BSShadowFrustumLight[0]);
		stl::write_vfunc<0x9, Hooks::CullLight<RE::BSShadowParabolicLight>>(RE::VTABLE_BSShadowParabolicLight[0]);
	}
	stl::write_vfunc<0x19, Hooks::Append<RE::BSGeometryListCullingProcess>>(RE::VTABLE_BSGeometryListCullingProcess[0]);
	stl::write_vfunc<0x19, Hooks::Append<RE::BSCullingProcess>>(RE::VTABLE_BSCullingProcess[0]);
	stl::write_vfunc<0x19, Hooks::Append<RE::BSParabolicCullingProcess>>(RE::VTABLE_BSParabolicCullingProcess[0]);
	stl::write_vfunc<0x0, Hooks::Destroy<RE::BSTriShape>>(RE::VTABLE_BSTriShape[0]);
	stl::write_vfunc<0x0, Hooks::Destroy<RE::BSFadeNode>>(RE::VTABLE_BSFadeNode[0]);
	stl::write_vfunc<0x0, Hooks::Destroy<RE::BSLeafAnimNode>>(RE::VTABLE_BSLeafAnimNode[0]);
	stl::write_vfunc<0x0, Hooks::Destroy<RE::BSTreeNode>>(RE::VTABLE_BSTreeNode[0]);
	logger::info("[GPU Shadows] Installed hooks");
}

void GPUShadows::SetupResources()
{
	CompileShaders();
}

void GPUShadows::ClearShaderCache()
{
	CompileShaders();
}

void GPUShadows::CompileShaders()
{
	failed = false;
	if (conflictMessage.empty() && !renderer.Compile())
		logger::error("[GPU Shadows] Shaders failed to compile, shadow maps stay on the game's path");
}

bool GPUShadows::ShouldRun() const
{
	return settings.Enabled && !failed && renderer.IsReady() && globals::shaderCache->IsEnabled();
}

bool GPUShadows::BeginCull(RE::BSShadowLight& a_light)
{
	if (!ShouldRun()) {
		lights.clear();
		frameOpen = false;
		if (tracking.exchange(false))
			registry.Clear();
		return false;
	}
	ZoneScopedN("GPUShadows Registry");
	const Profiler::ScopedPass timing(*globals::profiler, "GPUShadows::Registry");
	// The last cull's maps may never have been drawn
	if (!frameOpen || openFrame != globals::state->frameCount || std::ranges::contains(lights, &a_light)) {
		tracking.store(true, std::memory_order_release);
		lights.clear();
		registry.BeginFrame();
		frameOpen = true;
		openFrame = globals::state->frameCount;
		uploaded = false;
	}
	lights.push_back(&a_light);
	registry.BeginView(&a_light);
	cullLight.store(&a_light, std::memory_order_release);
	return true;
}

bool GPUShadows::ResumeCull(RE::BSShadowLight& a_light)
{
	if (!std::ranges::contains(lights, &a_light))
		return false;
	registry.BeginView(&a_light);
	cullLight.store(&a_light, std::memory_order_release);
	return true;
}

void GPUShadows::EndCull(RE::BSShadowLight& a_light)
{
	cullLight.store(nullptr, std::memory_order_release);
	// Each of the sun's maps has a bit, a local light has one for both
	const auto& maps = a_light.GetRuntimeData().shadowmapDescriptors;
	const auto count = std::min(maps.size(), a_light.GetIsDirectionalLight() ? a_light.shadowMapCount : 1u);
	uint32_t mask = 0;
	for (uint32_t i = 0; i < count; ++i) {
		if (const auto* accumulator = maps[i].shaderAccumulator.get())
			mask |= accumulator->GetFlatRuntimeData()->flagOverrideMask;
	}
	registry.EndView(mask);
}

bool GPUShadows::IsTakenCull(const RE::NiCullingProcess& a_process) const
{
	auto* light = cullLight.load(std::memory_order_acquire);
	if (!light)
		return false;
	const auto* camera = a_process.camera;
	if (std::ranges::any_of(light->GetRuntimeData().shadowmapDescriptors, [&](const auto& a_map) { return a_map.camera.get() == camera; }))
		return true;
	return light->GetIsDirectionalLight() &&
	       static_cast<RE::BSShadowDirectionalLight*>(light)->GetShadowDirectionalLightRuntimeData().fullFrustumCamera.get() == camera;
}

void GPUShadows::PostShadowMaps()
{
	lights.clear();
	// Keeps hearing about destroyed objects while no light casts shadows
	if (!std::exchange(frameOpen, false) && tracking)
		registry.BeginFrame();
}

void GPUShadows::DrawShadowMap(const RE::BSShaderAccumulator* a_accumulator, uint32_t a_flags)
{
	if (failed || openFrame != globals::state->frameCount)
		return;
	for (auto* light : lights) {
		const auto& maps = light->GetRuntimeData().shadowmapDescriptors;
		const auto map = std::ranges::find(maps, a_accumulator, [](const auto& a_map) { return a_map.shaderAccumulator.get(); });
		if (map == maps.end())
			continue;
		if (const auto* view = registry.FindView(light); view && !view->casters.batches.empty())
			DrawCasters(*view, *light, *map, a_flags & kVolumetricLightingMaps);
		return;
	}
}

void GPUShadows::DrawCasters(const ShadowScene::SceneRegistry::View& a_view, RE::BSShadowLight& a_light, const Descriptor& a_map, bool a_volumetric)
{
	using namespace ShadowScene;
	const bool paraboloid = a_light.GetIsParabolicLight();
	const bool local = paraboloid || a_light.GetIsFrustumLight();
	const bool windows = !local && globals::features::interiorSun.BindWindowEntries();
	const auto sunProjection = windows ? Projection::kWindowCascade : Projection::kCascade;
	const auto projection = paraboloid ? Projection::kParaboloid : (local ? Projection::kSpot : sunProjection);
	// Local lights have no separate volumetric maps, and draw those casters with the rest
	const auto set = local ? CasterSet::kAll : (a_volumetric ? CasterSet::kVolumetricOnly : CasterSet::kShadowCasters);
	if (!local && !std::ranges::any_of(a_view.casters.batches, [&](uint32_t a_batch) { return registry.Batch(a_batch).volumetricOnly == a_volumetric; }))
		return;

	try {
		if (!std::exchange(uploaded, true)) {
			const Profiler::ScopedPass timing(*globals::profiler, "GPUShadows::Upload");
			registry.Upload(renderer);
		}
		CullVolume volume;
		if (local) {
			const float radius = a_light.light->GetLightRuntimeData().radius.x;
			// The second map of a point light is the half behind it
			const float side = &a_map == &a_light.GetRuntimeData().shadowmapDescriptors[0] ? 1.0f : -1.0f;
			volume = GetLocalVolume(*a_map.camera, radius, side);
			if (paraboloid)
				renderer.SetParaboloid(1.0f / radius, side);
		} else {
			volume = GetCascadeVolume(a_map.cullingProcess);
		}

		const auto draw = [&](const ViewCasters& a_casters) {
			std::string target;
			if (globals::profiler->IsActive()) {
				if (local) {
					target = paraboloid ? "Point" : "Spot";
					target += &a_casters == &a_view.moving ? "Moving" : &a_casters == &someCasters ? "Still" : "All";
				} else {
					target = a_volumetric ? "Volumetric" : windows ? "Window" : "Sun";
					target += std::to_string(&a_map - &a_light.GetRuntimeData().shadowmapDescriptors[0]);
				}
			}
			{
				ZoneScopedN("GPUShadows Cull");
				TracyD3D11Zone(globals::state->tracyCtx, "GPUShadows Cull");
				const Profiler::ScopedPass timing(*globals::profiler, "GPUShadows::Cull" + target);
				renderer.Cull(registry.Pool(), a_casters, volume, set);
			}
			ZoneScopedN("GPUShadows Draw");
			TracyD3D11Zone(globals::state->tracyCtx, "GPUShadows Draw");
			const Profiler::ScopedPass timing(*globals::profiler, "GPUShadows::Draw" + target);
			DrawBatches(a_casters, projection, set);
		};

		if (windows) {
			someCasters = a_view.casters;
			for (const auto* pane : globals::features::interiorSun.GetMappedPanes())
				registry.Exclude(pane, someCasters);
			draw(someCasters);
		} else if (!local || layers == Layers::kAll) {
			draw(a_view.casters);
		} else {
			if (layers == Layers::kStillFirst) {
				someCasters = a_view.casters;
				for (size_t i = 0; i < someCasters.bits.size(); ++i)
					someCasters.bits[i] &= ~a_view.moving.bits[i];
				draw(someCasters);
				stillDrawn();
			}
			if (!a_view.moving.batches.empty())
				draw(a_view.moving);
			else
				CommitState(true);
		}
	} catch (const std::exception& e) {
		logger::error("[GPU Shadows] Returning to the game's path: {}", e.what());
		failed = true;
	}
}

std::optional<uint64_t> GPUShadows::GetStillKey(const RE::BSShadowLight& a_light) const
{
	if (failed || !ShouldRun() || openFrame != globals::state->frameCount || !std::ranges::contains(lights, &a_light))
		return std::nullopt;
	const auto* view = registry.FindView(&a_light);
	if (!view || !view->stillKey)
		return std::nullopt;
	return view->stillKey + globals::features::interiorSun.ForcesDoubleSided();
}

void GPUShadows::SetLayers(Layers a_layers, std::function<void()> a_stillDrawn)
{
	layers = a_layers;
	stillDrawn = std::move(a_stillDrawn);
}

void GPUShadows::DrawBatches(const ShadowScene::ViewCasters& a_casters, ShadowScene::Projection a_projection, ShadowScene::CasterSet a_set)
{
	auto* context = globals::d3d::context;
	auto* shadowState = globals::game::shadowState;
	auto& state = shadowState->GetRuntimeData();
	if (state.topology != REX::W32::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
		state.topology = REX::W32::D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		state.stateUpdateFlags.set(RE::BSGraphics::DIRTY_PRIMITIVE_TOPO);
	}

	const auto setCullMode = [&](uint32_t a_mode) {
		if (state.rasterStateCullMode == a_mode)
			return;
		state.rasterStateCullMode = a_mode;
		state.stateUpdateFlags.set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
	};
	// The performance overlay files each draw, and the time since the one before, under the current shader's type
	auto*& currentShader = globals::state->currentShader;
	const SKSE::stl::scope_exit restoreShader([&currentShader, engineShader = currentShader]() noexcept { currentShader = engineShader; });
	currentShader = RE::BSUtilityShader::GetSingleton();

	const auto engineCullMode = state.rasterStateCullMode;
	const bool doubleSided = globals::features::interiorSun.ForcesDoubleSided();
	const bool volumetric = a_set == ShadowScene::CasterSet::kVolumetricOnly;
	for (const auto batch : a_casters.batches) {
		const auto& key = registry.Batch(batch);
		if (a_set != ShadowScene::CasterSet::kAll && key.volumetricOnly != volumetric)
			continue;
		const bool twoSided = doubleSided ? key.twoSidedIndoors : volumetric || key.twoSided;
		setCullMode(twoSided ? kCullNone : kCullBack);
		if (key.texture) {
			shadowState->SetPSTexture(0, key.texture->rendererTexture);
			shadowState->SetPSTextureAddressMode(0, static_cast<RE::BSGraphics::TextureAddressMode>(key.clampMode));
			shadowState->SetPSTextureFilterMode(0, RE::BSGraphics::TextureFilterMode::kAnisotropic);
		}
		CommitState(true);
		renderer.BindDraw(registry.Pool(), a_projection, key.texture != nullptr);
		renderer.Draw(batch);
	}

	// Hand back the shaders the engine believes are bound, and have it rebind its vertex layout. It sets the cull mode
	// for two-sided shapes only.
	renderer.UnbindDraw();
	setCullMode(engineCullMode);
	const auto* vertexShader = *globals::game::currentVertexShader;
	const auto* pixelShader = *globals::game::currentPixelShader;
	context->VSSetShader(vertexShader ? reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader) : nullptr, nullptr, 0);
	context->PSSetShader(pixelShader ? reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader) : nullptr, nullptr, 0);
	state.stateUpdateFlags.set(RE::BSGraphics::DIRTY_VERTEX_DESC);
}

void GPUShadows::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Draws the shadows of the sun, the moon, torches and other lights from a copy of the scene on the graphics card. Off, the game prepares every object on its own."));
	}
	if (!takesLocalLights)
		ImGui::TextWrapped("%s", T(TKEY("sps_local_lights"), "SPS is installed and keeps the shadows of torches and other lights itself, so only the sun and the moon are drawn this way."));
}

json GPUShadows::GetStatistics() const
{
	const auto& stats = registry.LastStats();
	return {
		{ "active", tracking.load() },
		{ "lights", stats.lights },
		{ "casters", stats.casters },
		{ "batches", stats.batches },
		{ "updates", stats.updates },
		{ "residentRoots", registry.ResidentRoots() },
		{ "instances", registry.InstanceCount() },
		{ "meshes", registry.Pool().MeshCount() },
		{ "bytes", registry.Pool().Bytes() + renderer.Bytes() }
	};
}

void GPUShadows::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	const auto& stats = registry.LastStats();
	constexpr float kMegabyte = 1024.0f * 1024.0f;
	ImGui::Text(T(TKEY("debug_drawn"), "Objects drawn: %u in %u batches for %u lights"), stats.casters, stats.batches, stats.lights);
	ImGui::Text(T(TKEY("debug_updates"), "Transforms uploaded: %u"), stats.updates);
	ImGui::Text(T(TKEY("debug_scene"), "Known: %zu parts of %zu meshes, %zu whole objects"), registry.InstanceCount(), registry.Pool().MeshCount(), registry.ResidentRoots());
	ImGui::Text(T(TKEY("debug_memory"), "Video memory: %.1f MB"), static_cast<float>(registry.Pool().Bytes() + renderer.Bytes()) / kMegabyte);
}

#undef I18N_KEY_PREFIX
