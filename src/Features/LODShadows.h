#pragma once

#include "Buffer.h"

#include <bit>

/** @brief Caches directional depth from terrain, distant objects and trees. */
struct LODShadows : Feature
{
	std::string GetName() override { return "LOD Shadows"; }
	std::string GetShortName() override { return "LODShadows"; }
	std::string GetDisplayName() override { return T("feature.lod_shadows.name", "LOD Shadows"); }
	std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	std::string_view GetShaderDefineName() override { return "LOD_SHADOWS"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override;

	struct Settings
	{
		bool EnableLODShadows = false;
		float UpdateBudgetMs = 0.1f;
		float DepthBias = 8.0f;
	} settings;

	/** @brief Loads and validates runtime settings. */
	void LoadSettings(json& a_json) override;
	/** @brief Serializes runtime settings. */
	void SaveSettings(json& a_json) override;
	/** @brief Restores defaults and invalidates cached depth. */
	void RestoreDefaultSettings() override;
	/** @brief Draws the localized feature controls. */
	void DrawSettings() override;
	/** @brief Creates the depth cache and standalone caster pipeline. */
	void SetupResources() override;
	/** @brief Recompiles the standalone caster shaders. */
	void ClearShaderCache() override;
	/** @brief Updates a bounded batch of casters and publishes completed maps. */
	void EarlyPrepass() override;
	/** @brief Filters the opaque receiver mask before directional lighting. */
	void Prepass() override;
	/** @brief Binds the completed maps for reflection shading. */
	void ReflectionsPrepass() override;
	/** @brief Invalidates depth when a saved game loads. */
	void GameLoaded() override;
	bool WantsDrawHook() const override { return true; }
	/** @brief Binds effect map data and comparison filtering after the engine sets up a draw. */
	void OnDraw() override;
	/** @brief Returns whether complete terrain maps can replace heightmap shadows. */
	bool ReplacesTerrainShadows() const;
	/** @brief Returns the comparison sampler for standalone pixel passes. */
	ID3D11SamplerState* GetComparisonSampler() const { return comparisonSampler.get(); }
	/** @brief View distance where the engine's directional cascades end, or zero without a sun shadow light. */
	static float GetNativeShadowDistance();
	/** @brief Pixel sampler slot shared with LOD shadow consumers. */
	static constexpr uint32_t kComparisonSamplerSlot = 12;

private:
	/** @brief Estimates shadow batch throughput from recent submitted work and GPU time. */
	class UpdateBudget
	{
	public:
		/** @brief Records a measured batch without letting a tiny batch dominate the estimate. */
		void Record(uint32_t a_triangles, double a_elapsedMs, double a_targetMs);
		/** @brief Returns the triangle allowance for one ordinary update batch. */
		uint32_t Triangles() const { return triangleBudget; }

	private:
		static constexpr uint32_t kMinimumTriangles = 256;
		static constexpr uint32_t kInitialTriangles = 8192;
		static constexpr uint32_t kMaximumTriangles = 4194304;
		static constexpr double kMaximumGrowth = 1.1;
		struct Sample
		{
			uint32_t triangles = 0;
			double elapsedMs = 0;
		};
		std::array<Sample, 16> samples{};
		size_t cursor = 0;
		uint32_t triangleBudget = kInitialTriangles;
	};

	static constexpr uint32_t kMapCount = 3;
	static constexpr uint32_t kDepthSlicesPerMap = 3;
	static constexpr uint32_t kDepthSliceCount = kMapCount * kDepthSlicesPerMap;
	static constexpr uint32_t kResolution = 2048;
	static constexpr uint32_t kDepthSlot = 71;
	static constexpr uint32_t kDataSlot = 72;
	static constexpr uint32_t kPixelDepthSlot = 56;
	static constexpr uint32_t kPixelDataSlot = 57;
	static constexpr uint32_t kMaskSlot = 75;
	static constexpr uint32_t kMaskDownsample = 2;
	static constexpr uint32_t kRayBoundsSlot = 54;
	static constexpr uint32_t kEffectMapBufferSlot = 7;
	static constexpr uint32_t kRayBoundsTileSize = 16;
	static constexpr uint32_t kRayBoundsResolution = kResolution / kRayBoundsTileSize;
	static constexpr uint32_t kRayBoundsMipCount = std::bit_width(kRayBoundsResolution);
	static constexpr uint32_t kHardwareComparison = 1;
	static constexpr uint32_t kRayBounds = 2;
	static constexpr uint32_t kQueryFrames = 4;
	static constexpr std::array<float, kMapCount> kMinimumHalfExtents{ 18432.0f, 55296.0f, 165888.0f };
	static constexpr std::array<double, kMapCount> kHistoryIntervalsMs{ 600.0, 1500.0, 2500.0 };

	struct alignas(16) MapData
	{
		DirectX::XMFLOAT4X4 worldToClip{};
		float4 parameters{};
		float4 filter{};
		DirectX::XMFLOAT4X4 historyWorldToClip{};
		float4 history{};
	};
	struct alignas(16) DrawData
	{
		DirectX::XMFLOAT4X4 worldToClip{};
		float4 uvTransform{ 1, 1, 0, 0 };
		float4 alpha{ 0, 1, 0, 0 };
		DirectX::XMFLOAT4X4 world{};
		float4 landBounds{};
	};
	static_assert(sizeof(MapData) == 176);
	static_assert(sizeof(DrawData) == 176);
	struct Caster
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		winrt::com_ptr<ID3D11Buffer> vertices;
		winrt::com_ptr<ID3D11Buffer> indices;
		winrt::com_ptr<ID3D11Buffer> instances;
		winrt::com_ptr<ID3D11ShaderResourceView> texture;
		RE::NiTransform transform;
		RE::NiBound bound;
		float4 uvTransform{ 1, 1, 0, 0 };
		float alphaThreshold = 0;
		float materialAlpha = 1;
		uint64_t vertexDescriptor = 0;
		uint32_t stride = 0;
		uint32_t indexCount = 0;
		uint32_t firstIndex = 0;
		uint32_t instanceStride = 0;
		uint32_t instanceCount = 1;
		bool lodLandscape = false;
		bool nativeShadowCaster = false;
	};
	struct Map
	{
		MapData data;
		RE::NiPoint3 center{};
		RE::NiPoint3 direction{};
		float halfExtent = 0;
		float depthRange = 0;
		uint32_t slice = 0;
		uint64_t scene = 0;
		uint32_t frame = 0;
		uint32_t transitionGeneration = 0;
		double completedTimeMs = 0;
		double blendDurationMs = 0;
		double buildDurationMs = 0;
		uint64_t triangleCount = 0;
		bool valid = false;
		bool terrainValid = false;
		bool rayBoundsValid = false;
	};
	/** @brief GPU timing of one update batch, read back a few frames later to size the next batches. */
	struct Query
	{
		winrt::com_ptr<ID3D11Query> disjoint;
		winrt::com_ptr<ID3D11Query> begin;
		winrt::com_ptr<ID3D11Query> end;
		uint32_t triangles = 0;
		bool immediateRefresh = false;
		bool budgetLimited = false;
		bool pending = false;
	};
	/** @brief Compute shader compiled on first use; a failed compile is not retried until ClearShaderCache(). */
	struct LazyComputeShader
	{
		winrt::com_ptr<ID3D11ComputeShader> shader;
		bool failed = false;
	};
	/** @brief Loaded geometry last collected for one static reference, reused until a full walk or its root changes. */
	struct LoadedRefEntry
	{
		RE::NiPointer<RE::NiAVObject> root;
		bool culled = false;
		uint64_t scanId = 0;
		std::vector<RE::NiPointer<RE::BSGeometry>> geometry;
	};

