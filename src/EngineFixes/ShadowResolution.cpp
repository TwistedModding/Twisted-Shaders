#include "ShadowResolution.h"

#include "Globals.h"
#include "Utils/D3D.h"

namespace
{
	// The directional-shadow depth-stencil targets, both sized from the cascade viewport
	// (gCachedShadowMapResolution2, read only in UpdateCamera): the cascade shadowmaps and
	// the volumetric-lighting shadowmaps, which the engine renders from the same cascade
	// descriptors. Scaling both by one ratio preserves whatever size relationship they have.
	//
	// kSHADOWMAPS (focus/spot shadows, target 4) is deliberately NOT here: its viewport is
	// independent of this global, and Light Limit Fix's shadow-caster manager replaces that
	// target's depth-stencil views with its own -- recreating it would release views LLF
	// still holds and crash. Focus/spot shadows keep their boot resolution.
	//
	// Ordered larger-first so a failed (out-of-memory) allocation aborts before the smaller
	// target is touched, never leaving the two mismatched.
	constexpr RE::RENDER_TARGET_DEPTHSTENCIL kShadowTargets[] = {
		RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM,
		RE::RENDER_TARGET_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM,
	};

	// Derives the depth-stencil-view, shader-resource, and (optional) stencil SRV formats
	// from a depth texture's typeless format. Returns false for a format we don't handle.
	bool DeriveDepthFormats(DXGI_FORMAT a_typeless, DXGI_FORMAT& a_dsv, DXGI_FORMAT& a_srv, DXGI_FORMAT& a_stencilSrv)
	{
		a_stencilSrv = DXGI_FORMAT_UNKNOWN;
		switch (a_typeless) {
		case DXGI_FORMAT_R24G8_TYPELESS:
			a_dsv = DXGI_FORMAT_D24_UNORM_S8_UINT;
			a_srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			a_stencilSrv = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
			return true;
		case DXGI_FORMAT_R32_TYPELESS:
			a_dsv = DXGI_FORMAT_D32_FLOAT;
			a_srv = DXGI_FORMAT_R32_FLOAT;
			return true;
		case DXGI_FORMAT_R16_TYPELESS:
			a_dsv = DXGI_FORMAT_D16_UNORM;
			a_srv = DXGI_FORMAT_R16_UNORM;
			return true;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			a_dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
			a_srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
			a_stencilSrv = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
			return true;
		default:
			return false;
		}
	}

	template <class T>
	void SafeRelease(T*& p)
	{
		if (p) {
			p->Release();
			p = nullptr;
		}
	}

	// The renderer's stored per-target descriptors {width, height, arraySize, flags}. The
	// shadowmap render viewport is the cascade camera's normalized [0..1] port scaled by
	// THESE dims (not the texture's), so they must track a live resize or the cascades
	// render into the wrong pixel rect of the recreated texture. The depth-stencil desc
	// table's offset inside the bank differs per runtime (AE inserted render targets).
	std::uint32_t* StoredDepthStencilDesc(std::uint32_t a_targetIndex)
	{
		static REL::Relocation<std::uintptr_t> bank{ RELOCATION_ID(524970, 411451) };
		const std::uintptr_t descTable = bank.address() + (REL::Module::IsAE() ? 0xCB0 : 0xC78);
		return reinterpret_cast<std::uint32_t*>(descTable + a_targetIndex * 0x10);
	}
}

