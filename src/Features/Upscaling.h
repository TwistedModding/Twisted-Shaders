#pragma once

#include "Feature.h"
#include "Upscaling/DX12SwapChain.h"
#include "Upscaling/FidelityFX.h"
#include "Upscaling/RCAS/RCAS.h"
#include "Upscaling/Streamline.h"
#include <algorithm>
#include <d3d11_4.h>
#include <d3d12.h>
#include <winrt/base.h>

/**
 * @brief Provides upscaling functionality including DLSS, FSR and TAA.
 *
 * This feature handles various upscaling methods and frame generation technologies
 * to improve performance while maintaining visual quality.
 */
struct Upscaling : Feature
{
private:
	static constexpr std::string_view MOD_ID = "156952";

public:
	// Feature interface
	virtual inline std::string GetName() override { return "Upscaling"; }
	virtual std::string GetDisplayName() override { return T("feature.upscaling.name", "Upscaling"); }
	virtual inline std::string GetShortName() override { return "Upscaling"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline bool IsCore() const override { return false; }
	virtual inline std::string_view GetCategory() const override { return FeatureCategories::kDisplay; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.upscaling.description", "Advanced upscaling and frame generation technologies for improved performance"),
			{ T("feature.upscaling.key_feature_1", "DLSS (Deep Learning Super Sampling) support"),
				T("feature.upscaling.key_feature_2", "FSR (FidelityFX Super Resolution) support"),
				T("feature.upscaling.key_feature_3", "TAA (Temporal Anti-Aliasing) support"),
				T("feature.upscaling.key_feature_4", "Frame generation for supported systems") } };
	};

	float2 jitter = { 0, 0 };

	enum class FrameGenMethod
	{
		kNone,
		kFSR,
		kDLSSG
	};

	enum class UpscaleMethod
	{
		kNONE,
		kTAA,
		kFSR,
		kDLSS
	};

	// Upscale preset indexed by numeric value: lower values (Quality) mean higher internal
	// render resolution; higher values (Ultra Performance) upscale more. Matches FfxFsr3QualityMode.
	enum class QualityMode : uint
	{
		kNativeAA = 0,
		kQuality = 1,
		kBalanced = 2,
		kPerformance = 3,
		kUltraPerformance = 4,
	};

	static constexpr uint32_t kFsr4RuntimeSelectionSchemaVersion = 1;

	struct Settings
	{
		uint upscaleMethod = (uint)UpscaleMethod::kDLSS;
		uint upscaleMethodNoDLSS = (uint)UpscaleMethod::kFSR;
		uint qualityMode = 1;  // Default to Quality (1=Quality, 2=Balanced, 3=Performance, 4=Ultra Performance, 0=Native AA)
		uint frameLimitMode = 1;
		uint frameGenerationMode = 1;
		uint frameGenerationForceEnable = 0;
		bool frameGenerationAllowInMenus = false;
		// Workaround for adapters where DLSS-G initializes successfully but silently
		// produces no interpolated frames; forces the FSR3 FG backend instead.
		bool preferFSRFrameGen = false;
		// Generated frames per real frame (1=2x). Clamped at apply time to the
		// hardware-reported DLSSGState::numFramesToGenerateMax.
		uint dlssgFramesToGenerate = 1;
		uint streamlineLogLevel = 0;  // 0=Off, 1=Default, 2=Verbose
		float sharpnessFSR = 0.0f;
		bool sharpnessEnabledDLSS = false;
		float sharpnessDLSS = 0.0f;
		uint presetDLSS = 0;  // 0=Default, 1=J, 2=K, 3=L, 4=M
		bool reflexLowLatencyMode = false;
		bool reflexLowLatencyBoost = false;
		bool reflexUseMarkersToOptimize = false;
		bool reflexUseFPSLimit = false;
		float reflexFPSLimit = 60.0f;

		// VR PerfMode auto-lock (default on): allocate engine render targets at upscaled-render
		// resolution to bank VRAM/bandwidth. Boot-locked (changing it re-allocates RTs at world load).
		// Engages only when ShouldEngagePerfMode() holds; a no-op otherwise (see GetUpscaleMethod area).
		bool renderAtUpscaleRes = true;

