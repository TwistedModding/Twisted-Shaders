#include "CustomDoF.h"

#include "Globals.h"
#include "Hooks.h"
#include "State.h"
#include "Util.h"

#include "TargetFocusNG_API.h"

#include <imgui.h>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CustomDoF::Settings,
	Enabled,
	Preset,
	AutoFocus,
	ManualFocusDistance,
	FocusSpeed,
	AutofocusCenterX,
	AutofocusCenterY,
	AutofocusRadius,
	AutofocusNearBias,
	AutofocusSkyReject,
	AutofocusMin,
	AutofocusMax,
	DepthLinearizeRatio,
	HyperFocus,
	NearBlurCurve,
	FarBlurCurve,
	NearBlurStrength,
	FarBlurStrength,
	MaxCoCRadius,
	DownsampleScale,
	BokehIntensity,
	ShapeVertices,
	ShapeQuality,
	ShapeRoundness,
	ShapeRotation,
	ShapeAnamorph,
	GaussianWidth,
	EnableChroma,
	ChromaAmount,
	ChromaMode,
	TargetFocus,
	TargetFocusMulti,
	DisableInMenus,
	DisableInFirstPerson,
	DebugCoC,
	DebugDepth,
	FpsHandCutoff);

namespace
{
	// Clamp every user-facing setting into a safe range. Out-of-range values (huge blur
	// radii, zero/negative scales, < 3 polygon sides) can crash the GPU driver or produce
	// pathological dispatch sizes, so this runs on every load and on the UI path.
	void ValidateSettings(CustomDoF::Settings& s)
	{
		s.Preset = std::clamp(s.Preset, 0, (int)CustomDoF::QualityPreset::kCustom);
		s.ManualFocusDistance = std::clamp(s.ManualFocusDistance, 0.0f, 1.0f);  // normalised depth
		s.FocusSpeed = std::clamp(s.FocusSpeed, 0.1f, 60.0f);
		s.AutofocusCenterX = std::clamp(s.AutofocusCenterX, 0.0f, 1.0f);
		s.AutofocusCenterY = std::clamp(s.AutofocusCenterY, 0.0f, 1.0f);
		s.AutofocusRadius = std::clamp(s.AutofocusRadius, 0.01f, 1.0f);
		s.AutofocusNearBias = std::clamp(s.AutofocusNearBias, 0.001f, 0.5f);
		s.AutofocusSkyReject = std::clamp(s.AutofocusSkyReject, 0.05f, 1.0f);
		s.AutofocusMin = std::clamp(s.AutofocusMin, 0.0f, 1.0f);        // normalised depth
		s.AutofocusMax = std::clamp(s.AutofocusMax, 0.0f, 1.0f);        // normalised depth
		if (s.AutofocusMax < s.AutofocusMin)
			s.AutofocusMax = s.AutofocusMin;  // keep the band non-degenerate
		s.DepthLinearizeRatio = std::clamp(s.DepthLinearizeRatio, 10.0f, 100000.0f);  // far/near
		s.HyperFocus = std::clamp(s.HyperFocus, 0.001f, 1.0f);          // ADOF range
		s.NearBlurCurve = std::clamp(s.NearBlurCurve, 0.01f, 20.0f);    // ADOF range
		s.FarBlurCurve = std::clamp(s.FarBlurCurve, 0.01f, 20.0f);      // ADOF range
		s.NearBlurStrength = std::clamp(s.NearBlurStrength, 0.0f, 4.0f);
		s.FarBlurStrength = std::clamp(s.FarBlurStrength, 0.0f, 4.0f);
		s.MaxCoCRadius = std::clamp(s.MaxCoCRadius, 1.0f, 100.0f);      // ADOF "shape max size"
		s.DownsampleScale = std::clamp(s.DownsampleScale, 0.25f, 1.0f);
		s.BokehIntensity = std::clamp(s.BokehIntensity, 0.0f, 1.0f);
		s.ShapeVertices = std::clamp(s.ShapeVertices, 3, 9);
		s.ShapeQuality = std::clamp(s.ShapeQuality, 2, 25);
		s.ShapeRoundness = std::clamp(s.ShapeRoundness, -1.0f, 1.0f);   // ADOF roundness
		s.ShapeRotation = std::clamp(s.ShapeRotation, 0.0f, 360.0f);
		s.ShapeAnamorph = std::clamp(s.ShapeAnamorph, 0.0f, 1.0f);
		s.GaussianWidth = std::clamp(s.GaussianWidth, 0.0f, 20.0f);
		s.ChromaAmount = std::clamp(s.ChromaAmount, -1.0f, 1.0f);
		s.ChromaMode = std::clamp(s.ChromaMode, 0, 2);
		s.FpsHandCutoff = std::clamp(s.FpsHandCutoff, 0.0f, 0.05f);     // normalised depth
	}
}

std::pair<std::string, std::vector<std::string>> CustomDoF::GetFeatureSummary()
{
	return {
		"Configurable, compute-based depth of field with polygonal bokeh, modelled on "
		"Marty McFly's Advanced Depth of Field. Runs on the upscaled HDR scene before tonemap.",
		{
			"Manual or automatic focus with smooth focus pulls",
			"Target focus on lock-on/dialogue targets via the TargetFocusNG plugin",
			"Half-resolution polygonal bokeh gather (Low/Medium/High presets)",
			"Optional chromatic aberration and circle-of-confusion debug view",
		}
	};
}