bool ShadowResolution::RecreateTarget(std::uint32_t a_targetIndex, std::uint32_t a_width, std::uint32_t a_height)
{
	auto* renderer = globals::game::renderer;
	auto& ds = renderer->GetDepthStencilData().depthStencils[a_targetIndex];
	if (!ds.texture)
		return true;  // target not created (e.g. volumetric lighting disabled) -- nothing to do

	D3D11_TEXTURE2D_DESC desc{};
	ds.texture->GetDesc(&desc);
	if (desc.Width == a_width && desc.Height == a_height)
		return true;

	DXGI_FORMAT dsvFormat, srvFormat, stencilSrvFormat;
	if (!DeriveDepthFormats(desc.Format, dsvFormat, srvFormat, stencilSrvFormat)) {
		logger::warn("ShadowResolution: unsupported depth format {} on target {}; skipping",
			static_cast<int>(desc.Format), a_targetIndex);
		return false;
	}

	const std::uint32_t sliceCount = desc.ArraySize;
	auto* device = globals::d3d::device;

	// Build every new resource into locals first; only swap into the engine once all
	// succeed, so a mid-way failure never leaves a half-recreated target bound.
	D3D11_TEXTURE2D_DESC newDesc = desc;
	newDesc.Width = a_width;
	newDesc.Height = a_height;
	ID3D11Texture2D* newTexture = nullptr;
	if (const auto hr = device->CreateTexture2D(&newDesc, nullptr, &newTexture); FAILED(hr)) {
		logger::warn("ShadowResolution: CreateTexture2D {}x{} failed for target {} (hr=0x{:08X})",
			a_width, a_height, a_targetIndex, static_cast<std::uint32_t>(hr));
		return false;
	}

	ID3D11DepthStencilView* newViews[8] = {};
	ID3D11DepthStencilView* newReadOnlyViews[8] = {};
	ID3D11ShaderResourceView* newDepthSRV = nullptr;
	ID3D11ShaderResourceView* newStencilSRV = nullptr;
	bool ok = true;

	for (std::uint32_t i = 0; i < sliceCount && i < 8 && ok; i++) {
		// Recreate only the slots the engine actually populated.
		if (!ds.views[i] && !ds.readOnlyViews[i])
			continue;

		D3D11_DEPTH_STENCIL_VIEW_DESC vd{};
		vd.Format = dsvFormat;
		vd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
		vd.Texture2DArray.MipSlice = 0;
		vd.Texture2DArray.FirstArraySlice = i;
		vd.Texture2DArray.ArraySize = 1;
		if (ds.views[i]) {
			vd.Flags = 0;
			ok = SUCCEEDED(device->CreateDepthStencilView(newTexture, &vd, &newViews[i]));
		}
		if (ok && ds.readOnlyViews[i]) {
			vd.Flags = D3D11_DSV_READ_ONLY_DEPTH | (stencilSrvFormat != DXGI_FORMAT_UNKNOWN ? D3D11_DSV_READ_ONLY_STENCIL : 0);
			ok = SUCCEEDED(device->CreateDepthStencilView(newTexture, &vd, &newReadOnlyViews[i]));
		}
	}

	if (ok && ds.depthSRV) {
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = srvFormat;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		sd.Texture2DArray.MostDetailedMip = 0;
		sd.Texture2DArray.MipLevels = 1;
		sd.Texture2DArray.FirstArraySlice = 0;
		sd.Texture2DArray.ArraySize = sliceCount;
		ok = SUCCEEDED(device->CreateShaderResourceView(newTexture, &sd, &newDepthSRV));
	}
	if (ok && ds.stencilSRV && stencilSrvFormat != DXGI_FORMAT_UNKNOWN) {
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = stencilSrvFormat;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		sd.Texture2DArray.MostDetailedMip = 0;
		sd.Texture2DArray.MipLevels = 1;
		sd.Texture2DArray.FirstArraySlice = 0;
		sd.Texture2DArray.ArraySize = sliceCount;
		ok = SUCCEEDED(device->CreateShaderResourceView(newTexture, &sd, &newStencilSRV));
	}

	if (!ok) {
		for (auto*& v : newViews)
			SafeRelease(v);
		for (auto*& v : newReadOnlyViews)
			SafeRelease(v);
		SafeRelease(newDepthSRV);
		SafeRelease(newStencilSRV);
		SafeRelease(newTexture);
		logger::warn("ShadowResolution: view creation failed for target {}; keeping old resolution", a_targetIndex);
		return false;
	}

	// Commit: release the old resources (D3D11 keeps any still referenced by in-flight GPU
	// work alive until it drains) and publish the new ones. The engine and CS features
	// re-read these pointers from this struct every frame, so none is cached raw.
	for (std::uint32_t i = 0; i < 8; i++) {
		SafeRelease(ds.views[i]);
		SafeRelease(ds.readOnlyViews[i]);
	}
	SafeRelease(ds.depthSRV);
	SafeRelease(ds.stencilSRV);
	SafeRelease(ds.texture);

	ds.texture = newTexture;
	for (std::uint32_t i = 0; i < 8; i++) {
		ds.views[i] = newViews[i];
		ds.readOnlyViews[i] = newReadOnlyViews[i];
	}
	ds.depthSRV = newDepthSRV;
	ds.stencilSRV = newStencilSRV;

	Util::SetResourceName(ds.texture, "ShadowResolution::DepthTarget[%u]", a_targetIndex);
	return true;
}

