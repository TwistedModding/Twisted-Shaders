#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "FurShells/InertiaSpring.h"
#include "Utils/LastUpload.h"

/**
 * @brief Grows layered fur at draw time on Lighting meshes whose diffuse texture has a `_shell.dds` beside it.
 * @details A fur pass replaces the engine's draw with instanced draws of every layer: a depth prepass, then shading
 *          against the depth it wrote. With Hide Fur Under Clothing, in-world passes draw their base mesh normally and
 *          their shells are replayed just before blended decals, testing each strand root against the finished scene depth.
 */
struct FurShells : Feature
{
	virtual inline std::string GetName() override { return "Fur Shells"; }
	virtual std::string GetDisplayName() override { return T("feature.fur_shells.name", "Fur Shells"); }
	virtual inline std::string GetShortName() override { return "FurShells"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.fur_shells.description", "Grows layered fur on armors and creatures at draw time from the shell textures that fur mesh mods ship, so the layered meshes themselves are no longer needed."),
			{ T("feature.fur_shells.key_feature_1", "Uses the _shell.dds texture next to an armor or creature texture"),
				T("feature.fur_shells.key_feature_2", "Works on any body shape, refit or physics mesh"),
				T("feature.fur_shells.key_feature_3", "Shell count drops with distance"),
				T("feature.fur_shells.key_feature_4", "Adjustable length, density and droop") } };
	}

	/** @brief Global fur settings, used for every shell texture that has no override. */
	struct Settings
	{
		bool Enabled = true;
		uint32_t ShellCount = 12;
		float Length = 1.2f;
		float BodyLength = 0.4f;
		float Droop = 0.15f;
		float RootThreshold = 0.0f;
		float TipThreshold = 1.0f;
		float RootDarkening = 0.6f;
		float ShellColor = 1.0f;
		float FadeStart = 700.0f;
		float FadeEnd = 2500.0f;
		bool HideCoveredFur = true;
		bool OverlayFur = true;
		float MinFurPixels = 0.0f;
		float InertiaStrength = 1.0f;
		uint32_t InertiaPreset = static_cast<uint32_t>(FurInertia::Preset::Stylized);
		float InertiaFrequency = FurInertia::Tuning{}.frequencyHz;
		float InertiaGain = FurInertia::Tuning{}.gain;
		float InertiaLengthExponent = FurInertia::Tuning{}.lengthExponent;
		float InertiaDroopExponent = FurInertia::Tuning{}.droopExponent;
		float InertiaMaxBend = FurInertia::Tuning{}.maxBend;
	} settings;

	/** @brief Per-shell-texture values, loaded from the .json beside the texture. */
	struct ShellOverride
	{
		bool Enabled = true;
		uint32_t ShellCount = 12;
		float Length = 1.2f;
		float Droop = 0.15f;
		float RootThreshold = 0.0f;
		float TipThreshold = 1.0f;
		float RootDarkening = 0.6f;
		float ShellColor = 1.0f;
		float FadeStart = 700.0f;
		float FadeEnd = 2500.0f;
	};

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void SetupResources() override;
	virtual void PostPostLoad() override;
	/** @brief Installs the geometry hooks, after Soft Body's, so the shells take the deformed vertex variant it selects. */
	virtual void DataLoaded() override;
	virtual void Reset() override;
	virtual void GenerateShaderPermutations(RE::BSShader* a_shader) override;

	/** @brief Replays the deferred fur passes after terrain blending and before blended decals. */
	virtual void OnBeforeBlendedDecals() override;

	/**
	 * @brief Starts a fur pass for the render pass the engine just set up, or defers it when covered-fur hiding is on.
	 * @param a_shader The lighting shader that set up the pass.
	 * @param a_pass The render pass about to draw.
	 */
	void BeginPass(RE::BSShader* a_shader, RE::BSRenderPass* a_pass);

	/** @brief Ends the active fur pass and restores the engine's shaders. */
	void EndPass();

	/**
	 * @brief Replaces one engine draw with the instanced fur draws when a fur pass is active.
	 * @param a_indexCount Index count of the engine draw.
	 * @param a_startIndexLocation First index of the engine draw.
	 * @param a_baseVertexLocation Base vertex of the engine draw.
	 * @return True when the engine draw must not reach the device: the fur draws replaced it, or a replay already drew its base mesh.
	 */
	bool DrawShells(UINT a_indexCount, UINT a_startIndexLocation, INT a_baseVertexLocation);

	/** @brief True while a fur pass is active or deferred passes are replaying. */
	bool IsDrawing() const { return instanceCount != 0 || replaying; }

	/** Reports whether a repeated material needs distance-dependent shell passes. */
	bool NeedsIndividualDraw(RE::BSRenderPass* a_pass);

