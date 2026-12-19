#include "Features/LightLimitFix/LightAttach.h"

#include "Features/LightLimitFix.h"
#include "Features/LightLimitFix/LightAttachGate.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <atomic>
#include <cstring>
#include <mutex>

namespace LightAttach
{
	namespace
	{
		// The per-frame dynamic light call: inlined in ShadowSceneNode::ProcessQueuedLights on AE (same offset on 1.6 and 1.7).
		constexpr std::uintptr_t kDynamicEnableCallOffset = 0x6E2;
		// On SE 1.5.97 and VR 1.4.15 the same call sits in ShadowSceneNode::PurgeStaleLights, which the address library does not cover on VR.
		constexpr std::uintptr_t kSePurgeEnableCallRva = 0x12BE843;
		constexpr std::uintptr_t kVrPurgeEnableCallRva = 0x12FC2C3;
		// Longest run of frames an unchanged light skips its walk; the fork measured 600 within 0.4 ms of 60.
		constexpr std::uint32_t kRefreshFrames = 60;

		std::mutex trackerLock;
		LightAttachGate::Tracker tracker;
		std::atomic<bool> tracking{ false };
		std::atomic<bool> installed{ false };
		std::uintptr_t plainLightVtable = 0;

		// Set while the engine attaches the world's lights on this thread
		thread_local bool attachingWorld = false;
		bool skippingLists = false;

		/** @brief Events of the current frame and of the one before. */
		struct FrameCounter
		{
			std::atomic<std::uint32_t> current{ 0 };
			std::uint32_t last = 0;
			void Next() { last = current.exchange(0, std::memory_order_relaxed); }
		};
		FrameCounter skippedLists;
		FrameCounter skippedWalks;
		FrameCounter walks;
		FrameCounter nanoseconds;

		/** @brief Marks this thread as attaching lights of a_node for its lifetime. */
		struct AttachScope
		{
			explicit AttachScope(const RE::ShadowSceneNode* a_node) :
				previous(std::exchange(attachingWorld, skippingLists && a_node == globals::game::smState->shadowSceneNode[0])) {}
			~AttachScope() { attachingWorld = previous; }
			AttachScope(const AttachScope&) = delete;
			AttachScope& operator=(const AttachScope&) = delete;
			bool previous;
		};