void ShadowResolution::Apply()
{
	if (globals::game::isVR)
		return;

	auto* renderer = globals::game::renderer;
	if (!renderer)
		return;
	auto& esram = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM];
	if (!esram.texture)
		return;  // shadow targets not created yet

	if (!viewportResolution) {
		viewportResolution = reinterpret_cast<std::int32_t*>(REL::RelocationID(524993, 411474).address());
		filterResolution = reinterpret_cast<std::int32_t*>(REL::RelocationID(528318, 415268).address());
	}

	if (bootResolution == 0) {
		D3D11_TEXTURE2D_DESC desc{};
		esram.texture->GetDesc(&desc);
		bootResolution = desc.Width;
		appliedResolution = desc.Width;

		// Verify the stored-descriptor table location against the real boot texture before
		// ever writing through it: on an executable build where the bank layout differs,
		// live resolution changes are disabled instead of corrupting renderer state.
		const auto* stored = StoredDepthStencilDesc(RE::RENDER_TARGET_DEPTHSTENCIL::kSHADOWMAPS_ESRAM);
		descTableUsable = stored[0] == desc.Width && stored[1] == desc.Height;
		if (!descTableUsable)
			logger::warn(
				"ShadowResolution: stored target desc mismatch ({}x{} vs texture {}x{}); "
				"live shadow resolution disabled on this executable build",
				stored[0], stored[1], desc.Width, desc.Height);
	}
	if (!descTableUsable)
		return;

	// Resolve the request: 0 = no change requested; <0 = "engine default" = boot resolution.
	std::uint32_t desired = appliedResolution;
	if (pending < 0)
		desired = bootResolution;
	else if (pending > 0)
		desired = static_cast<std::uint32_t>(pending);
	desired = std::clamp(desired, kMinResolution, kMaxResolution);

	if (desired == appliedResolution)
		return;

	// Scale each target from its current size so the volumetric target keeps its ratio.
	const double scale = static_cast<double>(desired) / static_cast<double>(appliedResolution);
	bool ok = true;
	for (const auto target : kShadowTargets) {
		auto& ds = renderer->GetDepthStencilData().depthStencils[target];
		if (!ds.texture)
			continue;
		D3D11_TEXTURE2D_DESC desc{};
		ds.texture->GetDesc(&desc);
		const auto w = std::max(1u, static_cast<std::uint32_t>(std::lround(desc.Width * scale)));
		const auto h = std::max(1u, static_cast<std::uint32_t>(std::lround(desc.Height * scale)));
		ok = RecreateTarget(static_cast<std::uint32_t>(target), w, h) && ok;
	}

	if (!ok) {
		// Give up on this request rather than re-attempting a failing (likely out-of-memory)
		// allocation every frame. Because the largest target is resized first, a failure
		// here means nothing was resized, so the engine keeps rendering at appliedResolution.
		pending = 0;
		return;
	}

	// Publish the new size to the renderer's stored target descriptors: the shadowmap
	// viewport is the cascade camera's normalized port scaled by these dims, so leaving
	// them stale renders every cascade into the wrong pixel rect of the resized texture
	// (the "broken cascades" failure). Use each target's real texture size (the VL target
	// is a fraction of the cascade target).
	for (const auto target : kShadowTargets) {
		auto& ds = renderer->GetDepthStencilData().depthStencils[target];
		if (!ds.texture)
			continue;
		D3D11_TEXTURE2D_DESC desc{};
		ds.texture->GetDesc(&desc);
		auto* stored = StoredDepthStencilDesc(static_cast<std::uint32_t>(target));
		stored[0] = desc.Width;
		stored[1] = desc.Height;
	}

	// Point both cached copies at the concrete new size: the viewport copy so UpdateCamera
	// sizes next frame's cascade rects to the new texture, the filter copy so the shader's
	// PCF texel radius matches (and so a -1 "default" request resolves to a real number).
	if (viewportResolution)
		*viewportResolution = static_cast<std::int32_t>(desired);
	if (filterResolution)
		*filterResolution = static_cast<std::int32_t>(desired);

	logger::info("ShadowResolution: {} -> {}", appliedResolution, desired);
	appliedResolution = desired;
}
