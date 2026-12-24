#include "Streamline.h"

#include <algorithm>
#include <cmath>
#include <dxgi.h>
#include <dxgi1_3.h>

#include "../../Deferred.h"
#include "../../Hooks.h"
#include "../../State.h"
#include "../../Util.h"
#include "../../Utils/NvApiDrs.h"
#include "../Upscaling.h"
#include "DLSSGDynamic.h"
#include "DLSSGPreset.h"
#include "DX12SwapChain.h"
#include "Utils/Logging.h"

void LoggingCallback(sl::LogType type, const char* msg)
{
	// Remove trailing newlines from the raw message
	std::string rawMsg(msg);
	while (!rawMsg.empty() && (rawMsg.back() == '\n' || rawMsg.back() == '\r'))
		rawMsg.pop_back();

	// Remove leading bracketed metadata
	const char* p = msg;
	while (*p == '[') {
		const char* close = strchr(p, ']');
		if (!close)
			break;
		p = close + 1;
		// Skip whitespace after each bracketed section
		while (*p == ' ' || *p == '\t') ++p;
	}
	// Now p points to the first non-bracketed section (file/line info or message)
	std::string cleanMsg(p);
	// Trim leading/trailing whitespace and newlines
	size_t start = cleanMsg.find_first_not_of(" \t\r\n");
	size_t end = cleanMsg.find_last_not_of(" \t\r\n");
	if (start != std::string::npos && end != std::string::npos)
		cleanMsg = cleanMsg.substr(start, end - start + 1);
	else
		cleanMsg.clear();

	// If the cleaned message is empty or only bracketed tokens, log the raw message
	bool onlyBrackets = true;
	for (char c : cleanMsg) {
		if (c != '[' && c != ']' && c != ' ' && c != '\t') {
			onlyBrackets = false;
			break;
		}
	}
	if (cleanMsg.empty() || onlyBrackets) {
		logger::info("[StreamlineSDK:RAW] {}", rawMsg);
		return;
	}

	// Use a clear prefix
	const char* prefix = "[StreamlineSDK]";
	switch (type) {
	case sl::LogType::eInfo:
		logger::info("{} {}", prefix, cleanMsg);
		break;
	case sl::LogType::eWarn:
		logger::warn("{} {}", prefix, cleanMsg);
		break;
	case sl::LogType::eError:
		logger::error("{} {}", prefix, cleanMsg);
		break;
	}
}

std::vector<std::pair<std::string, std::string>> Streamline::dllVersions = {};