		/** @brief The engine's per-frame light work for one scene: attaches new lights and drops removed ones. */
		struct ProcessQueuedLights
		{
			static void thunk(RE::ShadowSceneNode* a_node, void* a_argument)
			{
				if (a_node == globals::game::smState->shadowSceneNode[0]) {
					skippedLists.Next();
					skippedWalks.Next();
					walks.Next();
					nanoseconds.Next();
					const auto& feature = globals::features::lightLimitFix;
					const bool skip = feature.loaded && feature.settings.EnableGPULighting && feature.settings.SkipSurfaceLightLists && globals::shaderCache->IsEnabled();
					if (std::exchange(skippingLists, skip) && !skip) {
						// The engine's own shaders need the lists that were skipped
						for (const auto& light : a_node->GetRuntimeData().activeLights) {
							if (light && light->light)
								a_node->EnableLight(light.get());
						}
					}
				}
				ZoneScopedN("Light Attachment");
				const auto start = std::chrono::steady_clock::now();
				AttachScope scope(a_node);
				func(a_node, a_argument);
				nanoseconds.current.fetch_add(static_cast<std::uint32_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Captures what the attach walk reads from the light and its scene node. */
		LightAttachGate::Signature MakeSignature(RE::ShadowSceneNode& a_node, RE::BSLight& a_light)
		{
			// The engine detaches lights that are dimmer than this
			constexpr float kUnlitFade = 0.05f;

			LightAttachGate::Signature signature{};
			auto* niLight = a_light.light.get();
			signature.state[0] = reinterpret_cast<std::uintptr_t>(niLight);
			signature.state[1] = reinterpret_cast<std::uintptr_t>(a_light.portalGraph);
			signature.state[2] = reinterpret_cast<std::uintptr_t>(a_node.GetRuntimeData().portalGraph);
			const auto& world = a_light.worldTranslate;
			signature.reach = { world.x, world.y, world.z };
			if (niLight) {
				const auto& runtime = niLight->GetLightRuntimeData();
				const auto& position = niLight->world.translate;
				signature.state[3] = niLight->GetFlags().underlying();
				signature.state[4] = runtime.fade < kUnlitFade;
				signature.reach = { world.x, world.y, world.z, position.x, position.y, position.z, runtime.radius.x, runtime.radius.y, runtime.radius.z };
			}
			return signature;
		}

		struct DynamicLightEnable
		{
			static void thunk(RE::ShadowSceneNode* a_node, RE::BSLight* a_light)
			{
				AttachScope scope(a_node);
				auto& feature = globals::features::lightLimitFix;
				// Cell loads reuse light addresses, so tracking restarts after every loading screen.
				if (!feature.loaded || !feature.settings.EnableGPULighting || !feature.settings.SkipRedundantLightAttach || globals::state->isLoadingMenuOpen) {
					if (tracking.exchange(false)) {
						std::lock_guard lock(trackerLock);
						tracker.Clear();
					}
					func(a_node, a_light);
					return;
				}

				// Menu 3D (inventory, books, lockpicking) runs through shadowSceneNode[1], where LLF reads per-geometry light lists.
				if (a_node != globals::game::smState->shadowSceneNode[0]) {
					func(a_node, a_light);
					return;
				}

				// Gates plain BSLights only. A vtable read, not virtual IsShadowLight(): a chained crash-fix guard may yet skip a freed light.
				if (!a_light || *reinterpret_cast<const std::uintptr_t*>(a_light) != plainLightVtable) {
					if (a_light) {
						std::lock_guard lock(trackerLock);
						tracker.Forget(a_light);
					}
					func(a_node, a_light);
					return;
				}

				tracking = true;
				bool walk;
				{
					const auto frame = globals::state->frameCountAtomic.load(std::memory_order_relaxed);
					const auto before = MakeSignature(*a_node, *a_light);
					std::lock_guard lock(trackerLock);
					walk = tracker.ShouldWalk(a_light, before, frame, kRefreshFrames);
				}
				if (!walk) {
					skippedWalks.current.fetch_add(1, std::memory_order_relaxed);
					return;
				}

				walks.current.fetch_add(1, std::memory_order_relaxed);
				func(a_node, a_light);
				const auto after = MakeSignature(*a_node, *a_light);
				std::lock_guard lock(trackerLock);
				tracker.RecordWalk(a_light, after);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool IsSupported()
	{
		return installed.load(std::memory_order_relaxed);
	}

	bool IsUnused(const RE::BSShaderProperty* a_property, RE::BSLight* a_light)
	{
		if (!attachingWorld || a_light->IsShadowLight() || a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned) ||
			a_property->GetRTTI() != globals::rtti::BSLightingShaderPropertyRTTI.get())
			return false;
		skippedLists.current.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	Statistics GetStatistics()
	{
		return { skippedLists.last, walks.last, skippedWalks.last, nanoseconds.last / 1.0e6f };
	}

	void Install()
	{
		stl::detour_thunk<ProcessQueuedLights>(REL::RelocationID(99701, 106335));
		const auto callSite = REL::Module::IsAE() ?
		                          REL::RelocationID(99701, 106335).address() + kDynamicEnableCallOffset :
		                          REL::Offset(REL::Module::IsVR() ? kVrPurgeEnableCallRva : kSePurgeEnableCallRva).address();
		// Another plugin's hook here (e.g. Shadow Scene Node Crash Fix) is kept as the next link, so its guard still runs on walks.
		const bool hooked = Util::VersionedRelocation::IsCallHookedByPlugin(callSite);
		if (!hooked && !Util::VersionedRelocation::IsCallTo(callSite, REL::RelocationID(99708, 106342).address())) {
			logger::warn("[LLF] Light attach gate not applied: unexpected code at the per-frame light enable (unverified runtime)");
			return;
		}
		plainLightVtable = RE::VTABLE_BSLight[0].address();
		stl::write_thunk_call<DynamicLightEnable>(callSite);
		installed = true;
		logger::info("[LLF] Installed light attach gate{}", hooked ? ", chained onto another plugin's hook" : "");
	}
}