		// Explicit per-eye fraction of native HMD size (0 = Auto: preset-derived).
		// Boot-locked; the preset is inert while set. DLSS clamps into NGX range.
		float vrRenderScale = 0.0f;

		// Opt in to AMD's runtime FSR4 upscaler DLL on eligible RDNA4 hardware instead of the
		// host-linked FSR3 SDK; falls back to FSR3 on any failure.
		bool fsr4RuntimeEnable = false;

		// Tracks whether fsr4RuntimeEnable has been auto-migrated for the detected adapter.
		// Defaults to current so a fresh config needs no migration; LoadSettings resets it to
		// 0 when absent from JSON so pre-existing configs run the migration once.
		uint32_t fsr4RuntimeSelectionSchemaVersion = kFsr4RuntimeSelectionSchemaVersion;
	};

	Settings settings;

	// Single source of truth for restart-gated fields. Order is not load-bearing
	// — the call-site `DrawSettingDiff` invocations in DrawSettings() handle any
	// per-field conditional gating (e.g., qualityMode/upscaleMethod banners only
	// render while PerfMode's render-target hook is active). MCP discovery
	// reports the full set; clients can check feature state themselves.
	// presetDLSS is deliberately NOT here: Streamline::SetDLSSOptions reads
	// settings.presetDLSS per-frame and applies it via slDLSSSetOptions, so
	// it's already runtime-effective.
	inline static constexpr Util::Settings::RestartTable<Settings, 9> kRestartFields{ {
		UTIL_RESTART_FIELD(Settings, frameGenerationMode, "Frame Generation"),
		UTIL_RESTART_FIELD(Settings, frameGenerationForceEnable, "Force Enable Frame Generation"),
		UTIL_RESTART_FIELD(Settings, preferFSRFrameGen, "Prefer AMD FSR Frame Generation"),
		UTIL_RESTART_FIELD(Settings, renderAtUpscaleRes, "Render at Upscaled Resolution"),
		UTIL_RESTART_FIELD(Settings, streamlineLogLevel, "Streamline Logging"),
		UTIL_RESTART_FIELD(Settings, upscaleMethod, "Upscaling Method"),
		UTIL_RESTART_FIELD(Settings, qualityMode, "Upscale Preset"),
		UTIL_RESTART_FIELD(Settings, vrRenderScale, "VR Render Scale"),
		// CreateUpscalingTextureResources (which allocates runtimeFsrDepthTexture)
		// only runs on an upscale-method change, not on this toggle -- restart-gate
		// it so a mid-session flip can't select the runtime provider without ever
		// allocating the texture Upscale() then dereferences.
		UTIL_RESTART_FIELD(Settings, fsr4RuntimeEnable, "Use Runtime FSR4"),
	} };
	Util::Settings::BootSnapshot<Settings> bootSnapshot{ kRestartFields };

	struct JitterCB
	{
		float2 jitter;
		float useWideKernel;
		float pad0;
	};

	struct UpscalingDataCB
	{
		float2 trueSamplingDim;
		float2 pad0;
	};

	struct CameraMotionVectorsCB
	{
		float4x4 curViewProjUnjitteredInverse;
		float4x4 prevViewProjUnjittered;
	};

	ConstantBuffer* jitterCB = nullptr;
	ConstantBuffer* upscalingDataCB = nullptr;
	ConstantBuffer* cameraMotionVectorsCB = nullptr;

	// True while the current menu frame's MV buffer holds camera-derived motion
	// (written by FillMenuCameraMotionVectors); gates the upscalers' menu reset.
	bool menuCameraMVsValid = false;

	// Runtime state
	bool isWindowed = false;
	bool lowRefreshRate = false;
	bool fidelityFXMissing = false;
	bool d3d12SwapChainActive = false;

	// Timing and scaling
	double refreshRate = 0.0f;
	float2 resolutionScale = { 1.0f, 1.0f };
	LARGE_INTEGER qpf;

	// FG FPS Measurement for Overlay
	bool IsFrameGenerationDx12PathActive() const;
	bool IsFrameGenerationActive() const;
	bool ShouldUseFrameGenerationThisFrame() const;
	bool IsUpscalingActive() const;

