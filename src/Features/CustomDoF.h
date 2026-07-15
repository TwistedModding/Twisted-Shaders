#pragma once

#include "Buffer.h"
#include "Feature.h"

namespace RE
{
	class ImageSpaceManager;
	class ImageSpaceEffect;
	class ImageSpaceShaderParam;
}

// Custom Depth of Field
//
// A compute-based, configurable depth-of-field post-process. The blur model is a port
// of Marty McFly's Advanced Depth of Field (signed circle of confusion, polygonal bokeh
// gather, separable gaussian post-blur, per-channel chromatic aberration), rebuilt as a
// chain of DX11 compute passes that runs on the upscaled HDR scene colour (kMAIN) just
// before the vanilla image-space tonemap.
//
// See features/Custom Depth of Field/DESIGN.md for render order and resource layout.
struct CustomDoF : Feature
{
	static constexpr std::string_view MOD_ID = "";

	virtual inline std::string GetName() override { return "Custom Depth of Field"; }
	virtual inline std::string GetShortName() override { return "CustomDoF"; }
	virtual std::string_view GetCategory() const override { return "Post-Processing"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	virtual void SetupResources() override;
	virtual void DataLoaded() override;
	virtual void PostPostLoad() override;
	virtual void ClearShaderCache() override;

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	enum class QualityPreset : int
	{
		kLow = 0,
		kMedium = 1,
		kHigh = 2,
		kCustom = 3,
	};

	struct Settings
	{
		bool Enabled = false;
		int Preset = (int)QualityPreset::kMedium;

		// Focus — ADOF normalised depth space ([0,1]); defaults match Marty's ADOF .ini.
		bool AutoFocus = true;
		float ManualFocusDistance = 0.05f;  // normalised depth [0,1] (ADOF .ini)
		float FocusSpeed = 4.0f;            // larger = snappier auto-focus pull
		float AutofocusCenterX = 0.5f;
		float AutofocusCenterY = 0.5f;
		// Sample radius (fraction of screen) the auto-focus searches around its centre. Wider
		// than ENB's tiny 0.05 box so the scene's foreground geometry is actually sampled
		// rather than just whatever sits at dead centre (often sky/distance).
		float AutofocusRadius = 0.25f;
		// Auto-focus near-bias constant. Auto focus weights samples by 1/(depth + bias): a
		// SMALL value snaps hard to the nearest pixel (ENB's 0.001 — but unstable: a stray twig
		// or sky gap hijacks focus and blurs the whole frame), a LARGER value averages the
		// focus region smoothly and is far more stable. 0.05 keeps a gentle near preference.
		float AutofocusNearBias = 0.05f;
		// Normalised depth above which a sample is treated as sky and excluded from auto focus,
		// so an open view can't drag focus to infinity (which switches the blur off). 1 = off.
		float AutofocusSkyReject = 0.9f;
		// Optional auto-focus clamp band (normalised depth). Defaults to [0,1] = DISABLED, to
		// match ENB ADOF (which applies no clamp — its inverse-depth-weighted sampling keeps
		// focus on near geometry). Tighten these only if auto focus misbehaves in some scene.
		float AutofocusMin = 0.0f;
		float AutofocusMax = 1.0f;

		// ADOF depth-linearisation ratio (far/near). ENB hardcodes 3000; the focus/hyperfocal
		// values below are tuned in the resulting normalised-depth space. Exposed so it can be
		// recalibrated against the normalised-depth debug view if the engine depth differs.
		float DepthLinearizeRatio = 3000.0f;

		// CoC / blur shaping (ADOF curves; HyperFocus is the hyperfocal distance).
		float HyperFocus = 0.052f;     // hyperfocal distance, normalised depth (ADOF .ini)
		float NearBlurCurve = 12.0f;   // ADOF near blur curve (12 ~= near blur off)
		float FarBlurCurve = 2.7f;     // ADOF far blur curve (exponent shaper, ADOF .ini)
		float NearBlurStrength = 0.0f;  // ADOF "Near blur mult"
		float FarBlurStrength = 1.0f;   // ADOF "Far blur mult"
		float MaxCoCRadius = 18.0f;     // ADOF "Bokeh shape max size"
		float DownsampleScale = 0.5f;   // ADOF "Blur render res mult"

		// Bokeh shape (ADOF defaults from the .ini).
		float BokehIntensity = 0.55f;
		int ShapeVertices = 6;
		int ShapeQuality = 5;          // gather rings
		float ShapeRoundness = -1.0f;  // ADOF "Bokeh shape roundness"
		float ShapeRotation = 15.0f;   // degrees
		float ShapeAnamorph = 1.0f;
		float GaussianWidth = 2.0f;

		// Chromatic aberration
		bool EnableChroma = true;
		float ChromaAmount = -1.0f;
		int ChromaMode = 2;

		// Target focus (TargetFocusNG broker). When the standalone TargetFocusNG.dll
		// publishes a focus target (TDM lock-on target, dialogue speaker, or an
		// external mod via its API), the focal plane racks to that target's distance,
		// fully replacing auto/manual focus while the target is active.
		bool TargetFocus = true;
		// Split-diopter: when the broker publishes several targets at once (lock-on +
		// dialogue, or external mods), the primary racks the focal plane as usual and
		// each additional target gets its own sharp focal plane in the CoC pass.
		bool TargetFocusMulti = true;

		// Behaviour
		bool DisableInMenus = true;
		bool DisableInFirstPerson = false;
		bool DebugCoC = false;
		bool DebugDepth = false;  // visualise ADOF-normalised scene depth (calibration)
		float FpsHandCutoff = 3.353e-5f;  // ADOF normalised depth; nearer geometry stays sharp
	} settings;

	struct alignas(16) CustomDoFCB
	{
		float2 FullRes;
		float2 RcpFullRes;
		float2 HalfRes;
		float2 RcpHalfRes;

		float2 DynamicResUVMax;
		float ManualFocus;
		float DepthLinearizeRatio;

		float NearBlurCurve;
		float FarBlurCurve;
		float HyperFocus;
		float NearBlurStrength;

		float FarBlurStrength;
		float MaxCoCRadius;
		float BokehIntensity;
		float ShapeRadius;

		int ShapeVertices;
		int ShapeQuality;
		float ShapeCurvature;
		float ShapeRotation;

		float ShapeAnamorph;
		float GaussianWidth;
		float2 GaussAxis;

		float ChromaAmount;
		int ChromaMode;
		float2 AutofocusCenter;

		float AutofocusRadius;
		float FocusLerp;
		uint EnableAutofocus;
		uint DebugView;  // 0 = scene, 1 = CoC, 2 = normalised depth heatmap

		float FpsHandCutoff;
		float DownsampleScale;
		uint FrameIndex;
		float CoCAlphaScale;

		// Active render region (dynamic resolution / pre-upscale area, in pixels).
		// Passes dispatch over and clamp to this; the full texture is larger.
		uint ActiveWidth;
		uint ActiveHeight;
		uint HalfActiveWidth;
		uint HalfActiveHeight;

		// Autofocus clamp band in ADOF-normalised depth: focus is clamped to [x, y] so a
		// camera angle can never collapse focus to the camera (whole frame blurs) or run it
		// off to the sky (no blur). Kept here in the old (unused) jitter slots so the CB
		// layout is unchanged.
		float2 FocusBand;
		float FocusNearBias;
		float FocusSkyReject;

		float4 CameraData;

		// Target focus published by the TargetFocusNG broker plugin: camera->target
		// distance in world (game) units, and the smoothed 0..1 activation blend.
		// The shader treats blend >= 0.5 as "target active" (full override of auto/
		// manual focus); the ramp tails only time the rack in and out. Blend 0 = off.
		float TargetFocusDistance;
		float TargetFocusBlend;
		float2 TargetFocusPad;

		// Up to 4 ADDITIONAL focal planes beyond the primary (split-diopter): world-unit
		// camera distances and per-plane 0..1 blends (0 = slot unused). The CoC pass
		// keeps a pixel sharp if ANY plane would (min |CoC| across planes).
		float4 ExtraFocusDistance;
		float4 ExtraFocusBlend;
	};
	STATIC_ASSERT_ALIGNAS_16(CustomDoFCB);

	// Lifecycle helpers
	void ApplyPreset(QualityPreset a_preset);
	void CompileComputeShaders();
	bool ShadersOK() const;
	void CheckResources();
	void CreateTextures(uint a_fullWidth, uint a_fullHeight);
	void ForceDisableVanillaDoF();

	// Per-frame entry point, invoked from the tonemap SetupTechnique hook.
	void Draw();
	CustomDoFCB BuildConstants() const;

	bool recompileFlag = false;
	bool warnedMissingResources = false;
	// True when sampling the kMAIN depth that Upscaling::UpscaleDepth has already
	// reconstructed to full output resolution (so depth UVs need no dynamic-res scale).
	bool depthIsFullRes = true;

	// Resources
	eastl::unique_ptr<ConstantBuffer> dofCB = nullptr;

	eastl::unique_ptr<Texture2D> texFocus[2] = { nullptr, nullptr };  // ping-pong 1x1 focus
	uint focusIndex = 0;

	// 1x1 CPU-readable copy of the focus target, populated only while a debug view is active,
	// so the settings panel can display the live auto-focus value for calibration.
	winrt::com_ptr<ID3D11Texture2D> focusStaging = nullptr;
	float lastFocusValue = 0.0f;

	eastl::unique_ptr<Texture2D> texCoC = nullptr;         // full-res signed CoC
	eastl::unique_ptr<Texture2D> texHalfColor = nullptr;   // half-res prefiltered colour + CoC
	eastl::unique_ptr<Texture2D> texHalfBokeh = nullptr;   // half-res bokeh result
	eastl::unique_ptr<Texture2D> texHalfTmp = nullptr;     // half-res gaussian scratch
	eastl::unique_ptr<Texture2D> texComposite = nullptr;   // full-res composited result

	uint fullWidth = 0;
	uint fullHeight = 0;
	float lastDownsampleScale = 0.5f;

	winrt::com_ptr<ID3D11SamplerState> pointClampSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> focusCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> cocCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> downsampleCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> bokehCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> gaussianCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> compositeCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> chromaCS = nullptr;

	// Runs DoF from the HDR tonemap/blend/cinematic shader's SetupTechnique (vfunc 0x2): after the
	// temporal upscaler / TAA resolve and upscaling, on the stable full-res HDR scene, just before
	// the tonemap draw. The vtable hook is version-robust and also covers the Fade variant used
	// during loading/fade transitions. The scene render target to operate on is supplied by the
	// render-call hook below (sceneColorRTIndex).
	struct BSIS_HDRTonemapBlendCinematic_SetupTechnique
	{
		static void thunk(RE::BSShader* a_shader, RE::BSShaderMaterial* a_material);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	struct BSIS_HDRTonemapBlendCinematicFade_SetupTechnique
	{
		static void thunk(RE::BSShader* a_shader, RE::BSShaderMaterial* a_material);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Hook on the ImageSpaceManager render call for the HDR tonemap (same site Effect11 uses).
	// a_source / a_target are the source/target render-target indices for the pass. We record
	// a_source so Draw() operates on the EXACT buffer the tonemap will read — kMAIN normally, or
	// kMAIN_COPY when an earlier image-space pass (e.g. Refraction) rerouted the scene out of
	// kMAIN. This call fires before upscaling finalises the scene, so it only records the index;
	// the DoF itself runs from the SetupTechnique hook (correct post-upscale timing).
	struct Main_HDRTonemap_Render
	{
		static void thunk(RE::ImageSpaceManager* a_manager, RE::ImageSpaceEffect* a_effect,
			uint32_t a_source, uint32_t a_target, RE::ImageSpaceShaderParam* a_param);
		static inline REL::Relocation<decltype(thunk)> func;
	};
	// Render-target index of the scene colour the tonemap reads this frame (set by the render
	// hook; defaults to kMAIN = 1). Draw() reads/writes this RT instead of always kMAIN.
	uint sceneColorRTIndex = 1;
};
