#include "WeightPaint.h"

#include "Globals.h"
#include "State.h"

namespace WeightPaint
{
	// Written by the exported API (any thread), read per draw on the render
	// thread. The mask bits select bone palette slots of the target draw.
	static std::mutex g_lock;
	static const RE::BSGeometry* g_target = nullptr;
	static std::uint32_t g_mask[4] = {};

	static void BSLightingShader_SetupGeometry(RE::BSRenderPass* a_pass)
	{
		auto& data = globals::state->permutationData;
		data.ExtraFeatureDescriptor &= ~static_cast<std::uint32_t>(State::ExtraFeatureDescriptors::WeightPaint);

		std::lock_guard lock(g_lock);
		if (g_target && a_pass->geometry == g_target) {
			data.ExtraFeatureDescriptor |= static_cast<std::uint32_t>(State::ExtraFeatureDescriptors::WeightPaint);
			std::memcpy(data.WeightPaintMask, g_mask, sizeof(g_mask));
		}
	}

	struct SetupGeometryHook
	{
		static void thunk(RE::BSShader* a_this, RE::BSRenderPass* a_pass, std::uint32_t a_renderFlags)
		{
			BSLightingShader_SetupGeometry(a_pass);
			func(a_this, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void Install()
	{
		stl::write_vfunc<0x6, SetupGeometryHook>(RE::VTABLE_BSLightingShader[0]);
		logger::info("[WeightPaint] Installed BSLightingShader SetupGeometry hook");
	}
}

extern "C" __declspec(dllexport) void CSWeightPaint_SetTarget(const void* a_geometry, const std::uint32_t* a_mask)
{
	std::lock_guard lock(WeightPaint::g_lock);
	WeightPaint::g_target = static_cast<const RE::BSGeometry*>(a_geometry);
	if (a_mask) {
		std::memcpy(WeightPaint::g_mask, a_mask, sizeof(WeightPaint::g_mask));
	} else {
		std::memset(WeightPaint::g_mask, 0, sizeof(WeightPaint::g_mask));
	}
}

extern "C" __declspec(dllexport) void CSWeightPaint_Clear()
{
	std::lock_guard lock(WeightPaint::g_lock);
	WeightPaint::g_target = nullptr;
	std::memset(WeightPaint::g_mask, 0, sizeof(WeightPaint::g_mask));
}