private:
	struct Hooks;

	/** @brief Mirrors FurShells::FurShellData in FurShells.hlsli. */
	struct PerPass
	{
		float Length;
		float ShellCount;
		float Droop;
		float RootThreshold;
		float TipThreshold;
		float RootDarkening;
		float ShellColor;
		float RootTest;
		float Density;
		float TipWeight;
		float SingleChannel = 0.0f;
		float ShellEncoding = 0.0f;
		float3 Inertia;
		float Pad2 = 0.0f;
	};
	static_assert(sizeof(PerPass) == 64);

	struct DeferredPass
	{
		RE::BSRenderPass* pass = nullptr;
		uint32_t technique = 0;
		bool alphaTest = false;
		uint32_t renderFlags = 0;
		uint32_t cullMode = 0;
	};

	struct ShellData
	{
		ShellOverride values;
		bool overridden = false;
		bool skin = false;
	};

	struct Entry
	{
		RE::BSFixedString name;
		RE::NiSourceTexturePtr shell;
		ShellData* data = nullptr;
		bool emptyOverlay = false;
	};

	struct ShellLookup
	{
		RE::NiSourceTexture* shell = nullptr;
		ShellData* data = nullptr;
		bool resolved = false;
		bool emptyOverlay = false;
	};

	/** @brief A skinned fur mesh drawn this frame, which the RaceMenu overlays drawn over the same body reuse. */
	struct FrameBody
	{
		RE::NiSkinPartition* partition = nullptr;
		RE::NiAVObject* rootParent = nullptr;
		RE::BSGeometry* geometry = nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> shellView;
		winrt::com_ptr<ID3D11ShaderResourceView> normalView;
		PerPass perPass{};
		bool deferred = false;
	};

	struct DepthStates
	{
		winrt::com_ptr<ID3D11DepthStencilState> source;
		winrt::com_ptr<ID3D11DepthStencilState> prepass;
		winrt::com_ptr<ID3D11DepthStencilState> shade;
		winrt::com_ptr<ID3D11DepthStencilState> overlay;
	};

	/** @brief Inertia spring of one geometry and the last frame it was advanced. */
	struct InertiaState
	{
		FurInertia::Spring spring;
		uint32_t frame = 0;
	};

	ShellLookup FindShell(RE::BSRenderPass* a_pass);
	const FrameBody* FindFrameBody(RE::BSGeometry* a_geometry) const;
	void RecordFrameBody(RE::NiSkinInstance* a_skinInstance, RE::BSGeometry* a_geometry, const PerPass& a_perPass, ID3D11ShaderResourceView* a_shellView, ID3D11ShaderResourceView* a_normalView, bool a_deferred);

	/** @brief Advances the geometry's inertia spring once per frame and returns the world-space tip lag in game units. */
	float3 GetInertia(const RE::BSGeometry* a_geometry, float a_length, float a_droop);

	/** @brief The spring tuning the selected inertia preset stands for; Custom uses the sliders. */
	FurInertia::Tuning GetInertiaTuning() const;

	/** @brief Draws the inertia preset selector and, for Custom, its tuning sliders. */
	void DrawInertiaSettings();

	void BeginOverlayPass(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, const FrameBody& a_body);
	void BindPass(const PerPass& a_perPass, ID3D11ShaderResourceView* a_shellView, ID3D11ShaderResourceView* a_normalView);
	const DepthStates* GetDepthStates(ID3D11DepthStencilState* a_source);
	ShellOverride GetGlobalValues(bool a_skin) const;
	void LoadOverride(const std::string& a_shellPath, ShellData& a_data);
	bool SaveOverride(const std::string& a_shellPath, const ShellOverride& a_values, std::string& a_outputPath);
	void UpdateOverrideFadeEnd();
	void DrawOverrideSettings();
	bool CopySceneDepth();

	std::unordered_map<std::string, ShellData> shellTextures;
	std::string selectedShellName;
	ShellData* selectedShell = nullptr;
	std::string overrideStatus;
	bool overrideStatusFailed = false;
	float overrideFadeEnd = 0.0f;

	DeferredPass currentPass;
	std::vector<DeferredPass> deferredPasses;
	std::vector<DeferredPass> deferredOverlayPasses;
	std::vector<FrameBody> frameBodies;
	winrt::com_ptr<ID3D11Texture2D> depthCopy;
	winrt::com_ptr<ID3D11ShaderResourceView> depthCopyView;
	bool depthCopyFailed = false;
	bool deferralClosed = false;
	bool replaying = false;
	bool rootTest = false;
	bool overlayPass = false;

	std::unique_ptr<ConstantBuffer> perPassCB;
	winrt::com_ptr<ID3D11BlendState> noColorWrite;
	ankerl::unordered_dense::map<ID3D11DepthStencilState*, DepthStates> depthStates;
	ankerl::unordered_dense::map<RE::NiSourceTexture*, Entry> entries;
	ankerl::unordered_dense::set<std::string> missingShells;
	/** @brief False once a background scan proves no `_shell.dds` exists, so passes skip shell lookups; true until then. */
	std::atomic<bool> shellAssetsPresent{ true };

	ankerl::unordered_dense::map<const RE::BSGeometry*, InertiaState> inertiaStates;
	uint32_t frameIndex = 0;
	RE::NiSourceTexture* lastDiffuse = nullptr;
	ShellLookup lastLookup;
	Util::LastUpload<PerPass> lastPerPass;
	winrt::com_ptr<ID3D11VertexShader> savedVertexShader;
	winrt::com_ptr<ID3D11PixelShader> savedPixelShader;
	winrt::com_ptr<ID3D11Buffer> savedVertexBuffer;
	winrt::com_ptr<ID3D11Buffer> savedPixelBuffer;
	ID3D11VertexShader* furVertexShader = nullptr;
	ID3D11PixelShader* furPixelShader = nullptr;
	ID3D11PixelShader* depthPixelShader = nullptr;
	uint32_t instanceCount = 0;
	uint32_t resolveBudget = 0;
	uint32_t passCount = 0;
	uint32_t lastPassCount = 0;
};