void CustomDoF::ApplyPreset(QualityPreset a_preset)
{
	switch (a_preset) {
	case QualityPreset::kLow:
		settings.DownsampleScale = 0.5f;
		settings.ShapeQuality = 4;
		settings.MaxCoCRadius = 12.0f;
		settings.GaussianWidth = 1.0f;
		settings.EnableChroma = false;
		break;
	case QualityPreset::kMedium:
		settings.DownsampleScale = 0.5f;
		settings.ShapeQuality = 5;  // matches Marty's ADOF .ini default
		settings.MaxCoCRadius = 18.0f;
		settings.GaussianWidth = 2.0f;
		settings.EnableChroma = true;
		break;
	case QualityPreset::kHigh:
		settings.DownsampleScale = 0.5f;
		settings.ShapeQuality = 9;
		settings.MaxCoCRadius = 28.0f;
		settings.GaussianWidth = 3.0f;
		settings.EnableChroma = true;
		break;
	default:
		break;
	}
	settings.Preset = (int)a_preset;
}

bool CustomDoF::ShadersOK() const
{
	return focusCS && cocCS && downsampleCS && bokehCS && gaussianCS && compositeCS && chromaCS;
}

void CustomDoF::CompileComputeShaders()
{
	struct ShaderInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* program;
		std::string_view filename;
	};

	const std::array<ShaderInfo, 7> infos = { {
		{ &focusCS, "FocusCS.hlsl" },
		{ &cocCS, "CoCCS.hlsl" },
		{ &downsampleCS, "DownsampleCS.hlsl" },
		{ &bokehCS, "BokehCS.hlsl" },
		{ &gaussianCS, "GaussianCS.hlsl" },
		{ &compositeCS, "CompositeCS.hlsl" },
		{ &chromaCS, "ChromaticAberrationCS.hlsl" },
	} };

	std::vector<std::pair<const char*, const char*>> defines;  // none required

	for (const auto& info : infos) {
		info.program->attach(nullptr);
		auto path = std::filesystem::path("Data\\Shaders\\CustomDoF") / info.filename;
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(
				Util::CompileShader(path.c_str(), defines, "cs_5_0"))) {
			info.program->attach(raw);
		} else {
			logger::warn("[CustomDoF] Failed to compile {}; feature will skip this frame", info.filename);
		}
	}
}

void CustomDoF::ClearShaderCache()
{
	focusCS = nullptr;
	cocCS = nullptr;
	downsampleCS = nullptr;
	bokehCS = nullptr;
	gaussianCS = nullptr;
	compositeCS = nullptr;
	chromaCS = nullptr;
	CompileComputeShaders();
}

void CustomDoF::CreateTextures(uint a_fullWidth, uint a_fullHeight)
{
	auto* context = globals::d3d::context;

	fullWidth = std::max(a_fullWidth, 1u);
	fullHeight = std::max(a_fullHeight, 1u);
	lastDownsampleScale = settings.DownsampleScale;

	const uint halfWidth = std::max((uint)std::lround(fullWidth * settings.DownsampleScale), 1u);
	const uint halfHeight = std::max((uint)std::lround(fullHeight * settings.DownsampleScale), 1u);

	auto makeTex = [&](uint w, uint h, DXGI_FORMAT fmt, const char* name) {
		D3D11_TEXTURE2D_DESC desc{
			.Width = w,
			.Height = h,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = fmt,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		auto tex = eastl::make_unique<Texture2D>(desc, name);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{
			.Format = fmt,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		tex->CreateSRV(srvDesc);

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{
			.Format = fmt,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};
		tex->CreateUAV(uavDesc);
		return tex;
	};

	texCoC = makeTex(fullWidth, fullHeight, DXGI_FORMAT_R16_FLOAT, "CustomDoF::CoC");
	texHalfColor = makeTex(halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "CustomDoF::HalfColor");
	texHalfBokeh = makeTex(halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "CustomDoF::HalfBokeh");
	texHalfTmp = makeTex(halfWidth, halfHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "CustomDoF::HalfTmp");
	texComposite = makeTex(fullWidth, fullHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, "CustomDoF::Composite");

	texFocus[0] = makeTex(1, 1, DXGI_FORMAT_R32_FLOAT, "CustomDoF::FocusA");
	texFocus[1] = makeTex(1, 1, DXGI_FORMAT_R32_FLOAT, "CustomDoF::FocusB");

	// 1x1 CPU-readable copy of the focus value, for the calibration readout in the UI.
	{
		focusStaging = nullptr;
		D3D11_TEXTURE2D_DESC stagingDesc{
			.Width = 1,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_STAGING,
			.BindFlags = 0,
			.CPUAccessFlags = D3D11_CPU_ACCESS_READ,
			.MiscFlags = 0
		};
		globals::d3d::device->CreateTexture2D(&stagingDesc, nullptr, focusStaging.put());
		Util::SetResourceName(focusStaging.get(), "CustomDoF::FocusStaging");
	}

	// Clear focus history so the first frame does not blend against garbage.
	const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	context->ClearUnorderedAccessViewFloat(texFocus[0]->uav.get(), zero);
	context->ClearUnorderedAccessViewFloat(texFocus[1]->uav.get(), zero);
	focusIndex = 0;
}

void CustomDoF::SetupResources()
{
	auto* device = globals::d3d::device;

	dofCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CustomDoFCB>(), "CustomDoF::CB");

	D3D11_SAMPLER_DESC sampDesc{};
	sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.MaxAnisotropy = 1;
	sampDesc.MinLOD = 0;
	sampDesc.MaxLOD = D3D11_FLOAT32_MAX;

	sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampDesc, pointClampSampler.put()));
	Util::SetResourceName(pointClampSampler.get(), "CustomDoF::PointClamp");

	sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampDesc, linearClampSampler.put()));
	Util::SetResourceName(linearClampSampler.get(), "CustomDoF::LinearClamp");

	CompileComputeShaders();

	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (main.texture) {
		D3D11_TEXTURE2D_DESC desc{};
		main.texture->GetDesc(&desc);
		CreateTextures(desc.Width, desc.Height);
	}
}