	// Feature interface overrides
	virtual void DrawSettings() override;
	/** @brief Hub view: the upscale preset slider, bound to the same setting DrawSettings shows. */
	void DrawVRPerformanceSettings() override;
	std::string GetVRPerformanceSectionLabel() override { return GetDisplayName(); }
	int GetVRPerformanceOrder() const override { return 10; }
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	// Single source of truth for individual-field settings writes from outside the settings
	// UI (e.g. the SKSE plugin API), so each field's LoadSettings-equivalent side effects
	// (cross-feature clamps, method-slot selection) apply the same way regardless of caller.
	// Mirrors LoadSettings' bound: qualityMode has 5 valid QualityMode values (0-4).
	void SetQualityMode(uint qualityMode) { settings.qualityMode = std::min(qualityMode, 4u); }
	void SetPresetDLSS(uint presetDLSS) { settings.presetDLSS = presetDLSS; }
	// Mirrors GetUpscaleMethod()'s no-PerfMode branch: without DLSS, the no-DLSS preference is
	// edited instead, and an out-of-range/DLSS method coerces to FSR.
	void SetPreferredUpscaleMethod(uint method)
	{
		if (streamline.featureDLSS)
			settings.upscaleMethod = method;
		else
			settings.upscaleMethodNoDLSS = std::min(method, static_cast<uint>(UpscaleMethod::kFSR));
	}
	virtual void DataLoaded() override;

	/**
	 * @brief Installs Direct3D-related hooks for device and factory creation.
	 *
	 * Loads FidelityFX support and patches the import address table (IAT) to redirect D3D11 device and DXGI factory creation functions to custom hook implementations.
	**/
	virtual void Load() override;
	virtual void PostPostLoad() override;
	virtual void SetupResources() override;

	UpscaleMethod GetUpscaleMethod() const;
	FrameGenMethod GetFrameGenMethod() const;

	/** @brief Localized display name for an Upscale Preset (0-4). */
	const char* GetQualityModeName(uint qualityMode) const;
	/** @brief FSR3 upscale ratio for an Upscale Preset (1.0x at Native AA). */
	static float GetQualityModeRatio(uint qualityMode);
	bool UsesDLSSGFrameGen() const;

	/** @brief Real:generated frame ratio for the active FG backend -- the single source
	 * of truth for pacing (FrameLimiter) and reporting (PerformanceOverlay). */
	uint GetFrameGenerationMultiplier() const;

	/** @brief Frame-generation runtime state for devbench (method, multiplier, DLSS-G status). */
	virtual json GetDiagnostics() override;

	void CheckResources(UpscaleMethod a_upscalemethod);
	void CreateUpscalingTextureResources(UpscaleMethod a_upscalemethod);
	void DestroyUpscalingTextureResources(UpscaleMethod a_upscalemethod);

	winrt::com_ptr<ID3D11ComputeShader> encodeTexturesCS[5];          // One for each UpscaleMethod
	winrt::com_ptr<ID3D11ComputeShader> encodeTexturesCSDepthOutput;  // FSR: converts R24G8_TYPELESS depth to R32_FLOAT
	ID3D11ComputeShader* GetEncodeTexturesCS();

	winrt::com_ptr<ID3D11PixelShader> depthRefractionUpscalePS;
	ID3D11PixelShader* GetDepthRefractionUpscalePS();

	winrt::com_ptr<ID3D11PixelShader> underwaterMaskUpscalePS;
	ID3D11PixelShader* GetUnderwaterMaskUpscalePS();

	winrt::com_ptr<ID3D11PixelShader> cameraMotionVectorsPS;
	ID3D11PixelShader* GetCameraMotionVectorsPS();

	/**
	 * @brief Writes camera-derived motion vectors into kMOTION_VECTOR from depth and the
	 *        unjittered view-proj delta. Valid only when nothing but the camera moves
	 *        (the main menu, where no geometry pass writes motion vectors).
	 *        Sets menuCameraMVsValid on success.
	 */
	void FillMenuCameraMotionVectors();

	winrt::com_ptr<ID3D11VertexShader> upscaleVS;
	ID3D11VertexShader* GetUpscaleVS();

	winrt::com_ptr<ID3D11DepthStencilState> upscaleDepthStencilState;
	winrt::com_ptr<ID3D11BlendState> upscaleBlendState;
	winrt::com_ptr<ID3D11RasterizerState> upscaleRasterizerState;

