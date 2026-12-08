#include "ShadowResolution.h"

#include "Globals.h"
#include "Utils/D3D.h"

namespace
{
	using DepthStencilData = RE::BSGraphics::DepthStencilData;

	// The sun's cascades and the volumetric lighting copy rendered from the same cascade
	// cameras. kSHADOWMAPS is left alone: its viewport does not come from this setting.
	constexpr RE::RENDER_TARGET_DEPTHSTENCIL kTargets[] = {
		RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM,
		RE::RENDER_TARGET_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM,
	};

	/**
	 * The renderer's stored {width, height} for a depth-stencil target. The engine scales
	 * the cascade camera's normalized port by these, not by the texture's own size.
	 */
	std::uint32_t* StoredTargetSize(RE::RENDER_TARGET_DEPTHSTENCIL a_target)
	{
		static REL::Relocation<std::uintptr_t> renderTargetData{ REL::RelocationID(524970, 411451) };
		const std::uintptr_t table = renderTargetData.address() + (REL::Module::IsAE() ? 0xCB0 : 0xC78);
		return reinterpret_cast<std::uint32_t*>(table + a_target * 0x10);
	}

	void Release(DepthStencilData& a_data)
	{
		const auto release = [](auto*& a_resource) {
			if (a_resource)
				a_resource->Release();
			a_resource = nullptr;
		};
		for (auto*& view : a_data.views)
			release(view);
		for (auto*& view : a_data.readOnlyViews)
			release(view);
		release(a_data.depthSRV);
		release(a_data.stencilSRV);
		release(a_data.texture);
	}
}

bool ShadowResolution::RecreateTarget(RE::RENDER_TARGET_DEPTHSTENCIL a_target, std::uint32_t a_width, std::uint32_t a_height)
{
	auto& current = globals::game::renderer->GetDepthStencilData().depthStencils[a_target];

	D3D11_TEXTURE2D_DESC desc{};
	REX::W32::AsReal(current.texture)->GetDesc(&desc);
	if (desc.Width == a_width && desc.Height == a_height)
		return true;

	auto* device = globals::d3d::device;
	desc.Width = a_width;
	desc.Height = a_height;

	// Everything is built before the engine's copy is touched, so a failure leaves the old target in place.
	DepthStencilData replacement{};
	bool ok = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, REX::W32::AsReal(&replacement.texture)));

	const auto recreateDSV = [&](REX::W32::ID3D11DepthStencilView* a_old, REX::W32::ID3D11DepthStencilView*& a_new) {
		if (!ok || !a_old)
			return;
		D3D11_DEPTH_STENCIL_VIEW_DESC viewDesc{};
		REX::W32::AsReal(a_old)->GetDesc(&viewDesc);
		ok = SUCCEEDED(device->CreateDepthStencilView(REX::W32::AsReal(replacement.texture), &viewDesc, REX::W32::CastTo<::ID3D11DepthStencilView*>(&a_new)));
		if (ok)
			Util::SetResourceName(REX::W32::AsReal(a_new), "ShadowResolution::DepthTarget[%d] DSV", a_target);
	};
	const auto recreateSRV = [&](REX::W32::ID3D11ShaderResourceView* a_old, REX::W32::ID3D11ShaderResourceView*& a_new) {
		if (!ok || !a_old)
			return;
		D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
		REX::W32::AsReal(a_old)->GetDesc(&viewDesc);
		ok = SUCCEEDED(device->CreateShaderResourceView(REX::W32::AsReal(replacement.texture), &viewDesc, REX::W32::AsReal(&a_new)));
		if (ok)
			Util::SetResourceName(REX::W32::AsReal(a_new), "ShadowResolution::DepthTarget[%d] SRV", a_target);
	};

	for (size_t slice = 0; slice < std::size(current.views); slice++) {
		recreateDSV(current.views[slice], replacement.views[slice]);
		recreateDSV(current.readOnlyViews[slice], replacement.readOnlyViews[slice]);
	}
	recreateSRV(current.depthSRV, replacement.depthSRV);
	recreateSRV(current.stencilSRV, replacement.stencilSRV);

	if (!ok) {
		logger::warn("[Shadow Resolution] Failed to create a {}x{} shadowmap for target {}", a_width, a_height, static_cast<int>(a_target));
		Release(replacement);
		return false;
	}

	Util::SetResourceName(REX::W32::AsReal(replacement.texture), "ShadowResolution::DepthTarget[%d]", a_target);
	Release(current);
	current = replacement;
	return true;
}

void ShadowResolution::Apply()
{
	auto* renderer = globals::game::renderer;
	if (!renderer)
		return;
	auto& depthStencils = renderer->GetDepthStencilData().depthStencils;
	auto* cascades = depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].texture;
	if (!cascades)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	if (bootResolution == 0) {
		REX::W32::AsReal(cascades)->GetDesc(&desc);
		bootResolution = appliedResolution = desc.Width;

		const auto* stored = StoredTargetSize(RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM);
		usable = stored[0] == desc.Width && stored[1] == desc.Height;
		if (!usable)
			logger::warn("[Shadow Resolution] Stored shadowmap size not found on this executable; live resolution changes are disabled");
	}
	if (!usable || pending == 0)
		return;

	const auto desired = pending < 0 ? bootResolution : std::clamp(static_cast<std::uint32_t>(pending), kMinResolution, kMaxResolution);
	if (desired == appliedResolution)
		return;

	// The volumetric lighting array is a fraction of the cascade array; one scale keeps the ratio.
	const double scale = static_cast<double>(desired) / appliedResolution;
	const auto scaled = [scale](std::uint32_t a_size) { return std::max(1u, static_cast<std::uint32_t>(std::lround(a_size * scale))); };

	bool resized = true;
	for (const auto target : kTargets) {
		auto& depthStencil = depthStencils[target];
		if (!depthStencil.texture)
			continue;
		REX::W32::AsReal(depthStencil.texture)->GetDesc(&desc);
		resized = RecreateTarget(target, scaled(desc.Width), scaled(desc.Height)) && resized;

		REX::W32::AsReal(depthStencil.texture)->GetDesc(&desc);
		auto* stored = StoredTargetSize(target);
		stored[0] = desc.Width;
		stored[1] = desc.Height;
	}
	// A failed allocation is not retried every frame.
	if (!resized)
		pending = 0;

	REX::W32::AsReal(depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM].texture)->GetDesc(&desc);
	if (desc.Width == appliedResolution)
		return;

	logger::info("[Shadow Resolution] {} -> {}", appliedResolution, desc.Width);
	appliedResolution = desc.Width;

	// The engine's cached setting copy, which scales the shadow mask's PCF texel radius.
	static REL::Relocation<std::int32_t*> filterResolution{ REL::RelocationID(528318, 415268) };
	*filterResolution.get() = static_cast<std::int32_t>(appliedResolution);
}