void CustomDoF::CheckResources()
{
	auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!main.texture)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	main.texture->GetDesc(&desc);

	if (!texComposite || desc.Width != fullWidth || desc.Height != fullHeight ||
		settings.DownsampleScale != lastDownsampleScale) {
		CreateTextures(desc.Width, desc.Height);
	}
}

void CustomDoF::ForceDisableVanillaDoF()
{
	// Prevent the vanilla image-space DoF from stacking on top of ours. Guarded so a
	// missing setting key is a no-op rather than a crash.
	if (auto* coll = globals::game::iniPrefSettingCollection) {
		if (auto* setting = coll->GetSetting("bDoDepthOfField:Imagespace"))
			setting->data.b = false;
	}
}

CustomDoF::CustomDoFCB CustomDoF::BuildConstants() const
{
	CustomDoFCB cbData{};

	const float scale = settings.DownsampleScale;
	const float2 fullRes = { (float)fullWidth, (float)fullHeight };
	const float2 halfRes = { std::floor(fullRes.x * scale), std::floor(fullRes.y * scale) };

	// Colour (kMAIN) is full output resolution. Depth is too when we use the kMAIN depth
	// that UpscaleDepth reconstructed (depthIsFullRes), so sample it 1:1. Only when we
	// fall back to the render-res scene-depth copy do we scale depth UVs by the dynamic
	// ratio to reach the valid top-left render region.
	float2 depthUVScale = { 1.0f, 1.0f };
	if (!depthIsFullRes) {
		float2 renderRes = Util::ConvertToDynamic(fullRes, true);
		depthUVScale = { std::clamp(renderRes.x / std::max(fullRes.x, 1.0f), 0.01f, 1.0f),
			std::clamp(renderRes.y / std::max(fullRes.y, 1.0f), 0.01f, 1.0f) };
	}

	cbData.FullRes = fullRes;
	cbData.RcpFullRes = { 1.0f / std::max(fullRes.x, 1.0f), 1.0f / std::max(fullRes.y, 1.0f) };
	cbData.HalfRes = halfRes;
	cbData.RcpHalfRes = { 1.0f / std::max(halfRes.x, 1.0f), 1.0f / std::max(halfRes.y, 1.0f) };

	// Process the full colour resolution (colour is valid everywhere post-upscale).
	cbData.ActiveWidth = (uint)fullRes.x;
	cbData.ActiveHeight = (uint)fullRes.y;
	cbData.HalfActiveWidth = (uint)halfRes.x;
	cbData.HalfActiveHeight = (uint)halfRes.y;

	// Repurposed: depth UV scale (render res / output res) for sampling render-res depth.
	cbData.DynamicResUVMax = depthUVScale;

	// Auto-focus clamp band (normalised depth). Kept ordered so min <= max.
	cbData.FocusBand = { std::min(settings.AutofocusMin, settings.AutofocusMax),
		std::max(settings.AutofocusMin, settings.AutofocusMax) };
	cbData.FocusNearBias = settings.AutofocusNearBias;
	cbData.FocusSkyReject = settings.AutofocusSkyReject;
	cbData.ManualFocus = settings.ManualFocusDistance;
	cbData.DepthLinearizeRatio = settings.DepthLinearizeRatio;

	cbData.NearBlurCurve = settings.NearBlurCurve;
	cbData.FarBlurCurve = settings.FarBlurCurve;
	cbData.HyperFocus = settings.HyperFocus;
	cbData.NearBlurStrength = settings.NearBlurStrength;

	cbData.FarBlurStrength = settings.FarBlurStrength;
	cbData.MaxCoCRadius = settings.MaxCoCRadius;
	cbData.BokehIntensity = settings.BokehIntensity;
	cbData.ShapeRadius = settings.MaxCoCRadius;

	cbData.ShapeVertices = settings.ShapeVertices;
	cbData.ShapeQuality = settings.ShapeQuality;
	cbData.ShapeCurvature = settings.ShapeRoundness;
	cbData.ShapeRotation = settings.ShapeRotation * 0.0174532925f;  // deg -> rad

	cbData.ShapeAnamorph = settings.ShapeAnamorph;
	cbData.GaussianWidth = settings.GaussianWidth;
	cbData.GaussAxis = { 1.0f, 0.0f };

	cbData.ChromaAmount = settings.ChromaAmount;
	cbData.ChromaMode = settings.ChromaMode;
	cbData.AutofocusCenter = { settings.AutofocusCenterX, settings.AutofocusCenterY };

	cbData.AutofocusRadius = settings.AutofocusRadius;
	const float dt = globals::game::deltaTime ? *globals::game::deltaTime : 0.016f;
	cbData.FocusLerp = std::clamp(settings.FocusSpeed * dt, 0.0f, 1.0f);
	cbData.EnableAutofocus = settings.AutoFocus ? 1u : 0u;
	// Depth view takes precedence over CoC view when both are toggled on.
	cbData.DebugView = settings.DebugDepth ? 2u : (settings.DebugCoC ? 1u : 0u);

	cbData.FpsHandCutoff = settings.FpsHandCutoff;
	cbData.DownsampleScale = scale;
	cbData.FrameIndex = globals::state ? globals::state->frameCount : 0u;
	cbData.CoCAlphaScale = 1.0f;

	cbData.CameraData = Util::GetCameraData();

	// Target focus published by the TargetFocusNG broker (lock-free getters, safe
	// to call on the render thread). Blend 0 disables the override in the shader.
	// Entry 0 (the primary target) racks the focal plane in FocusCS; entries 1..4
	// become additional sharp focal planes in the CoC pass when TargetFocusMulti
	// (split-diopter). A v1 broker DLL returns 0 targets from the bulk getter, so
	// fall back to the single-target API there.
	cbData.TargetFocusDistance = 0.0f;
	cbData.TargetFocusBlend = 0.0f;
	cbData.ExtraFocusDistance = { 0.0f, 0.0f, 0.0f, 0.0f };
	cbData.ExtraFocusBlend = { 0.0f, 0.0f, 0.0f, 0.0f };
	if (settings.TargetFocus && TFNG::API::IsAvailable()) {
		constexpr uint maxTargets = 5;  // primary + 4 extra planes
		float distances[maxTargets]{};
		float blends[maxTargets]{};
		uint count = TFNG::API::GetFocusTargets(distances, blends, maxTargets);
		if (count == 0 && TFNG::API::GetFocusBlend() > 0.0f) {
			distances[0] = TFNG::API::GetFocusDistance();
			blends[0] = TFNG::API::GetFocusBlend();
			count = 1;
		}
		if (count > 0) {
			cbData.TargetFocusDistance = distances[0];
			cbData.TargetFocusBlend = std::clamp(blends[0], 0.0f, 1.0f);
		}
		if (settings.TargetFocusMulti) {
			float* extraDistance = &cbData.ExtraFocusDistance.x;
			float* extraBlend = &cbData.ExtraFocusBlend.x;
			for (uint i = 1; i < count; ++i) {
				extraDistance[i - 1] = distances[i];
				extraBlend[i - 1] = std::clamp(blends[i], 0.0f, 1.0f);
			}
		}
	}

	return cbData;
}