	void CompileShaders();
	ID3D11ComputeShader* GetComputeShader(LazyComputeShader& a_shader, const std::vector<std::pair<const char*, const char*>>& a_defines, const wchar_t* a_path, const char* a_name);
	void Invalidate();
	void Publish();
	/** @brief Allocates the depth map array and its ray bounds. They exist only while the feature is enabled. */
	void CreateMaps();
	/** @brief Frees the depth maps, ray bounds and receiver masks. */
	void ReleaseMaps();
	void CreateMaskResources();
	void DrawMask();
	void CollectTerrain();
	void CollectLoadedObjects(bool a_fullWalk);
	void CollectScene(bool a_refreshLoaded, bool a_fullWalk);
	void HashGeometry(RE::BSGeometry* a_geometry);
	enum class GeometrySource
	{
		LODTerrain,
		DistantObjectOrTree,
		LoadedTerrain,
		LoadedObject
	};
	void Collect(RE::NiAVObject* a_object, GeometrySource a_source);
	void AddCaster(RE::BSGeometry* a_geometry);
	void BeginMap(uint32_t a_index, const RE::NiPoint3& a_center, const RE::NiPoint3& a_direction);
	void UpdateMaps(const RE::NiPoint3& a_center, const RE::NiPoint3& a_direction, bool a_refreshImmediately);
	void RenderBatch(bool a_refreshImmediately);
	void CaptureDistantDepth();
	bool BuildRayBounds(uint32_t a_slice);
	void ResolveTimings();
	float GetHistoryBlend(uint32_t a_index) const;
	void PublishCompletedMaps(bool a_refreshImmediately);
	bool NeedsUpdate(uint32_t a_index, const RE::NiPoint3& a_position, const RE::NiPoint3& a_direction) const;
	bool Intersects(const Caster& a_caster) const;
	ID3D11InputLayout* GetLayout(const Caster& a_caster);