	// Helper: Create a Texture2D matching source format at a given size
	static eastl::unique_ptr<Texture2D> CreateTextureFromSource(ID3D11Resource* src, uint32_t width, uint32_t height,
		bool copyBindFlags = false, bool createSRV = false, bool createUAV = false, const char* name = nullptr);

	void ConfigureTAA();
	void ConfigureUpscaling(RE::BSGraphics::State* a_state);
	void Upscale();

	// D3D11 textures
	Texture2D* reactiveMaskTexture = nullptr;
	Texture2D* transparencyCompositionMaskTexture = nullptr;
	Texture2D* motionVectorCopyTexture = nullptr;
	Texture2D* sharpenerTexture = nullptr;
	Texture2D* runtimeFsrDepthTexture = nullptr;

	virtual void ClearShaderCache() override;

	// Static instances instead of singletons
	static inline Streamline streamline;      ///< DX11 instance: DLSS + Reflex + PCL
	static inline Streamline streamlineDX12;  ///< DX12 instance: DLSS-G frame generation
	static inline FidelityFX fidelityFX;      ///< AMD FSR frame generation
	static inline DX12SwapChain dx12SwapChain;
	static inline RCAS rcas;  ///< Standalone RCAS sharpening for DLSS

	winrt::com_ptr<ID3D11PixelShader> copyDepthToSharedBufferPS;

	float projectionPosScaleX = 0.0f;
	float projectionPosScaleY = 0.0f;

	float dynamicResolutionWidthRatio = 1.0f;
	float dynamicResolutionHeightRatio = 1.0f;

	bool previousUpscalingWasActive = false;
	bool depthUpscaleUseWideKernel = false;

	/**
	 * Set by MenuOpenCloseEventHandler when LoadingMenu closes (cell/worldspace transitions,
	 * initial load). Consumed at the start of Upscale() to force a one-frame DLSS feature
	 * rebuild.
	 */
	std::atomic<bool> pendingDLSSReset{ false };

	void CopySharedD3D12Resources();
	void PostDisplay();
	void PerformUpscaling();
	void UpscaleDepth();

	/**
	 * @brief Applies RCAS sharpening to the main render target after DLSS upscaling.
	 *
	 * Runs in HDR space before tonemapping. Only called when DLSS is active and sharpness > 0.
	 */
	void ApplySharpening();

	static void TimerSleepQPC(int64_t targetQPC);

	void FrameLimiter();

	static double GetRefreshRate(HWND a_window);

	// Unified interface methods - external code should use these instead of direct access
	void LoadUpscalingSDKs();  // Loads all SDKs at once
	HANDLE GetFrameLatencyWaitableObject() const;
	float GetFrameTime() const;

	// Backend interface methods
	bool IsBackendInitialized() const;
	void CheckBackendFeatures(IDXGIAdapter* adapter);
	void UpgradeBackendInterface(void** ppInterface);
	void SetBackendD3DDevice(ID3D11Device* device);
	void PostBackendDevice();

	// Module availability methods
	bool HasFrameGenModule() const;

	// Proxy interface methods
	void SetProxyD3D11Device(ID3D11Device* device);
	void SetProxyD3D11DeviceContext(ID3D11DeviceContext* context);
	void CreateProxySwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC swapChainDesc);
	void CreateProxySwapChainDirect(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC swapChainDesc);
	void CreateProxyInterop();
	IDXGISwapChain* GetProxySwapChain();

	using BlurResources = DX12SwapChain::BlurResources;

	// Get all D3D11 resources needed for background blur when D3D12 swap chain is active
	BlurResources GetBlurResources() const;

private:
	struct Main_UpdateJitter
	{
		static void thunk(RE::BSGraphics::State* a_state);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct MenuManagerDrawInterfaceStartHook
	{
		static void thunk(int64_t a1);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_PostProcessing
	{
		static void thunk(RE::ImageSpaceManager* a_this, uint32_t a3, RE::RENDER_TARGET a_target, void* a_4, bool a_5);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct SetScissorRect
	{
		static void thunk(RE::BSGraphics::Renderer* This, int a_left, int a_top, int a_right, int a_bottom);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct Main_RenderPrecipitation
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSFaceGenManager_UpdatePendingCustomizationTextures
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
		static bool Register();
	};
};