void Streamline::LoadInterposer()
{
	triedInitialization = true;

	std::filesystem::path pluginDirPath = std::filesystem::path(pluginDir);

	if (renderAPI == sl::RenderAPI::eD3D12) {
		const auto dlssgVersion = Util::GetDllVersion((pluginDirPath / L"nvngx_dlssg.dll").wstring());
		dlssgPresetCKnownUnsupported = dlssgVersion && *dlssgVersion < kDLSSGPresetCMinimumVersion;
	}

	std::wstring interposerPath = (pluginDirPath / interposerDllName).wstring();
	interposer = LoadLibraryW(interposerPath.c_str());
	if (interposer == nullptr) {
		DWORD errorCode = GetLastError();
		logger::info("[Streamline {}] Failed to load interposer: Error Code {:x}", instanceTag, errorCode);
		return;
	} else {
		logger::info("[Streamline {}] Interposer loaded at address: {:p}", instanceTag, static_cast<void*>(interposer));
	}

	// Only the DX11 instance fills the version table, so the two instances do not log twice.
	if (renderAPI == sl::RenderAPI::eD3D11) {
		Streamline::dllVersions = Util::EnumerateDllVersions(pluginDirPath);
		for (const auto& [name, versionStr] : Streamline::dllVersions)
			logger::info("[Streamline DX11] {} version: {}", name, versionStr);
	}

	logger::info("[Streamline {}] Initializing Streamline", instanceTag);

	sl::Preferences pref;

	// DX11 instance: DLSS upscaling + Reflex/PCL. DX12 instance: DLSS-G + Reflex/PCL (DLSS-G requires Reflex).
	sl::Feature featuresDX11[] = { sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL };
	sl::Feature featuresDX12[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
	if (renderAPI == sl::RenderAPI::eD3D11) {
		pref.featuresToLoad = featuresDX11;
		pref.numFeaturesToLoad = _countof(featuresDX11);
	} else {
		pref.featuresToLoad = featuresDX12;
		pref.numFeaturesToLoad = _countof(featuresDX12);
	}

	// Set log level from settings
	switch (globals::features::upscaling.settings.streamlineLogLevel) {
	case 2:
		pref.logLevel = sl::LogLevel::eVerbose;
		break;
	case 1:
		pref.logLevel = sl::LogLevel::eDefault;
		break;
	case 0:
	default:
		pref.logLevel = sl::LogLevel::eOff;
		break;
	}
	pref.logMessageCallback = LoggingCallback;
	pref.showConsole = false;
	std::error_code pluginPathError;
	auto pluginDirAbsolute = std::filesystem::absolute(pluginDirPath, pluginPathError);
	if (pluginPathError)
		pluginDirAbsolute = pluginDirPath;
	// Each instance keeps its own persistent string so the pointer handed to slInit stays valid.
	static std::wstring pluginDirAbsoluteW_DX11;
	static std::wstring pluginDirAbsoluteW_DX12;
	std::wstring& pluginDirAbsoluteW = (renderAPI == sl::RenderAPI::eD3D11) ? pluginDirAbsoluteW_DX11 : pluginDirAbsoluteW_DX12;
	pluginDirAbsoluteW = pluginDirAbsolute.wstring();
	const wchar_t* pluginPaths[1] = { pluginDirAbsoluteW.c_str() };
	pref.pathsToPlugins = pluginPaths;
	pref.numPathsToPlugins = 1;
	logger::info("[Streamline {}] Plugin search path: {}", instanceTag, pluginDirAbsolute.string());

	pref.engine = sl::EngineType::eCustom;
	pref.engineVersion = "1.0.0";
	pref.projectId = "f8776929-c969-43bd-ac2b-294b4de58aac";

	pref.renderAPI = renderAPI;
	pref.flags = sl::PreferenceFlags::eUseManualHooking;
	if (renderAPI == sl::RenderAPI::eD3D12)
		pref.flags |= sl::PreferenceFlags::eUseFrameBasedResourceTagging;

	// Hook up all of the functions exported by the SL Interposer Library
	slInit = (PFun_slInit*)GetProcAddress(interposer, "slInit");
	slShutdown = (PFun_slShutdown*)GetProcAddress(interposer, "slShutdown");
	slIsFeatureSupported = (PFun_slIsFeatureSupported*)GetProcAddress(interposer, "slIsFeatureSupported");
	slIsFeatureLoaded = (PFun_slIsFeatureLoaded*)GetProcAddress(interposer, "slIsFeatureLoaded");
	slSetFeatureLoaded = (PFun_slSetFeatureLoaded*)GetProcAddress(interposer, "slSetFeatureLoaded");
	slEvaluateFeature = (PFun_slEvaluateFeature*)GetProcAddress(interposer, "slEvaluateFeature");
	slAllocateResources = (PFun_slAllocateResources*)GetProcAddress(interposer, "slAllocateResources");
	slFreeResources = (PFun_slFreeResources*)GetProcAddress(interposer, "slFreeResources");
	slSetTag = (PFun_slSetTag*)GetProcAddress(interposer, "slSetTag");
	slSetTagForFrame = (PFun_slSetTagForFrame*)GetProcAddress(interposer, "slSetTagForFrame");
	slGetFeatureRequirements = (PFun_slGetFeatureRequirements*)GetProcAddress(interposer, "slGetFeatureRequirements");
	slGetFeatureVersion = (PFun_slGetFeatureVersion*)GetProcAddress(interposer, "slGetFeatureVersion");
	slUpgradeInterface = (PFun_slUpgradeInterface*)GetProcAddress(interposer, "slUpgradeInterface");
	slSetConstants = (PFun_slSetConstants*)GetProcAddress(interposer, "slSetConstants");
	slGetNativeInterface = (PFun_slGetNativeInterface*)GetProcAddress(interposer, "slGetNativeInterface");
	slGetFeatureFunction = (PFun_slGetFeatureFunction*)GetProcAddress(interposer, "slGetFeatureFunction");
	slGetNewFrameToken = (PFun_slGetNewFrameToken*)GetProcAddress(interposer, "slGetNewFrameToken");
	slSetD3DDevice = (PFun_slSetD3DDevice*)GetProcAddress(interposer, "slSetD3DDevice");

	if (SL_FAILED(res, slInit(pref, sl::kSDKVersion))) {
		logger::critical("[Streamline {}] Failed to initialize Streamline: slInit returned {} ({})", instanceTag, magic_enum::enum_name(res), std::to_underlying(res));
	} else {
		initialized = true;
		featureDLSS = false;
		featureDLSSG = false;
		featureReflex = false;
		featurePCL = false;
		reflexSupportedOnCurrentAdapter = false;
		reflexOptionsCache = {};
		lastReflexSleepFrame = UINT32_MAX;
		logger::info("[Streamline {}] Successfully initialized Streamline", instanceTag);
	}
}

void Streamline::CheckFeatures(IDXGIAdapter* a_adapter)
{
	logger::info("[Streamline {}] Checking features", instanceTag);
	DXGI_ADAPTER_DESC adapterDesc;
	a_adapter->GetDesc(&adapterDesc);
	reflexSupportedOnCurrentAdapter = adapterDesc.VendorId == kNvidiaVendorId;

	sl::AdapterInfo adapterInfo;
	adapterInfo.deviceLUID = (uint8_t*)&adapterDesc.AdapterLuid;
	adapterInfo.deviceLUIDSizeInBytes = sizeof(LUID);

	auto checkFeatureAvailability = [&](sl::Feature feature, const char* featureName, bool& outAvailable) {
		outAvailable = false;
		bool loaded = false;
		if (SL_FAILED(result, slIsFeatureLoaded(feature, loaded))) {
			logger::warn("[Streamline {}] {} load-state query failed: {}", instanceTag, featureName, magic_enum::enum_name(result));
			return;
		}
		if (!loaded) {
			logger::info("[Streamline {}] {} feature is not loaded", instanceTag, featureName);
			sl::FeatureRequirements featureRequirements;
			sl::Result requirementsResult = slGetFeatureRequirements(feature, featureRequirements);
			if (requirementsResult != sl::Result::eOk) {
				logger::info("[Streamline {}] {} feature failed to load due to: {}", instanceTag, featureName, magic_enum::enum_name(requirementsResult));
			}
			return;
		}

		logger::info("[Streamline {}] {} feature is loaded", instanceTag, featureName);
		outAvailable = slIsFeatureSupported(feature, adapterInfo) == sl::Result::eOk;
	};

	if (renderAPI == sl::RenderAPI::eD3D11) {
		checkFeatureAvailability(sl::kFeatureDLSS, "DLSS", featureDLSS);
		logger::info("[Streamline DX11] DLSS {} available", featureDLSS ? "is" : "is not");

		if (featureDLSS) {
			isRTXBelow40series = IsRTXAndBelow40Series(a_adapter);

			if (isRTXBelow40series)
				logger::info("[Streamline] Older RTX GPU detected, DLSS 4.0 will be used instead of DLSS 4.5");
			else
				logger::info("[Streamline] Newer RTX GPU detected, DLSS 4.5 will be used instead of DLSS 4.0");
		}
	} else {
		checkFeatureAvailability(sl::kFeatureDLSS_G, "DLSS-G", featureDLSSG);
		logger::info("[Streamline DX12] DLSS-G {} available", featureDLSSG ? "is" : "is not");
	}

	if (reflexSupportedOnCurrentAdapter) {
		checkFeatureAvailability(sl::kFeatureReflex, "Reflex", featureReflex);
		checkFeatureAvailability(sl::kFeaturePCL, "PCL", featurePCL);
		logger::info("[Streamline {}] Reflex {} available", instanceTag, featureReflex ? "is" : "is not");
		logger::info("[Streamline {}] PCL {} available", instanceTag, featurePCL ? "is" : "is not");
	} else {
		featureReflex = false;
		featurePCL = false;
		logger::info("[Streamline {}] Reflex/PCL disabled on non-NVIDIA adapter", instanceTag);
	}

	reflexOptionsCache = {};
	lastReflexSleepFrame = UINT32_MAX;
}

bool Streamline::BindFeatureFunction(sl::Feature a_feature, const char* a_functionName, void*& a_function)
{
	a_function = nullptr;
	const sl::Result bindResult = slGetFeatureFunction(a_feature, a_functionName, a_function);
	if (bindResult != sl::Result::eOk)
		logger::warn("[Streamline {}] {} bind failed with {}", instanceTag, a_functionName, magic_enum::enum_name(bindResult));
	return bindResult == sl::Result::eOk && a_function != nullptr;
}

void Streamline::RequestFeatureLoad(sl::Feature a_feature, const char* a_featureName)
{
	const sl::Result loadResult = slSetFeatureLoaded(a_feature, true);
	if (loadResult != sl::Result::eOk)
		logger::warn("[Streamline {}] Failed to request {} load: {}", instanceTag, a_featureName, magic_enum::enum_name(loadResult));
}

void Streamline::BindReflexAndPCL()
{
	if (!slGetFeatureFunction || !reflexSupportedOnCurrentAdapter) {
		if (!reflexSupportedOnCurrentAdapter)
			logger::info("[Streamline {}] Skipping Reflex/PCL binding on non-NVIDIA adapter", instanceTag);
		return;
	}

	if (slSetFeatureLoaded) {
		// Reflex/PCL availability can change after device bind; request explicit load here.
		RequestFeatureLoad(sl::kFeatureReflex, "Reflex");
		RequestFeatureLoad(sl::kFeaturePCL, "PCL");
	}

	// Keep runtime controls strict: only advertise Reflex/PCL as available when required entry points bind.
	bool reflexFnsBound = true;
	reflexFnsBound &= BindFeatureFunction(sl::kFeatureReflex, "slReflexGetState", (void*&)slReflexGetState);
	reflexFnsBound &= BindFeatureFunction(sl::kFeatureReflex, "slReflexSleep", (void*&)slReflexSleep);
	reflexFnsBound &= BindFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", (void*&)slReflexSetOptions);
	featureReflex = reflexFnsBound && slReflexSetOptions && slReflexSleep;
	if (!featureReflex)
		logger::warn("[Streamline {}] Reflex functions are missing; Reflex runtime controls will be disabled", instanceTag);
	else
		logger::info("[Streamline {}] Reflex runtime controls are available", instanceTag);

	bool pclFnBound = BindFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", (void*&)slPCLSetMarker);
	featurePCL = pclFnBound && slPCLSetMarker;
	if (!featurePCL)
		logger::warn("[Streamline {}] PCL marker function is unavailable; marker optimization requests will be ignored", instanceTag);
	else
		logger::info("[Streamline {}] PCL marker interface is available", instanceTag);
}

void Streamline::PostDevice()
{
	// Hook up all of the feature functions using the sl function slGetFeatureFunction

	slReflexGetState = nullptr;
	slReflexSleep = nullptr;
	slReflexSetOptions = nullptr;
	slPCLSetMarker = nullptr;
	featureReflex = false;
	featurePCL = false;

	if (renderAPI == sl::RenderAPI::eD3D12) {
		slDLSSGGetState = nullptr;
		slDLSSGSetOptions = nullptr;
		featureDLSSG = false;

		if (slGetFeatureFunction) {
			bool dlssgFnsBound = true;
			dlssgFnsBound &= BindFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", (void*&)slDLSSGGetState);
			dlssgFnsBound &= BindFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", (void*&)slDLSSGSetOptions);
			featureDLSSG = dlssgFnsBound && slDLSSGGetState && slDLSSGSetOptions;

			dlssgMaxFramesToGenerate = 1;
			dlssgDynamicSupported = false;
			if (!featureDLSSG) {
				logger::warn("[Streamline DX12] DLSS-G functions missing; DLSS-G runtime controls will be disabled");
			} else {
				logger::info("[Streamline DX12] DLSS-G runtime controls are available");

				sl::DLSSGState state{};
				if (SL_FAILED(result, slDLSSGGetState(viewport, state, nullptr))) {
					logger::warn("[Streamline DX12] slDLSSGGetState failed querying numFramesToGenerateMax: {}", magic_enum::enum_name(result));
				} else {
					dlssgMaxFramesToGenerate = std::max<uint32_t>(1, state.numFramesToGenerateMax);
					dlssgDynamicSupported = state.bIsDynamicMFGSupported == sl::Boolean::eTrue;
					logger::info("[Streamline DX12] DLSS-G supports up to {}x frame generation; dynamic multi-frame generation {}",
						dlssgMaxFramesToGenerate + 1, dlssgDynamicSupported ? "supported" : "not supported");
				}
			}

			BindReflexAndPCL();
		}
	} else {
		if (featureDLSS) {
			slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", (void*&)slDLSSGetOptimalSettings);
			slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSGetState", (void*&)slDLSSGetState);
			slGetFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", (void*&)slDLSSSetOptions);
		}

		BindReflexAndPCL();
	}

	reflexOptionsCache = {};
	lastReflexSleepFrame = UINT32_MAX;
}

void Streamline::SetD3DDevice12(ID3D12Device* a_device)
{
	if (!initialized || !slSetD3DDevice || !a_device)
		return;
	if (SL_FAILED(result, slSetD3DDevice(static_cast<void*>(a_device))))
		logger::error("[Streamline DX12] slSetD3DDevice(device) failed: {}", magic_enum::enum_name(result));
	else
		logger::info("[Streamline DX12] D3D12 device bound");
}

void Streamline::EnsureDriverProfileAllowsDLSSG()
{
	Util::NvApiDrs::Api drs{};
	uint32_t disableValue = 0;
	// No profile/setting means driver defaults, which allow DLSS-G.
	if (!drs.TryGetSkyrimSetting(Util::NvApiDrs::kKeyDLSSGDisable, disableValue) || disableValue == 0)
		return;

	// The NVIDIA App may re-assert the key later, so this runs every boot.
	logger::info("[Streamline DX12] Driver profile disables DLSS-G (DRS key {:#x}={}); resetting to driver default",
		Util::NvApiDrs::kKeyDLSSGDisable, disableValue);

	Util::NvApiDrs::SessionHandle session{};
	Util::NvApiDrs::ProfileHandle profile{};
	if (!drs.TryOpenSkyrimProfile(session, profile))
		return;

	Util::NvApiDrs::Setting newSetting{};
	newSetting.version = Util::NvApiDrs::kSettingVersion;
	newSetting.settingId = Util::NvApiDrs::kKeyDLSSGDisable;
	newSetting.settingType = 0;
	newSetting.u32CurrentValue = 0;
	if (drs.SetSetting(session, profile, &newSetting) != 0 || drs.SaveSettings(session) != 0)
		logger::warn(
			"[Streamline DX12] Failed to reset the DRS key; DLSS-G will report eOk but generate no frames. "
			"Disable the DLSS override for Skyrim in the NVIDIA App, or clear key {:#x} with NVIDIA Profile Inspector.",
			Util::NvApiDrs::kKeyDLSSGDisable);
	else
		logger::info("[Streamline DX12] DRS key reset; if frame generation does not engage this session, restart the game");

	drs.DestroySession(session);
}

bool Streamline::IsSmoothMotionEnabledForProfile()
{
	Util::NvApiDrs::Api drs{};
	uint32_t enableValue = 0;
	return drs.TryGetSkyrimSetting(Util::NvApiDrs::kKeySmoothMotionEnable, enableValue) && enableValue != 0;
}

bool Streamline::ApplyDLSSGPresetToDriverProfile(uint32_t a_previousPreset, uint32_t a_preset, bool a_presetCSupported)
{
	const auto action = DLSSGPreset::PlanProfileAction(a_previousPreset, a_preset, a_presetCSupported);
	if (action == DLSSGPreset::ProfileAction::kNone)
		return true;

	Util::NvApiDrs::Api drs{};
	const bool written = action == DLSSGPreset::ProfileAction::kSet ?
	                         drs.TrySetSkyrimSetting(Util::NvApiDrs::kKeyDLSSGPreset, a_preset) :
	                         drs.TryDeleteSkyrimSetting(Util::NvApiDrs::kKeyDLSSGPreset);
	if (written)
		logger::info("[Streamline DX12] DLSS-G preset {} written to the driver profile (DRS key {:#x}); applies on the next launch",
			magic_enum::enum_name(static_cast<DLSSGPreset::Preset>(a_preset)), Util::NvApiDrs::kKeyDLSSGPreset);
	else
		logger::warn("[Streamline DX12] Failed to write DLSS-G preset {} to the driver profile (DRS key {:#x})",
			magic_enum::enum_name(static_cast<DLSSGPreset::Preset>(a_preset)), Util::NvApiDrs::kKeyDLSSGPreset);
	return written;
}

/**
 * @brief Updates and sets camera and frame constants for the current Streamline frame.
 *
 * Populates and submits camera parameters, projection matrices, motion vector settings, and other per-frame constants to the Streamline SDK for the current frame. Uses cached framebuffer data and global state to ensure correct configuration for upscaling and frame generation features.
 */
bool Streamline::EnsureFrameToken()
{
	if (!initialized || !slGetNewFrameToken || !globals::state)
		return false;

	if (!frameChecker.IsNewFrame())
		return frameToken != nullptr;

	static Util::OnceFlag tokenErrorLogged;
	if (SL_FAILED(result, slGetNewFrameToken(frameToken, &globals::state->frameCount))) {
		if (tokenErrorLogged.First())
			logger::error("[Streamline {}] Could not get frame token: {}", instanceTag, magic_enum::enum_name(result));
		frameToken = nullptr;
		return false;
	}
	tokenErrorLogged.Reset();

	return frameToken != nullptr;
}

bool Streamline::CheckFrameConstants(sl::ViewportHandle p_viewport)
{
	if (!initialized)
		return false;

	if (!EnsureFrameToken())
		return false;

	sl::Constants slConstants = {};

	slConstants.cameraAspectRatio = (float)globals::game::graphicsState->screenWidth / (float)globals::game::graphicsState->screenHeight;

	slConstants.cameraFOV = Util::GetVerticalFOVRad();
	slConstants.cameraNear = *globals::game::cameraNear;
	slConstants.cameraFar = *globals::game::cameraFar;

	auto viewMatrix = globals::game::frameBufferCached.GetCameraViewInverse().Transpose();
	auto cameraViewToClip = globals::game::frameBufferCached.GetCameraProjUnjittered().Transpose();

	slConstants.cameraMotionIncluded = sl::Boolean::eTrue;
	slConstants.cameraPinholeOffset = { 0.f, 0.f };
	slConstants.cameraRight = { viewMatrix._11, viewMatrix._12, viewMatrix._13 };
	slConstants.cameraUp = { viewMatrix._21, viewMatrix._22, viewMatrix._23 };
	slConstants.cameraFwd = { viewMatrix._31, viewMatrix._32, viewMatrix._33 };
	slConstants.cameraPos = *(sl::float3*)&globals::game::frameBufferCached.GetCameraPosAdjust();
	slConstants.cameraViewToClip = *(sl::float4x4*)&cameraViewToClip;
	slConstants.depthInverted = sl::Boolean::eFalse;

	recalculateCameraMatrices(slConstants);

	auto& upscaling = globals::features::upscaling;
	auto jitter = upscaling.jitter;
	slConstants.jitterOffset = { -jitter.x, -jitter.y };
	slConstants.reset = globals::state->ShouldResetHistory() ? sl::Boolean::eTrue : sl::Boolean::eFalse;

	slConstants.mvecScale = { 1.0f, 1.0f };
	slConstants.motionVectors3D = sl::Boolean::eFalse;
	slConstants.motionVectorsInvalidValue = FLT_MIN;
	slConstants.orthographicProjection = sl::Boolean::eFalse;
	// EncodeTexturesCS dilates the motion vectors (fading out close to the camera), so DLSS must not dilate them again.
	slConstants.motionVectorsDilated = sl::Boolean::eTrue;
	slConstants.motionVectorsJittered = sl::Boolean::eFalse;

	if (SL_FAILED(res, slSetConstants(slConstants, *frameToken, p_viewport))) {
		logger::error("[Streamline {}] Could not set constants", instanceTag);
		return false;
	}

	return true;
}

bool Streamline::IsRTXAndBelow40Series(IDXGIAdapter* a_adapter)
{
	DXGI_ADAPTER_DESC adapterDesc = {};

	a_adapter->GetDesc(&adapterDesc);

	UINT vendorId = adapterDesc.VendorId;
	UINT deviceId = adapterDesc.DeviceId;

	// Check if NVIDIA
	if (vendorId != 0x10DE)
		return false;

	// RTX 30 series (Ampere) - 0x2200-0x25FF
	if (deviceId >= 0x2200 && deviceId <= 0x2600)
		return true;

	// RTX 20 series (Turing with RT cores) - 0x1E00-0x1FFF
	if (deviceId >= 0x1E00 && deviceId <= 0x1FFF)
		return true;

	return false;
}

void Streamline::SetDLSSOptions(sl::ViewportHandle p_viewport, uint32_t width)
{
	sl::DLSSOptions dlssOptions{};

	// Map quality mode to DLSS mode
	uint32_t qualityMode = globals::features::upscaling.settings.qualityMode;
	switch (qualityMode) {
	case 1:
		dlssOptions.mode = sl::DLSSMode::eMaxQuality;
		break;
	case 2:
		dlssOptions.mode = sl::DLSSMode::eBalanced;
		break;
	case 3:
		dlssOptions.mode = sl::DLSSMode::eMaxPerformance;
		break;
	case 4:
		dlssOptions.mode = sl::DLSSMode::eUltraPerformance;
		break;
	default:
		dlssOptions.mode = sl::DLSSMode::eDLAA;
		break;
	}

	dlssOptions.outputWidth = width;
	dlssOptions.outputHeight = (uint)globals::game::graphicsState->screenHeight;

	// Detect HDR from kMAIN format at runtime
	{
		auto renderer = globals::game::renderer;
		auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		D3D11_TEXTURE2D_DESC mainDesc;
		static_cast<ID3D11Texture2D*>(REX::W32::AsReal(main.texture))->GetDesc(&mainDesc);
		bool isHDR = mainDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM;
		dlssOptions.colorBuffersHDR = isHDR ? sl::Boolean::eTrue : sl::Boolean::eFalse;
	}
	dlssOptions.useAutoExposure = sl::Boolean::eTrue;

	std::optional<sl::DLSSPreset> customPreset;
	switch (globals::features::upscaling.settings.presetDLSS) {
	case 1:
		customPreset = sl::DLSSPreset::ePresetJ;
		break;
	case 2:
		customPreset = sl::DLSSPreset::ePresetK;
		break;
	case 3:
		customPreset = sl::DLSSPreset::ePresetL;
		break;
	case 4:
		customPreset = sl::DLSSPreset::ePresetM;
		break;
	}

	if (customPreset.has_value()) {
		dlssOptions.dlaaPreset = customPreset.value();
		dlssOptions.ultraQualityPreset = customPreset.value();
		dlssOptions.qualityPreset = customPreset.value();
		dlssOptions.balancedPreset = customPreset.value();
		dlssOptions.performancePreset = customPreset.value();
		dlssOptions.ultraPerformancePreset = customPreset.value();
	} else if (isRTXBelow40series) {
		dlssOptions.dlaaPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.qualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.balancedPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.performancePreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraPerformancePreset = sl::DLSSPreset::ePresetM;
	} else {
		dlssOptions.dlaaPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.ultraQualityPreset = sl::DLSSPreset::ePresetJ;
		dlssOptions.qualityPreset = sl::DLSSPreset::ePresetM;
		dlssOptions.balancedPreset = sl::DLSSPreset::ePresetM;
		dlssOptions.performancePreset = sl::DLSSPreset::ePresetM;
		dlssOptions.ultraPerformancePreset = sl::DLSSPreset::ePresetL;
	}

	dlssOptions.preExposure = globals::state->preExposure;
	dlssOptions.sharpness = 0.0f;

	if (SL_FAILED(result, slDLSSSetOptions(p_viewport, dlssOptions))) {
		logger::critical("[Streamline] Could not enable DLSS");
	}
}

void Streamline::EvaluateDLSS(sl::ViewportHandle vp,
	ID3D11Resource* colorIn, ID3D11Resource* colorOut, ID3D11Resource* depth,
	ID3D11Resource* mvec, ID3D11Resource* reactiveMask, ID3D11Resource* transparencyMask,
	const sl::Extent& extentIn, const sl::Extent& extentOut, uint32_t outputWidth)
{
	// Minimizing the window shrinks the engine's targets to 8x8, which NGX rejects (eErrorNGXFailed)
	if (extentIn.width < 16 || extentIn.height < 16 || extentOut.width < 16 || extentOut.height < 16)
		return;

	auto context = globals::d3d::context;

	sl::Resource colorInRes = { sl::ResourceType::eTex2d, colorIn, 0 };
	sl::Resource colorOutRes = { sl::ResourceType::eTex2d, colorOut, 0 };
	sl::Resource depthRes = { sl::ResourceType::eTex2d, depth, 0 };
	sl::Resource mvecRes = { sl::ResourceType::eTex2d, mvec, 0 };
	sl::Resource reactiveMaskRes = { sl::ResourceType::eTex2d, reactiveMask, 0 };
	sl::Resource transparencyMaskRes = { sl::ResourceType::eTex2d, transparencyMask, 0 };

	if (!CheckFrameConstants(vp))
		return;

	const bool emitPCLMarkers =
		globals::features::upscaling.settings.reflexUseMarkersToOptimize &&
		reflexOptionsCache.useMarkersToOptimize &&
		featurePCL;
	const auto emitPCLMarker = [&](sl::PCLMarker marker, const char* stageName, uint32_t stageIndex) {
		if (!emitPCLMarkers || !slPCLSetMarker || !frameToken)
			return;
		const sl::Result markerResult = slPCLSetMarker(marker, *frameToken);
		if (markerResult != sl::Result::eOk) {
			static Util::OnceFlag markerErrorLogged[2];
			const uint32_t boundedStageIndex = std::min(stageIndex, 1u);
			if (!markerErrorLogged[boundedStageIndex].First())
				return;
			logger::warn(
				"[Streamline] slPCLSetMarker({}) failed: {}",
				stageName,
				magic_enum::enum_name(markerResult));
		}
	};

	SetDLSSOptions(vp, outputWidth);

	sl::ResourceTag tags[] = {
		{ &colorInRes, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eOnlyValidNow, &extentIn },
		{ &colorOutRes, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eOnlyValidNow, &extentOut },
		{ &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extentIn },
		{ &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extentIn },
		{ &reactiveMaskRes, sl::kBufferTypeBiasCurrentColorHint, sl::ResourceLifecycle::eValidUntilPresent, &extentIn },
		{ &transparencyMaskRes, sl::kBufferTypeTransparencyHint, sl::ResourceLifecycle::eValidUntilPresent, &extentIn }
	};

	slSetTag(vp, tags, _countof(tags), context);

	sl::ViewportHandle view(vp);
	const sl::BaseStructure* inputs[] = { &view };

	auto state = globals::state;
	if (state->frameAnnotations)
		state->BeginPerfEvent("DLSS Evaluate");

	emitPCLMarker(sl::PCLMarker::eRenderSubmitStart, "DLSS-EvaluateStart", 0);
	sl::Result evalResult = slEvaluateFeature(sl::kFeatureDLSS, *frameToken, inputs, _countof(inputs), context);
	emitPCLMarker(sl::PCLMarker::eRenderSubmitEnd, "DLSS-EvaluateEnd", 1);

	if (state->frameAnnotations)
		state->EndPerfEvent();

	if (evalResult != sl::Result::eOk) {
		static Util::OnceFlag evalErrorLogged;
		if (evalErrorLogged.First())
			logger::error("[Streamline] slEvaluateFeature failed result={}", (int)evalResult);
	}
}

bool Streamline::Upscale(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_reactiveMask, ID3D11Resource* a_transparencyCompositionMask, ID3D11Resource* a_motionVectors)
{
	auto renderer = globals::game::renderer;
	auto& depthTexture = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	float2 screenSize{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight };
	auto renderSize = Util::ConvertToDynamic(screenSize);

	sl::Extent extentIn{ 0, 0, (uint)renderSize.x, (uint)renderSize.y };
	sl::Extent extentOut{ 0, 0, (uint)screenSize.x, (uint)screenSize.y };

	auto& upscaling = globals::features::upscaling;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	ID3D11Resource* colorIn = a_upscalingTexture;
	ID3D11Resource* colorOut = upscaling.sharpenerTexture ? upscaling.sharpenerTexture->resource.get() : a_upscalingTexture;
	const bool direct = colorOut && colorOut != colorIn && main.UAV &&
	                    !(upscaling.settings.sharpnessEnabledDLSS && upscaling.settings.sharpnessDLSS > 0.0f) &&
	                    extentIn.width >= 16 && extentIn.height >= 16 &&
	                    extentIn.width < extentOut.width && extentIn.height < extentOut.height;
	if (direct) {
		// Keep DLSS input and output separate by copying the smaller input instead of the full result.
		const D3D11_BOX box{ 0, 0, 0, extentIn.width, extentIn.height, 1 };
		globals::d3d::context->CopySubresourceRegion(colorOut, 0, 0, 0, 0, colorIn, 0, &box);
		std::swap(colorIn, colorOut);
	}

	EvaluateDLSS(viewport,
		colorIn, colorOut,
		REX::W32::AsReal(depthTexture.texture), a_motionVectors, a_reactiveMask, a_transparencyCompositionMask,
		extentIn, extentOut, (uint)screenSize.x);
	return direct;
}

void Streamline::UpdateReflex()
{
	if (!initialized || !reflexSupportedOnCurrentAdapter || !featureReflex || !slReflexSetOptions)
		return;

	const auto applyReflexOptionsIfChanged = [&](const sl::ReflexOptions& options, const char* onFailMessage) {
		if (reflexOptionsCache.valid &&
			reflexOptionsCache.mode == options.mode &&
			reflexOptionsCache.frameLimitUs == options.frameLimitUs &&
			reflexOptionsCache.useMarkersToOptimize == options.useMarkersToOptimize) {
			return;
		}

		if (SL_FAILED(result, slReflexSetOptions(options))) {
			logger::error("[Streamline {}] {}: {}", instanceTag, onFailMessage, magic_enum::enum_name(result));
			return;
		}

		reflexOptionsCache.valid = true;
		reflexOptionsCache.mode = options.mode;
		reflexOptionsCache.frameLimitUs = options.frameLimitUs;
		reflexOptionsCache.useMarkersToOptimize = options.useMarkersToOptimize;
	};

	const auto& upscaling = globals::features::upscaling;
	// The DX11 instance stands down whenever the D3D12 proxy presents: with DLSS-G the DX12
	// instance drives Reflex instead, and FSR frame generation runs without Reflex.
	if (renderAPI == sl::RenderAPI::eD3D11 && upscaling.IsFrameGenerationDx12PathActive()) {
		sl::ReflexOptions disabledOptions{};
		disabledOptions.mode = sl::ReflexMode::eOff;
		disabledOptions.frameLimitUs = 0u;
		disabledOptions.useMarkersToOptimize = false;
		applyReflexOptionsIfChanged(disabledOptions, "Failed to disable Reflex while frame-generation DX12 path is active");
		return;
	}

	auto& settings = globals::features::upscaling.settings;

	sl::ReflexOptions options{};
	// DLSS-G requires at least eLowLatency while it generates frames.
	const bool reflexRequested = settings.reflexLowLatencyMode || (renderAPI == sl::RenderAPI::eD3D12 && upscaling.ShouldPrepareFrameGeneration());
	if (!reflexRequested) {
		options.mode = sl::ReflexMode::eOff;
	} else {
		options.mode = settings.reflexLowLatencyBoost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
	}

	const float originalReflexFPSLimit = settings.reflexFPSLimit;
	float reflexFPSLimit = originalReflexFPSLimit;
	if (!std::isfinite(reflexFPSLimit)) {
		reflexFPSLimit = 60.0f;
		settings.reflexFPSLimit = reflexFPSLimit;
		logger::warn("[Streamline {}] reflexFPSLimit is not finite ({}), using {}", instanceTag, originalReflexFPSLimit, reflexFPSLimit);
	}
	const float fpsLimit = std::clamp(reflexFPSLimit, 20.0f, 240.0f);
	options.frameLimitUs = settings.reflexUseFPSLimit ? static_cast<uint32_t>(std::lround(1000000.0 / static_cast<double>(fpsLimit))) : 0u;
	options.useMarkersToOptimize = settings.reflexUseMarkersToOptimize && featurePCL;

	applyReflexOptionsIfChanged(options, "Failed to apply Reflex options");

	if (!slReflexSleep)
		return;

	if (options.mode == sl::ReflexMode::eOff && options.frameLimitUs == 0)
		return;

	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0;
	// PollInputDevices can run more than once; sleep must happen once per frame token.
	if (lastReflexSleepFrame == currentFrame)
		return;

	if (!EnsureFrameToken())
		return;

	lastReflexSleepFrame = currentFrame;
	if (SL_FAILED(result, slReflexSleep(*frameToken))) {
		logger::warn("[Streamline {}] Reflex sleep call failed: {}", instanceTag, magic_enum::enum_name(result));
	}

	// The frame's simulation begins right after the Reflex sleep returns; the matching
	// eSimulationEnd and the render/present markers are emitted on the present path.
	if (renderAPI == sl::RenderAPI::eD3D12)
		EmitPCLMarker(sl::PCLMarker::eSimulationStart);
}

void Streamline::EmitPCLMarker(sl::PCLMarker a_marker)
{
	if (!initialized || !featurePCL || !slPCLSetMarker)
		return;
	if (!EnsureFrameToken())
		return;

	if (SL_FAILED(result, slPCLSetMarker(a_marker, *frameToken))) {
		static Util::OnceFlag errorLogged;
		if (errorLogged.First())
			logger::warn("[Streamline {}] slPCLSetMarker({}) failed: {}", instanceTag,
				magic_enum::enum_name(a_marker), magic_enum::enum_name(result));
	}
}

void Streamline::ConfigureDLSSG(bool enabled)
{
	if (!initialized || !slDLSSGSetOptions)
		return;

	const auto& upscalingSettings = globals::features::upscaling.settings;
	sl::DLSSGOptions options{};
	options.mode = enabled ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
	options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
	options.numFramesToGenerate = std::clamp<uint32_t>(upscalingSettings.dlssgFramesToGenerate, 1, dlssgMaxFramesToGenerate);
	if (const auto dynamic = DLSSGDynamic::Select(enabled, dlssgDynamicSupported, upscalingSettings.dlssgDynamic, upscalingSettings.dlssgDynamicTargetFPS, Upscaling::kDLSSGDynamicTargetFPSMax); dynamic.dynamic) {
		options.mode = sl::DLSSGMode::eDynamic;
		options.dynamicTargetFrameRate = dynamic.targetFrameRate;
	}

	if (SL_FAILED(result, slDLSSGSetOptions(viewport, options))) {
		static Util::OnceFlag errorLogged;
		if (errorLogged.First())
			logger::error("[Streamline DX12] slDLSSGSetOptions failed: {}", magic_enum::enum_name(result));
		return;
	}

	if (options.mode != lastSentDLSSGMode || options.numFramesToGenerate != lastSentDLSSGFrames || options.dynamicTargetFrameRate != lastSentDLSSGTargetFPS) {
		lastSentDLSSGMode = options.mode;
		lastSentDLSSGFrames = options.numFramesToGenerate;
		lastSentDLSSGTargetFPS = options.dynamicTargetFrameRate;
		if (upscalingSettings.streamlineLogLevel >= 2) {
			logger::info("[Streamline DX12] DLSS-G options: mode={}, numFramesToGenerate={}, dynamicTargetFrameRate={}",
				magic_enum::enum_name(options.mode), options.numFramesToGenerate, options.dynamicTargetFrameRate);
		}
	}

	if (enabled) {
		dlssgResourcesRetained = true;
	} else if (!upscalingSettings.frameGenerationMode && dlssgResourcesRetained) {
		if (SL_FAILED(result, slFreeResources(sl::kFeatureDLSS_G, viewport))) {
			static Util::OnceFlag errorLogged;
			if (errorLogged.First())
				logger::error("[Streamline DX12] Failed to free DLSS-G resources: {}", magic_enum::enum_name(result));
			return;
		}
		dlssgResourcesRetained = false;
		dlssgInputFence.Reset();
	}
}

void Streamline::TrackDLSSGInputFence()
{
	lastDLSSGFramesPresented = 0;
	if (!initialized || !slDLSSGGetState || !dlssgResourcesRetained)
		return;

	sl::DLSSGState state{};
	if (SL_FAILED(result, slDLSSGGetState(viewport, state, nullptr))) {
		dlssgInputTargetStale = true;
		static uint32_t stateFailCount = 0;
		if (++stateFailCount % 60 == 0) {
			logger::warn("[Streamline DX12] slDLSSGGetState has failed {} times: {}", stateFailCount, magic_enum::enum_name(result));
		}
		return;
	}

	dlssgInputFence.Track(static_cast<ID3D12Fence*>(state.inputsProcessingCompletionFence), state.lastPresentInputsProcessingCompletionFenceValue);
	dlssgInputTargetStale = false;
	++dlssgInputTargetsTracked;
	if (lastSentDLSSGMode == sl::DLSSGMode::eOff)
		return;

	lastDLSSGFramesPresented = state.numFramesActuallyPresented;
	if (state.status != lastDLSSGStatus) {
		lastDLSSGStatus = state.status;
		if (state.status != sl::DLSSGStatus::eOk) {
			logger::warn("[Streamline DX12] DLSS-G not generating frames this session: status={}",
				magic_enum::enum_name(state.status));
		} else {
			logger::info("[Streamline DX12] DLSS-G status recovered to eOk, now generating frames");
		}
	}

	// status eOk does not confirm interpolation; numFramesActuallyPresented does.
	if (globals::features::upscaling.settings.streamlineLogLevel >= 2) {
		static uint32_t callCount = 0;
		if (++callCount % 120 == 0) {
			logger::info("[Streamline DX12] DLSS-G presented {} frames since last query (mode={}, requested {}x)",
				lastDLSSGFramesPresented, magic_enum::enum_name(lastSentDLSSGMode), lastSentDLSSGFrames + 1);
		}
	}
}

void Streamline::QueueWaitForDLSSGInputs(ID3D12CommandQueue* a_queue)
{
	auto* fence = dlssgInputFence.GetFence();
	if (!a_queue || !fence || !dlssgResourcesRetained || !dlssgInputFence.IsBehind(fence->GetCompletedValue()))
		return;

	if (FAILED(a_queue->Wait(fence, dlssgInputFence.GetTarget()))) {
		static Util::OnceFlag errorLogged;
		if (errorLogged.First())
			logger::warn("[Streamline DX12] Could not queue a wait on the DLSS-G input fence");
	}
}

sl::Extent Streamline::GetDLSSGRenderExtent()
{
	const auto& resolutionScale = globals::features::upscaling.resolutionScale;
	return { 0, 0,
		static_cast<uint32_t>(globals::game::graphicsState->screenWidth * resolutionScale.x),
		static_cast<uint32_t>(globals::game::graphicsState->screenHeight * resolutionScale.y) };
}

void Streamline::TagDX12Resources(ID3D12GraphicsCommandList* cmdList,
	ID3D12Resource* depth, ID3D12Resource* mvec, ID3D12Resource* hudLessColor,
	ID3D12Resource* uiColorAndAlpha, uint32_t width, uint32_t height)
{
	if (!initialized || !slSetTagForFrame || !frameToken || !cmdList)
		return;

	sl::Extent extent{ 0, 0, width, height };

	// Depth and motion vectors hold valid data only in the render-resolution subrect of
	// their display-sized targets; declare that extent, matching the FSR FG dispatch.
	auto renderExtent = GetDLSSGRenderExtent();

	sl::Resource depthRes = { sl::ResourceType::eTex2d, depth, D3D12_RESOURCE_STATE_COMMON };
	sl::Resource mvecRes = { sl::ResourceType::eTex2d, mvec, D3D12_RESOURCE_STATE_COMMON };
	sl::Resource hudLessRes = { sl::ResourceType::eTex2d, hudLessColor, D3D12_RESOURCE_STATE_COMMON };
	sl::Resource uiRes = { sl::ResourceType::eTex2d, uiColorAndAlpha, D3D12_RESOURCE_STATE_COMMON };

	// The UI alpha tag lets DLSS-G composite the HUD onto generated frames instead of
	// interpolating HUD pixels as scene motion. It must stay the last entry so the tag
	// count can drop it when no UI buffer exists this frame.
	sl::ResourceTag tags[] = {
		{ &depthRes, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
		{ &mvecRes, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
		{ &hudLessRes, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &extent },
		{ &uiRes, sl::kBufferTypeUIColorAndAlpha, sl::ResourceLifecycle::eValidUntilPresent, &extent },
	};
	const uint32_t numTags = uiColorAndAlpha ? _countof(tags) : _countof(tags) - 1;

	slSetTagForFrame(*frameToken, viewport, tags, numTags, cmdList);
}

/**
 * @brief Releases DLSS resources and disables DLSS for the current viewport.
 *
 * Sets the DLSS mode to off and frees all DLSS-related resources associated with the viewport.
 */
void Streamline::DestroyDLSSResources()
{
	sl::DLSSOptions dlssOptions{};
	dlssOptions.mode = sl::DLSSMode::eOff;

	slDLSSSetOptions(viewport, dlssOptions);
	slFreeResources(sl::kFeatureDLSS, viewport);
}