	std::atomic_bool resetRequested{ true };
	bool ready = false;
	bool clearPending = false;
	bool distantDepthCaptured = false;
	bool wasEnabled = false;
	uint32_t framesSinceCollect = 0;
	int32_t collectedGridX = 0;
	int32_t collectedGridY = 0;
	double frameTimeMs = 0;
	double frameDurationMs = 0;
	bool maskReady = false;
	bool maskFailed = false;
	std::array<uint32_t, 2> maskDimensions{};
	uint32_t worldSpaceID = 0;
	uint32_t transitionGeneration = 0;
	uint64_t sceneHash = 0;
	uint32_t terrainGeometryCount = 0;
	bool terrainAvailable = false;
	float4 landBounds{};
	float4 pendingLandBounds{};
	std::vector<RE::NiPointer<RE::BSGeometry>> visibleGeometry;
	std::vector<Caster> casters;
	std::vector<RE::NiPointer<RE::BSGeometry>> loadedGeometry;
	ankerl::unordered_dense::set<RE::BSGeometry*> collectedGeometry;
	ankerl::unordered_dense::map<RE::TESObjectREFR*, LoadedRefEntry> loadedRefCache;
	uint64_t loadedScanId = 0;
	uint32_t scansSinceFullWalk = 0;
	std::array<uint64_t, 4> sourceHashes{};
	std::array<uint32_t, 4> geometryCounts{};
	std::array<Map, kMapCount> maps;
	std::array<Map, kMapCount> previousMaps;
	std::array<Map, kMapCount> completedDepthMaps;
	Map pendingMap;
	int pendingIndex = -1;
	size_t casterIndex = 0;
	uint32_t indexOffset = 0;
	uint32_t instanceOffset = 0;
	uint32_t nextMap = 0;
	UpdateBudget updateBudget;
	uint32_t lastTriangles = 0;
	uint32_t unsupportedCasters = 0;
	std::array<Query, kQueryFrames> queries;
	uint32_t queryCursor = 0;
	winrt::com_ptr<ID3D11Texture2D> depthTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> depthSRV;
	winrt::com_ptr<ID3D11Texture2D> rayBoundsTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> rayBoundsSRV;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kRayBoundsMipCount> rayBoundsMipSRVs;
	std::array<std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kRayBoundsMipCount>, kDepthSliceCount> rayBoundsUAVs;
	std::array<winrt::com_ptr<ID3D11DepthStencilView>, kDepthSliceCount> depthViews;
	winrt::com_ptr<ID3D11RasterizerState> rasterizer;
	winrt::com_ptr<ID3D11RasterizerState> terrainRasterizer;
	winrt::com_ptr<ID3D11DepthStencilState> depthState;
	winrt::com_ptr<ID3D11SamplerState> alphaSampler;
	winrt::com_ptr<ID3D11SamplerState> comparisonSampler;
	std::unique_ptr<ConstantBuffer> drawBuffer;
	std::unique_ptr<Buffer> mapBuffer;
	std::unique_ptr<ConstantBuffer> effectMapBuffer;
	std::array<std::unique_ptr<Texture2D>, 2> maskTextures;
	std::unique_ptr<ConstantBuffer> maskBuffer;
	LazyComputeShader maskShader;
	LazyComputeShader filterShader;
	LazyComputeShader rayBoundsShader;
	LazyComputeShader rayBoundsReduceShader;
	winrt::com_ptr<ID3D11VertexShader> vertexShader;
	winrt::com_ptr<ID3D11VertexShader> treeVertexShader;
	winrt::com_ptr<ID3D11PixelShader> alphaShader;
	winrt::com_ptr<ID3DBlob> vertexBytecode;
	winrt::com_ptr<ID3DBlob> treeBytecode;
	std::array<std::unordered_map<uint64_t, winrt::com_ptr<ID3D11InputLayout>>, 2> layouts;
};