void CustomDoF::Draw()
{
	if (!settings.Enabled || !ShadersOK())
		return;

	auto* state = globals::state;
	auto* ui = globals::game::ui;

	if (settings.DisableInMenus && ui &&
		(ui->GameIsPaused() || (state && (state->isMainMenuOpen || state->isLoadingMenuOpen || state->isMapMenuOpen))))
		return;

	if (settings.DisableInFirstPerson) {
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (camera && camera->IsInFirstPerson())
			return;
	}

	if (recompileFlag) {
		ClearShaderCache();
		recompileFlag = false;
		if (!ShadersOK())
			return;
	}

	CheckResources();
	if (!texComposite || !texCoC || !texHalfBokeh)
		return;

	auto* renderer = globals::game::renderer;
	auto& rtData = renderer->GetRuntimeData();

	// Scene colour source = the render target the tonemap will actually sample (its source RT,
	// supplied by the render-call hook). Defaults to kMAIN but follows the image-space ping-pong,
	// so passes like Refraction that move the scene out of kMAIN don't bypass the blur. Fall back
	// to kMAIN if the chosen RT is missing or not the full output size.
	uint rtIdx = sceneColorRTIndex < (uint)RE::RENDER_TARGETS::kTOTAL ? sceneColorRTIndex : (uint)RE::RENDER_TARGETS::kMAIN;
	auto* scene = &rtData.renderTargets[rtIdx];
	if (!scene->SRV || !scene->texture) {
		scene = &rtData.renderTargets[RE::RENDER_TARGETS::kMAIN];
	} else {
		D3D11_TEXTURE2D_DESC sd{};
		scene->texture->GetDesc(&sd);
		if (sd.Width != fullWidth || sd.Height != fullHeight)
			scene = &rtData.renderTargets[RE::RENDER_TARGETS::kMAIN];
	}
	auto& main = *scene;
	auto* colorSRV = main.SRV;
	auto* colorUAV = main.UAV;

	// Prefer the kMAIN depth: Upscaling::UpscaleDepth reconstructs it to full output
	// resolution (jitter-aware) before we run, so it matches the upscaled colour 1:1 and
	// is temporally stable. Fall back to the render-res scene depth copy if unavailable.
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto* depthSRV = mainDepth.depthSRV;
	depthIsFullRes = depthSRV != nullptr;
	if (!depthSRV)
		depthSRV = Util::GetCurrentSceneDepthSRV(false);

	// colorUAV is only needed for the optional chromatic-aberration pass (guarded separately).
	// The scene RT may legitimately lack a UAV (e.g. kMAIN_COPY when Refraction reroutes the
	// scene there); the rest of the chain reads colorSRV and finishes with a CopyResource, so a
	// missing UAV must NOT skip the whole effect.
	if (!colorSRV || !depthSRV) {
		if (!warnedMissingResources) {
			logger::warn("[CustomDoF] Scene colour/depth resources unavailable; skipping DoF");
			warnedMissingResources = true;
		}
		return;
	}
	warnedMissingResources = false;

	CustomDoFCB cbData = BuildConstants();
	dofCB->Update(cbData);

	// One-time diagnostic: log colour vs depth dimensions and the dynamic-resolution
	// ratio at this hook point, so the actual buffer layout is verifiable from the log.
	static bool loggedDiag = false;
	if (!loggedDiag) {
		loggedDiag = true;
		D3D11_TEXTURE2D_DESC colorDesc{};
		main.texture->GetDesc(&colorDesc);
		D3D11_TEXTURE2D_DESC depthDesc{};
		ID3D11Resource* depthRes = nullptr;
		depthSRV->GetResource(&depthRes);
		if (depthRes) {
			ID3D11Texture2D* depthTex = nullptr;
			if (SUCCEEDED(depthRes->QueryInterface(IID_PPV_ARGS(&depthTex))) && depthTex) {
				depthTex->GetDesc(&depthDesc);
				depthTex->Release();
			}
			depthRes->Release();
		}
		float ratioW = 0.0f, ratioH = 0.0f;
		if (globals::game::graphicsState) {
			auto& rd = globals::game::graphicsState->GetRuntimeData();
			ratioW = rd.dynamicResolutionWidthRatio;
			ratioH = rd.dynamicResolutionHeightRatio;
		}
		logger::info("[CustomDoF] diag: kMAIN {}x{}, depth {}x{}, dynResRatio {:.4f}x{:.4f}, depthUVScale {:.4f}x{:.4f}",
			colorDesc.Width, colorDesc.Height, depthDesc.Width, depthDesc.Height,
			ratioW, ratioH, cbData.DynamicResUVMax.x, cbData.DynamicResUVMax.y);
	}

	auto* context = globals::d3d::context;
	globals::state->BeginPerfEvent("CustomDoF");

	// Dispatch only over the active render region (top-left sub-rect of kMAIN under
	// dynamic resolution / upscaling), so the un-rendered border is never written.
	const uint fullGroupsX = (cbData.ActiveWidth + 7) >> 3;
	const uint fullGroupsY = (cbData.ActiveHeight + 7) >> 3;
	const uint halfGroupsX = (cbData.HalfActiveWidth + 7) >> 3;
	const uint halfGroupsY = (cbData.HalfActiveHeight + 7) >> 3;

	ID3D11Buffer* cb = dofCB->CB();
	ID3D11SamplerState* samplers[2] = { pointClampSampler.get(), linearClampSampler.get() };
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetSamplers(0, 2, samplers);

	ID3D11ShaderResourceView* nullSRVs[3] = { nullptr, nullptr, nullptr };
	ID3D11UnorderedAccessView* nullUAV = nullptr;

	auto unbind = [&]() {
		context->CSSetShaderResources(0, 3, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	};

	// 1) Focus (1x1) — reads depth + previous focus, writes current focus.
	{
		ID3D11ShaderResourceView* srvs[2] = { depthSRV, texFocus[focusIndex ^ 1]->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { texFocus[focusIndex]->uav.get() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(focusCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		unbind();
	}

	// 2) CoC (full res) — signed circle of confusion from the full-res, jitter-stable
	// kMAIN depth (reconstructed by Upscaling::UpscaleDepth).
	{
		ID3D11ShaderResourceView* srvs[2] = { depthSRV, texFocus[focusIndex]->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { texCoC->uav.get() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(cocCS.get(), nullptr, 0);
		context->Dispatch(fullGroupsX, fullGroupsY, 1);
		unbind();
	}

	// 3) Downsample / prefilter (half res).
	{
		ID3D11ShaderResourceView* srvs[2] = { colorSRV, texCoC->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { texHalfColor->uav.get() };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(downsampleCS.get(), nullptr, 0);
		context->Dispatch(halfGroupsX, halfGroupsY, 1);
		unbind();
	}

	// 4) Bokeh gather (half res).
	{
		ID3D11ShaderResourceView* srvs[1] = { texHalfColor->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { texHalfBokeh->uav.get() };
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(bokehCS.get(), nullptr, 0);
		context->Dispatch(halfGroupsX, halfGroupsY, 1);
		unbind();
	}

	// 5) Separable gaussian post-blur (half res), optional.
	if (settings.GaussianWidth > 0.0f) {
		context->CSSetShader(gaussianCS.get(), nullptr, 0);

		// Horizontal: bokeh -> tmp
		cbData.GaussAxis = { 1.0f, 0.0f };
		dofCB->Update(cbData);
		{
			ID3D11ShaderResourceView* srvs[1] = { texHalfBokeh->srv.get() };
			ID3D11UnorderedAccessView* uavs[1] = { texHalfTmp->uav.get() };
			context->CSSetShaderResources(0, 1, srvs);
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->Dispatch(halfGroupsX, halfGroupsY, 1);
			unbind();
		}

		// Vertical: tmp -> bokeh
		cbData.GaussAxis = { 0.0f, 1.0f };
		dofCB->Update(cbData);
		{
			ID3D11ShaderResourceView* srvs[1] = { texHalfTmp->srv.get() };
			ID3D11UnorderedAccessView* uavs[1] = { texHalfBokeh->uav.get() };
			context->CSSetShaderResources(0, 1, srvs);
			context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			context->Dispatch(halfGroupsX, halfGroupsY, 1);
			unbind();
		}
	}

	// 6) Composite (full res) — blend sharp + blurred by CoC into the intermediate. The depth
	// and focus SRVs (t3/t4) are only read by the normalised-depth calibration view.
	{
		ID3D11ShaderResourceView* srvs[5] = { colorSRV, texHalfBokeh->srv.get(), texCoC->srv.get(),
			depthSRV, texFocus[focusIndex]->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { texComposite->uav.get() };
		context->CSSetShaderResources(0, 5, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(compositeCS.get(), nullptr, 0);
		context->Dispatch(fullGroupsX, fullGroupsY, 1);
		ID3D11ShaderResourceView* nullSRVs5[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
		context->CSSetShaderResources(0, 5, nullSRVs5);
		context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	}

	const bool debugActive = settings.DebugCoC || settings.DebugDepth;

	// 7) Chromatic aberration (full res) -> writes back to the scene RT, or a plain copy. Needs a
	// UAV on the scene RT; if it lacks one (some image-space targets do) fall back to the copy.
	if (settings.EnableChroma && settings.ChromaAmount != 0.0f && !debugActive && colorUAV) {
		ID3D11ShaderResourceView* srvs[2] = { texComposite->srv.get(), texCoC->srv.get() };
		ID3D11UnorderedAccessView* uavs[1] = { colorUAV };
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(chromaCS.get(), nullptr, 0);
		context->Dispatch(fullGroupsX, fullGroupsY, 1);
		unbind();
	} else {
		context->CopyResource(main.texture, texComposite->resource.get());
	}

	// Restore compute stage to a clean state for the vanilla passes that follow.
	context->CSSetShaderResources(0, 3, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
	ID3D11Buffer* nullCB = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullCB);
	ID3D11SamplerState* nullSamplers[2] = { nullptr, nullptr };
	context->CSSetSamplers(0, 2, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);

	// While a calibration view is active, copy the 1x1 focus target back to the CPU so the
	// settings panel can show the live auto-focus value. Gated on debug so the GPU->CPU map
	// (a sync point) never touches the normal render path.
	if (debugActive && focusStaging) {
		context->CopyResource(focusStaging.get(), texFocus[focusIndex]->resource.get());
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(focusStaging.get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
			lastFocusValue = *reinterpret_cast<const float*>(mapped.pData);
			context->Unmap(focusStaging.get(), 0);
		}
	}

	focusIndex ^= 1u;

	globals::state->EndPerfEvent();
}

void CustomDoF::DataLoaded()
{
	if (settings.Enabled)
		ForceDisableVanillaDoF();

	// Resolve the optional TargetFocusNG broker (all plugin DLLs are loaded by now).
	if (TFNG::API::Init())
		logger::info("[CustomDoF] TargetFocusNG detected (API v{}) — target focus available", TFNG::API::GetAPIVersion());
	else
		logger::info("[CustomDoF] TargetFocusNG not detected — target focus unavailable");
}

void CustomDoF::PostPostLoad()
{
	// DoF runs in two coordinated hooks:
	//  1) The ImageSpaceManager render call for the HDR tonemap (same site Effect11 uses) records
	//     a_source — the render target the tonemap will sample (kMAIN, or kMAIN_COPY when an
	//     image-space pass like Refraction rerouted the scene). It only records the index because
	//     this fires before upscaling has finalised the scene.
	//  2) The tonemap shader's SetupTechnique (vtable vfunc 0x2, also covering the Fade variant)
	//     runs the actual DoF at the correct post-upscale moment, on renderTargets[a_source].
	stl::write_thunk_call<Main_HDRTonemap_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x1EA, 0x178));
	if (REL::Module::IsSE())
		stl::write_thunk_call<Main_HDRTonemap_Render>(REL::RelocationID(99023, 105674).address() + REL::Relocate(0x230, 0x178));

	stl::write_vfunc<0x2, BSIS_HDRTonemapBlendCinematic_SetupTechnique>(RE::VTABLE_BSImagespaceShaderHDRTonemapBlendCinematic[0]);
	stl::write_vfunc<0x2, BSIS_HDRTonemapBlendCinematicFade_SetupTechnique>(RE::VTABLE_BSImagespaceShaderHDRTonemapBlendCinematicFade[0]);

	logger::info("[CustomDoF] Installed HDR tonemap hooks");
}

void CustomDoF::BSIS_HDRTonemapBlendCinematic_SetupTechnique::thunk(RE::BSShader* a_shader, RE::BSShaderMaterial* a_material)
{
	// Runs the DoF at the correct post-upscale moment, on the scene RT recorded by the render
	// hook (Main_HDRTonemap_Render) — kMAIN normally, kMAIN_COPY when Refraction rerouted it.
	globals::features::customDoF.Draw();
	func(a_shader, a_material);
}

void CustomDoF::BSIS_HDRTonemapBlendCinematicFade_SetupTechnique::thunk(RE::BSShader* a_shader, RE::BSShaderMaterial* a_material)
{
	globals::features::customDoF.Draw();
	func(a_shader, a_material);
}

void CustomDoF::Main_HDRTonemap_Render::thunk(RE::ImageSpaceManager* a_manager, RE::ImageSpaceEffect* a_effect,
	uint32_t a_source, uint32_t a_target, RE::ImageSpaceShaderParam* a_param)
{
	// Record which RT the tonemap will sample this frame; the DoF itself runs from SetupTechnique
	// (post-upscale timing). Running it here (before func) would operate on the scene before
	// upscaling has finalised it.
	globals::features::customDoF.sceneColorRTIndex = a_source;
	func(a_manager, a_effect, a_source, a_target, a_param);
}

void CustomDoF::LoadSettings(json& o_json)
{
	settings = o_json;
	ValidateSettings(settings);
	recompileFlag = true;
}

void CustomDoF::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CustomDoF::RestoreDefaultSettings()
{
	settings = {};
	recompileFlag = true;
}

void CustomDoF::DrawSettings()
{
	if (!ShadersOK())
		ImGui::TextColored({ 1, 0, 0, 1 }, "Compute shaders failed to compile — DoF is inactive.");

	if (ImGui::Checkbox("Enabled", &settings.Enabled)) {
		if (settings.Enabled)
			ForceDisableVanillaDoF();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Master toggle. Disables the vanilla image-space depth of field while active.");

	if (ImGui::Button("Restore Marty's ADOF defaults")) {
		const bool wasEnabled = settings.Enabled;
		settings = Settings{};  // struct defaults mirror Marty McFly's ADOF .ini
		settings.Enabled = wasEnabled;
		ValidateSettings(settings);
		recompileFlag = true;
		lastDownsampleScale = -1.0f;  // force texture reallocation if the scale changed
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Reset every DoF setting to Marty McFly's ADOF .ini values (overrides any saved tweaks).");

	auto disableGuard = Util::DisableGuard(!settings.Enabled);

	ImGui::SeparatorText("Quality");
	{
		const char* presets[] = { "Low", "Medium", "High", "Custom" };
		if (ImGui::Combo("Quality preset", &settings.Preset, presets, IM_ARRAYSIZE(presets))) {
			if (settings.Preset != (int)QualityPreset::kCustom) {
				ApplyPreset((QualityPreset)settings.Preset);
				recompileFlag = true;
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Presets set ring count, blur radius and post-blur. Editing values below switches to Custom.");

		float scaleBefore = settings.DownsampleScale;
		if (ImGui::SliderFloat("Blur resolution scale", &settings.DownsampleScale, 0.25f, 1.0f, "%.2f")) {
			settings.Preset = (int)QualityPreset::kCustom;
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("0.5 = half resolution (recommended). 1.0 is full-resolution blur and is much more expensive.");
		if (settings.DownsampleScale > 0.75f)
			Util::Text::Warning("Full-resolution blur is expensive. Half resolution is recommended.");
		if (settings.DownsampleScale != scaleBefore)
			lastDownsampleScale = -1.0f;  // force texture reallocation
	}

	ImGui::SeparatorText("Focus");
	ImGui::SliderFloat("Depth linearization ratio", &settings.DepthLinearizeRatio, 100.0f, 30000.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF far/near depth ratio (ENB hardcodes 3000). Sets the depth scale the focus/hyperfocal values live in. Leave at 3000 to match ENB; adjust only if the normalised-depth debug view shows the scene mapped wrongly.");
	ImGui::Checkbox("Auto focus", &settings.AutoFocus);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Sample the centre of the screen to choose the focus distance automatically.");

	{
		auto manualGuard = Util::DisableGuard(settings.AutoFocus);
		ImGui::SliderFloat("Manual focus distance", &settings.ManualFocusDistance, 0.0f, 1.0f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("ADOF normalised depth (0 = at camera, 1 = far). Small values focus near.");
	}
	{
		auto autoGuard = Util::DisableGuard(!settings.AutoFocus);
		ImGui::SliderFloat("Focus speed", &settings.FocusSpeed, 0.1f, 30.0f, "%.1f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How quickly auto focus pulls to a new target. Higher is snappier.");
		ImGui::SliderFloat2("Auto focus point", &settings.AutofocusCenterX, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Auto focus radius", &settings.AutofocusRadius, 0.01f, 1.0f, "%.2f");
		ImGui::SliderFloat("Auto focus stability", &settings.AutofocusNearBias, 0.001f, 0.5f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("How hard auto focus snaps to the nearest thing in the focus region. LOW (~0.001, ENB-style) snaps to the nearest pixel but is unstable — a stray twig or sky gap can hijack focus and blur the whole frame. HIGHER averages the region smoothly and is far more stable. 0.05 is a good balance; raise it if focus jumps around as you turn the camera.");
		ImGui::SliderFloat("Auto focus sky reject", &settings.AutofocusSkyReject, 0.05f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Normalised depth above which geometry counts as 'sky' and is ignored by auto focus, so an open/distant view can't pull focus to infinity and switch the blur off. Lower it if distant terrain is wrongly grabbing focus; set to 1.0 to disable sky rejection.");

		ImGui::SliderFloat("Auto focus near limit", &settings.AutofocusMin, 0.0f, 0.5f, "%.4f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Optional clamp: closest normalised depth auto focus may lock to. Leave at 0 (disabled) to match ENB; raise only if focus collapses to the camera in some scene.");
		ImGui::SliderFloat("Auto focus far limit", &settings.AutofocusMax, 0.0f, 1.0f, "%.4f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Optional clamp: farthest normalised depth auto focus may lock to. Leave at 1 (disabled) to match ENB; lower it (toward the hyperfocal ~%.3f) only if focus runs off to the sky.", settings.HyperFocus);

		// Live readout for calibration (populated only while a debug view is on).
		if (settings.DebugCoC || settings.DebugDepth)
			ImGui::Text("Live auto focus value: %.4f (normalised depth)", lastFocusValue);
		else
			ImGui::TextDisabled("Enable a debug view below to show the live auto focus value.");
	}

	ImGui::SeparatorText("Target focus");
	{
		const bool brokerAvailable = TFNG::API::IsAvailable();
		ImGui::Checkbox("Focus on target (lock-on / dialogue)", &settings.TargetFocus);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Rack focus to the target published by the TargetFocusNG plugin — the True Directional Movement lock-on target, the current dialogue speaker, or any mod using its API. While a target is active it fully replaces auto/manual focus (auto focus stops sampling the scene), with a smooth rack in and out.");

		if (brokerAvailable) {
			auto targetGuard = Util::DisableGuard(!settings.TargetFocus);
			ImGui::Checkbox("Keep additional targets in focus", &settings.TargetFocusMulti);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Split-diopter mode: when several targets are active at once (e.g. a lock-on target during dialogue, or extra targets from other mods), the primary racks the focal plane and every additional target gets its own sharp focal plane — up to 4 extra. Off = only the primary target is used.");

			const float liveBlend = TFNG::API::GetFocusBlend();
			if (settings.TargetFocus && liveBlend > 0.0f) {
				char sourceKey[64]{};
				TFNG::API::GetFocusSourceKey(sourceKey, sizeof(sourceKey));
				const uint liveCount = TFNG::API::GetFocusTargetCount();
				if (liveCount > 1)
					ImGui::Text("Active: %s — distance %.0f units, blend %.2f (+%u more target%s)",
						sourceKey, TFNG::API::GetFocusDistance(), liveBlend, liveCount - 1, liveCount > 2 ? "s" : "");
				else
					ImGui::Text("Active: %s — distance %.0f units, blend %.2f", sourceKey, TFNG::API::GetFocusDistance(), liveBlend);
			} else {
				ImGui::TextDisabled("No focus target right now.");
			}
		} else {
			ImGui::TextDisabled("TargetFocusNG.dll not detected — install the TargetFocusNG plugin to use this.");
		}
	}

	ImGui::SeparatorText("Blur shaping");
	ImGui::SliderFloat("Bokeh shape max size", &settings.MaxCoCRadius, 1.0f, 100.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF bokeh disc size. Larger discs blur more and cost more to gather.");
	if (settings.MaxCoCRadius > 40.0f)
		Util::Text::Warning("Very large blur sizes increase the gather cost significantly.");

	ImGui::SliderFloat("Near blur mult", &settings.NearBlurStrength, 0.0f, 4.0f, "%.2f");
	ImGui::SliderFloat("Far blur mult", &settings.FarBlurStrength, 0.0f, 4.0f, "%.2f");
	ImGui::SliderFloat("Near blur curve", &settings.NearBlurCurve, 0.01f, 20.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF near blur curve. Higher pushes near blur closer to the camera (12 ~ near blur off).");
	ImGui::SliderFloat("Far blur curve", &settings.FarBlurCurve, 0.01f, 20.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF far blur curve. Higher = blur ramps in farther from the focus plane.");
	ImGui::SliderFloat("Hyperfocal distance", &settings.HyperFocus, 0.001f, 1.0f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF hyperfocal distance (normalised). Scales the focus/depth range of the curves.");

	ImGui::SeparatorText("Bokeh shape");
	if (ImGui::SliderInt("Shape vertices", &settings.ShapeVertices, 3, 9))
		settings.Preset = (int)QualityPreset::kCustom;
	if (ImGui::SliderInt("Gather quality (rings)", &settings.ShapeQuality, 2, 25))
		settings.Preset = (int)QualityPreset::kCustom;
	if (settings.ShapeQuality > 10)
		Util::Text::Warning("High ring counts are expensive at large blur radii.");
	ImGui::SliderFloat("Roundness", &settings.ShapeRoundness, -1.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("ADOF shape roundness: -1 = straight polygon edges, +1 = circular disc.");
	ImGui::SliderFloat("Rotation", &settings.ShapeRotation, 0.0f, 360.0f, "%.0f deg");
	ImGui::SliderFloat("Anamorphic squeeze", &settings.ShapeAnamorph, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat("Bokeh intensity", &settings.BokehIntensity, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("0 = smooth averaged disc, 1 = bright bokeh highlights (max blending).");
	if (ImGui::SliderFloat("Gaussian post-blur", &settings.GaussianWidth, 0.0f, 20.0f, "%.1f"))
		settings.Preset = (int)QualityPreset::kCustom;

	ImGui::SeparatorText("Chromatic aberration");
	if (ImGui::Checkbox("Enable chromatic aberration", &settings.EnableChroma))
		settings.Preset = (int)QualityPreset::kCustom;
	{
		auto chromaGuard = Util::DisableGuard(!settings.EnableChroma);
		ImGui::SliderFloat("CA amount", &settings.ChromaAmount, -1.0f, 1.0f, "%.2f");
		ImGui::SliderInt("CA channel mode", &settings.ChromaMode, 0, 2);
	}

	ImGui::SeparatorText("Behaviour");
	ImGui::Checkbox("Disable in menus", &settings.DisableInMenus);
	ImGui::Checkbox("Disable in first person", &settings.DisableInFirstPerson);
	ImGui::SliderFloat("First-person sharp cutoff", &settings.FpsHandCutoff, 0.0f, 0.01f, "%.4f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Normalised depth below which geometry is never blurred (keeps first-person weapons sharp). ADOF default ~0.00003.");
	if (ImGui::Checkbox("Debug: show circle of confusion", &settings.DebugCoC)) {
		if (settings.DebugCoC)
			settings.DebugDepth = false;  // mutually exclusive views
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Blue = near field, red = far field, grey = in focus.");
	if (ImGui::Checkbox("Debug: show normalised depth", &settings.DebugDepth)) {
		if (settings.DebugDepth)
			settings.DebugCoC = false;  // mutually exclusive views
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Calibration heatmap of ADOF-normalised scene depth (blue = near .. red = far). White line = focus plane, black line = hyperfocal distance. Use it to read what near/mid/far map to and set the focus band and hyperfocal distance from real numbers.");

	ValidateSettings(settings);
}
