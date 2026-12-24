#pragma once

#include "Buffer.h"
#include "LightLimitFix/LightAttach.h"
#include "LightLimitFix/LightRegistry.h"
#include "LightLimitFix/ReadbackRing.h"
#include "LightLimitFix/ShadowAtlas.h"
#include "OverlayFeature.h"

struct LightLimitFix : OverlayFeature
{
	/** @brief Mirrored in ClusterGrid.hlsli. */
	static constexpr uint32_t MAX_LIGHTS = 8192;
	/** @brief Lights the buffers hold at first; they double until MAX_LIGHTS. */
	static constexpr uint32_t INITIAL_LIGHTS = 1024;
	/** @brief Rooms a light's roomFlags can name. */
	static constexpr uint32_t MAX_ROOMS = 128;
	/** @brief Entries of the light list per cluster, on average. */
	static constexpr uint32_t INITIAL_CLUSTER_LIGHTS = 64;
	static constexpr uint32_t MAX_CLUSTER_LIGHTS = 256;

	struct ParticleLightConfig
	{
		bool cull = false;
	};

	struct ParticleLightConfigStore
	{
		ankerl::unordered_dense::map<std::string, ParticleLightConfig> configs;

		void Load();
	};

	struct ResolvedParticleLight
	{
		uint64_t key;  ///< Identifies the source geometry; never dereferenced
		RE::NiPoint3 position;
		RE::NiColorA color;
		float radius;
	};

	struct VertexColorCacheEntry
	{
		bool valid = false;
		bool colorManagementEnabled = false;
		bool acescgEnabled = false;
		ParticleLightConfig config{};
		RE::NiColorA baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	};

	ParticleLightConfigStore particleLightConfigs;

	eastl::hash_map<RE::BSGeometry*, VertexColorCacheEntry> vertexColorCache;
	eastl::vector<ResolvedParticleLight> queuedParticleLights;
	eastl::vector<ResolvedParticleLight> currentParticleLights;
	std::shared_mutex particleLightsMutex;

	/** @brief Inspect particle lights before their geometry draws. */
	bool WantsRenderPassSkipHook() const override { return true; }
	/** @brief Queue particle lights and skip only their culled source passes. */
	bool ShouldSkipRenderPass(const RE::BSRenderPass* a_pass) override;

public:
	virtual inline std::string GetName() override { return "Light Limit Fix"; }
	virtual std::string GetDisplayName() override { return T("feature.light_limit_fix.name", "Light Limit Fix"); }
	virtual inline std::string GetShortName() override { return "LightLimitFix"; }
	virtual inline std::string_view GetShaderDefineName() override { return "LIGHT_LIMIT_FIX"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.light_limit_fix.description", "Light Limit Fix removes the vanilla game's 4-light limit, allowing unlimited dynamic lights in scenes.\nThis dramatically improves lighting quality and enables more realistic illumination scenarios."),
			{ T("feature.light_limit_fix.key_feature_1", "Removes 4-light limit"),
				T("feature.light_limit_fix.key_feature_2", "Unlimited dynamic lights"),
				T("feature.light_limit_fix.key_feature_3", "Improved lighting quality"),
				T("feature.light_limit_fix.key_feature_4", "Enhanced visual realism") } };
	};

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	/** @brief Flags describing light properties for clustered rendering. */
	enum class LightFlags : std::uint32_t
	{
		PortalStrict = (1 << 0),
		Shadow = (1 << 1), /**< Has an engine shadow mask channel (shadowMaskIndex). */
		Simple = (1 << 2),
		ShadowCaster = (1 << 3),  /**< Is a BSShadowLight, whether or not it has shadow data this frame. */
		LocalShadow = (1 << 4),   /**< Has a cached local shadow slice (localShadowIndex). */
		Lightning = (1 << 5),     /**< Current-frame source; excluded from fog's light history. */
		NoWater = (1 << 6),       /**< BSLight::affectWater is off, so water skips it. */
		ContactShadow = (1 << 7), /**< Casts local contact shadows (Screen Space Shadows). */

		Initialised = (1 << 8),
		Disabled = (1 << 9),
		InverseSquare = (1 << 10),
		Linear = (1 << 11),
	};

	struct PositionOpt
	{
		float3 data;
		uint pad0;
	};

	struct alignas(16) LightData
	{
		float3 color;
		float fade = 1.0f;
		float radius;
		float invRadius;
		float fadeZone;
		float sizeBias;
		PositionOpt positionWS;
		uint128_t roomFlags = uint32_t(0);
		stl::enumeration<LightFlags> lightFlags;
		uint32_t shadowMaskIndex = 0;
		uint32_t localShadowIndex = 0;
		uint pad1;
	};
	STATIC_ASSERT_ALIGNAS_16(LightData);

	static constexpr uint32_t SHADOW_MASK_CHANNEL_COUNT = 4;
	static constexpr uint32_t NO_SHADOW_MASK_INDEX = 255;
	static constexpr uint32_t ENGINE_SHADOW_MAP_SLICES = 8;
	static constexpr uint32_t MIN_LOCAL_SHADOW_SLOTS = 4;
	static constexpr uint32_t MAX_LOCAL_SHADOW_SLOTS = 256;
	static constexpr uint32_t MIN_LOCAL_SHADOW_MEMORY = 64;
	static constexpr uint32_t MAX_LOCAL_SHADOW_MEMORY = 2048;
	static constexpr uint32_t MAX_LOCAL_SHADOW_STILL_MEMORY = 1024;
	static constexpr uint32_t MAX_LOCAL_SHADOW_UPDATES = 32;
	/** @brief Frames without use after which a light's still map may be given to another light. */
	static constexpr uint32_t LOCAL_SHADOW_STILL_HOLD_FRAMES = 60;
	/** @brief Mirrors NO_STILL in LocalShadowCopyCS.hlsl. */
	static constexpr uint32_t NO_LOCAL_SHADOW_STILL = ~0u;
	/** @brief Maps per frame that may go to lights nothing seems to move in. */
	static constexpr uint32_t LOCAL_SHADOW_STATIC_UPDATES = 2;
	/** @brief Frames such a light waits between its maps. */
	static constexpr uint32_t LOCAL_SHADOW_STATIC_INTERVAL = 30;
	/** @brief Frames a light counts as animated after its map came out different. */
	static constexpr uint32_t LOCAL_SHADOW_ANIMATED_FRAMES = 60;
	/** @brief Frames over which that middle is found, after which the light counts as standing still. */
	static constexpr uint32_t LOCAL_SHADOW_ANCHOR_FRAMES = 30;
	/** @brief Room given to a map's radius when its light outgrows it, and how far above the light's it may stay. */
	static constexpr float LOCAL_SHADOW_RADIUS_ROOM = 1.05f;
	static constexpr float LOCAL_SHADOW_RADIUS_SLACK = 1.5f;
	/** @brief Smallest side of a map in the atlas. */
	static constexpr uint32_t LOCAL_SHADOW_MIN_TILE = 256;
	/** @brief Screen pixels a shadow texel may cover at the nearest lit point; the filter blurs by more than this. */
	static constexpr float LOCAL_SHADOW_TEXEL_PIXELS = 2.0f;
	/** @brief How far past a size step, in halvings, a light must get before its map changes size. */
	static constexpr float LOCAL_SHADOW_SIZE_HYSTERESIS = 0.25f;
	/** @brief Steps, in halvings, of the size reduction applied when the maps do not all fit. */
	static constexpr float LOCAL_SHADOW_REDUCTION_STEP = 0.25f;
	/** @brief Share of the atlas the maps may call for before they are made smaller. */
	static constexpr float LOCAL_SHADOW_SHARE_MAX = 0.95f;
	/** @brief Share of the atlas larger maps must stay below before they are used again. */
	static constexpr float LOCAL_SHADOW_SHARE_RELEASE = 0.8f;
	/** @brief Shadow lights the engine counted before it stops giving each its own activeLightMask bit. */
	static constexpr uint32_t ENGINE_MASKED_SHADOW_LIGHTS = 31;
	/** @brief Frames to wait before retrying a cache allocation that failed. */
	static constexpr uint32_t LOCAL_SHADOW_ALLOC_RETRY_FRAMES = 600;
	static constexpr uint32_t LOCAL_SHADOW_SWEEP_INTERVAL = 30;
	static constexpr uint32_t LOCAL_SHADOW_EVICT_AGE = 120;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_FRAMES = 120;
	static constexpr uint32_t LOCAL_SHADOW_CAMERA_HOLD_FRAMES = 60;
	/** @brief Frames a caster stays on screen after its light sphere leaves the view frustum. */
	static constexpr uint32_t LOCAL_SHADOW_SCREEN_HOLD_FRAMES = 30;
	static constexpr float LOCAL_SHADOW_FADE_IN_FRAMES = 10.0f;
	static constexpr uint32_t LOCAL_SHADOW_STATIC_STARVE_FRAMES = 60;
	static constexpr float LOCAL_SHADOW_AGE_URGENCY = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_SCORE = 1000.0f;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_SPOT = 0;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	static constexpr uint32_t LOCAL_SHADOW_TYPE_OMNI = 2;
	static constexpr float LOCAL_SHADOW_ACTOR_EXTENT = 96.0f;
	static constexpr float LOCAL_SHADOW_ANIMATION_SPEED = 90.0f;
	static constexpr float LOCAL_SHADOW_MAX_SLACK = 24.0f;
	static constexpr float LOCAL_SHADOW_DEFAULT_POISSON_RADIUS = 4.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_DISTANCE = 128.0f;
	static constexpr float LOCAL_SHADOW_TELEPORT_RADIUS_FRACTION = 0.25f;
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_RESOLUTION_OPTIONS = { 512, 1024, 2048 };
	static constexpr std::array<uint32_t, 3> LOCAL_SHADOW_SAMPLE_OPTIONS = { 1, 4, 8 };
	static constexpr uint32_t LOCAL_SHADOW_MIN_RESOLUTION = 128;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MIN = 0.25f;
	static constexpr float LOCAL_SHADOW_FILTER_SCALE_MAX = 2.0f;
	static constexpr float SHADOW_NORMAL_OFFSET_MAX = 4.0f;
	static constexpr float LOCAL_SHADOW_MAX_POISSON_RADIUS = 16.0f;
	/** @brief Base depth bias per engine texel, scaled by the light's shadowBiasScale to match the engine's own bias. */
	static constexpr float LOCAL_SHADOW_DEPTH_BIAS = 0.00025f;
	static constexpr float LOCAL_SHADOW_DEFAULT_SPOT_FALLOFF = 2.0f;
	/** @brief Score tiers: never-rendered casters outrank moved casters, which outrank actor-lit and static casters. */
	static constexpr float LOCAL_SHADOW_NEWCOMER_SCORE = 1000000.0f;
	static constexpr float LOCAL_SHADOW_MOVED_SCORE = 100000.0f;
	static constexpr float LOCAL_SHADOW_MOVE_THRESHOLD = 12.0f;
	static constexpr float LOCAL_SHADOW_MOVE_RADIUS_FRACTION = 0.02f;
	static constexpr float LOCAL_SHADOW_FLICKER_REACH = 1.5f;
	static constexpr float LOCAL_SHADOW_STATIC_IMPORTANCE_BASE = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_MAX_SPEED = 64.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_REST_SPEED = 0.5f;
	static constexpr float LOCAL_SHADOW_ACTOR_PROXIMITY_DISTANCE = 512.0f;
	static constexpr float LOCAL_SHADOW_ACTOR_EDGE_WEIGHT = 0.25f;
	static constexpr float LOCAL_SHADOW_ACTOR_STALENESS_WEIGHT = 0.15f;
	static constexpr float LOCAL_SHADOW_ACTOR_STICKY_BONUS = 0.5f;
	/** @brief Times as important as a cached light another must be to take its map, so that the two never trade places. */
	static constexpr float LOCAL_SHADOW_DISPLACE_RATIO = 1.5f;
	static constexpr float LOCAL_SHADOW_MIN_INTENSITY = 0.1f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_WEIGHT = 0.3f;
	static constexpr float LOCAL_SHADOW_INTERVAL_EMA_MAX = 60.0f;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_BASE_FRAMES = 15;
	static constexpr uint32_t LOCAL_SHADOW_REJECT_MAX_STREAK = 4;
	static constexpr float LOCAL_SHADOW_MAX_FRAME_TIME = 0.1f;
	static constexpr uint32_t LOCAL_SHADOW_LOG_INTERVAL_FRAMES = 600;
	/** @brief Must match numthreads in LocalShadowCopyCS.hlsl. */
	static constexpr uint32_t LOCAL_SHADOW_COPY_GROUP_SIZE = 8;

	struct alignas(16) LocalShadowData
	{
		float4x4 ShadowProj;
		float4 Params;
		float4 Params2;
		float4 Origin;
		float4 Tile;
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowData);

	struct alignas(16) LocalShadowCopyCB
	{
		uint SourceSlice;
		uint TargetSlice;
		uint Scale;
		uint StillSlice;
		uint TargetOffset[2];
		uint StillOffset[2];
		uint RegionOffset[2];
		uint RegionSize[2];
		uint SignatureIndex;
		uint Paired;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(LocalShadowCopyCB);

	/** @brief Per-light bookkeeping for the local shadow atlas and the caster scheduling. */
	struct LocalShadowCaster
	{
		RE::BSShadowLight* light = nullptr;
		RE::NiLight* niLight = nullptr;
		/** @brief Index of the light's LocalShadowData, or -1 without a cached map. */
		int32_t slot = -1;
		std::optional<ShadowAtlas::Tile> tile;
		/** @brief The light's still casters alone, at the size of tile. Empty while stillStored is 0. */
		std::optional<ShadowAtlas::Tile> stillTile;
		uint64_t stillStored = 0;  ///< Key of what stillTile holds
		uint64_t stillSeen = 0;    ///< Key at the last render
		uint32_t stillUsedFrame = 0;
		uint32_t stillParts = 0;  ///< Halves stored by the render in progress
		uint32_t lastSeenFrame = 0;
		uint32_t lastEvaluatedFrame = 0;
		uint32_t lastEligibleFrame = 0;
		uint32_t lastRenderedFrame = 0;
		uint32_t lastOnScreenFrame = 0;
		/** @brief First render into the current slot, which starts the light's fade-in. */
		uint32_t shadowReadyFrame = 0;
		/** @brief Sum of the map's depths when last read back, and whether it is of the current tile and place. */
		uint32_t signature = 0;
		bool signatureValid = false;
		/** @brief Counts tile and place changes, so a sum read back late is not compared across them. */
		uint32_t signatureEpoch = 0;
		uint32_t lastChangedFrame = 0;
		/** @brief Frame the caster was last given a slot and tile for, during which no other caster may take them. */
		uint32_t acquiredFrame = 0;
		/** @brief Frame the engine rendered this caster but no cache slot was available, which is not an engine rejection. */
		uint32_t slotDeniedFrame = 0;
		uint32_t rejectUntilFrame = 0;
		uint32_t rejectStreak = 0;
		RE::NiPoint3 position{};
		RE::NiPoint3 renderedPosition{};
		RE::NiMatrix3 rotation{};
		RE::NiMatrix3 renderedRotation{};
		float radius = 0.0f;
		/** @brief Radius the map is rendered with, which covers a flickering light's so that the map itself stays the same. */
		float mapRadius = 0.0f;
		float renderedMapRadius = 0.0f;
		float importance = 0.0f;
		float score = -1.0f;
		float actorImportance = 0.0f;
		float actorSpeed = 0.0f;
		float intervalEma = 1.0f;
		/** @brief LIGH flicker/pulse movement amplitude; the shadow renders from the parent node the light jitters around. */
		float flickerAmplitude = 0.0f;
		/** @brief LIGH form flickerAmplitude was read from; 0 until the light is initialised. */
		RE::FormID flickerLighFormId = 0;
		/** @brief Middle of a flickering light's movement, and the frame since which it has stayed in reach of it. */
		RE::NiPoint3 anchor{};
		uint32_t anchorFrame = 0;
		bool pinned = false;
		bool hidden = false;
		bool dynamic = false;
		LocalShadowData data{};
	};

	/** @brief Registers the particle lights queued since the last frame. */
	void SubmitParticleLights();

	struct LightGrid
	{
		uint offset;
		uint lightCount;
	};

	/** @brief Mirrored in ClusterGrid.hlsli. */
	struct alignas(16) ClusterCB
	{
		uint ClusterSize[3];
		uint LightCount;
		float3 EyePosition;
		float LightsNear;
		float LightsFar;
		uint ClusterLightLimit;
		uint pad0[2];
	};
	STATIC_ASSERT_ALIGNAS_16(ClusterCB);

	/** @brief What the cluster shaders counted. Mirrored in ClusterGrid.hlsli. */
	enum ClusterCounter : uint32_t
	{
		kIndices,
		kVisibleLights,
		kLargestCluster,
		kOccupiedClusters,
		kListed,
		kCounterCount
	};

	struct alignas(16) PerFrame
	{
		uint EnableLightsVisualisation;
		uint LightsVisualisationMode;
		float ShadowNormalOffset;
		uint ClusteredLightCount;  ///< Slots in use once this frame's grid is built, UINT32_MAX (never skips) before
		uint ClusterSize[4];
		uint EnableLocalShadows;
		uint LocalShadowSamples;
		float LocalShadowFilterRadius;
		float pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(PerFrame);

	/** @brief Populates and returns the per-frame constant buffer data for light visualization settings. */
	PerFrame GetCommonBufferData();

	struct alignas(16) StrictLightDataCB
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
		LightData StrictLights[15];
	};
	STATIC_ASSERT_ALIGNAS_16(StrictLightDataCB);

	StrictLightDataCB strictLightDataTemp;

	ConstantBuffer* strictLightDataCB = nullptr;
	/** @brief Contents that only name a room and shadow mask channels, by room and mask. They never change once made. */
	std::array<std::unique_ptr<ConstantBuffer>, ((MAX_ROOMS + 1) << SHADOW_MASK_CHANNEL_COUNT)> sharedStrictLightData;
	ID3D11Buffer* boundStrictLightData = nullptr;
	/** @brief Everything before the lights, as last uploaded to strictLightDataCB. */
	std::array<std::byte, offsetof(StrictLightDataCB, StrictLights)> strictLightDataHeader{};

	bool previousEnableLightsVisualisation = settings.EnableLightsVisualisation;
	bool currentEnableLightsVisualisation = settings.EnableLightsVisualisation;

	ID3D11ComputeShader* lightUpdateCS = nullptr;
	ID3D11ComputeShader* clusterCullingCS = nullptr;

	ConstantBuffer* clusterCB = nullptr;

	LightRegistry<LightData> lightRegistry{ MAX_LIGHTS };
	uint32_t lightCapacity = 0;
	uint32_t clusterCapacity = 0;
	uint32_t averageClusterLights = INITIAL_CLUSTER_LIGHTS;

	eastl::unique_ptr<Buffer> registeredLights = nullptr;  ///< The registry's records, at absolute positions
	eastl::unique_ptr<Buffer> lights = nullptr;            ///< The same slots relative to the camera, as shaders read them
	eastl::unique_ptr<Buffer> lightBounds = nullptr;
	eastl::unique_ptr<Buffer> clusterCounters = nullptr;
	eastl::unique_ptr<Buffer> lightIndexList = nullptr;
	eastl::unique_ptr<Buffer> lightGrid = nullptr;
	std::unique_ptr<ReadbackRing<uint32_t>> clusterReadback;  ///< Tagged with the list's capacity
	std::array<uint32_t, kCounterCount> clusterStatistics{};
	uint64_t clusterOverflows = 0;  ///< Frames whose light list was too short

	/** @brief Creates the buffers that hold one entry per light. */
	void CreateLightBuffers(uint32_t a_capacity);
	/** @brief Creates the light list for the current average per cluster. */
	void CreateLightIndexList();
	/** @brief Reads the cluster counters that have arrived and lengthens the light list when it runs short. */
	void ReadClusterCounters();
	/** @brief Compiles the cluster shaders. */
	void CompileClusterShaders();

	std::uint32_t lightCount = 0;
	std::uint32_t lightsUpdatedFrame = UINT32_MAX;  ///< State::frameCount of the last UpdateLights
	/// Larger lights fill a room rather than burn in one spot. Pillars and walls would cast their contact shadows, which
	/// come and go as the caster crosses the edge of the screen. A forge has 512.
	static constexpr float CONTACT_MAX_LIGHT_RADIUS = 768.0f;
	struct ContactLight
	{
		float3 position;  ///< Relative to eyePositionCached; the rest position of a flickering light
		float radius;     ///< At rest, without flicker
		float intensity;  ///< At rest, without flicker
	};
	struct AverageFade
	{
		float fade;
		bool seen;  ///< This frame
	};
	eastl::hash_map<const RE::NiLight*, AverageFade> contactLightFades;
	std::vector<ContactLight> contactLights;  ///< This frame's lights flagged LightFlags::ContactShadow.
	std::uint32_t particleLightCount = 0;
	float lightsNear = 1;
	float lightsFar = 16384;

	RE::NiPoint3 eyePositionCached{};

	Util::FrameChecker frameChecker;

	/** @brief Creates GPU buffers, compute shaders, and constant buffers for clustered lighting. */
	virtual void SetupResources() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/** @brief Draws the ImGui settings UI for light limit fix configuration and debug visualization. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	/** @brief Draws the debug overlay warning when light visualization is enabled. */
	virtual void DrawOverlay() override;
	/** @brief Returns whether the debug overlay should be displayed. */
	virtual bool IsOverlayVisible() const override { return settings.EnableLightsVisualisation; }

	/** @brief Installs shader setup geometry hooks and the inverse-square light creation and luminance hooks. */
	virtual void PostPostLoad() override;
	/** @brief Unlocks the vanilla magic light limit on data load. */
	virtual void DataLoaded() override;
	/** @brief Recompiles the light update and cluster culling compute shaders. */
	virtual void ClearShaderCache() override;

	/**
	 * @brief Calculates the distance from the camera to a light for culling purposes.
	 * @param a_lightPosition World-space position of the light.
	 * @param a_radius The light's effective radius.
	 * @return The effective distance for sorting/culling.
	 */
	float CalculateLightDistance(float3 a_lightPosition, float a_radius);
	/**
	 * @brief Sets the position of a light relative to an origin.
	 * @param a_light The light data struct to update.
	 * @param a_position The light's world-space position.
	 * @param a_origin The world-space position to measure from.
	 */
	static void SetLightPosition(LightData& a_light, const RE::NiPoint3& a_position, const RE::NiPoint3& a_origin = {});
	/** @brief Submits every active scene light to the registry and uploads the ones that changed. */
	void UpdateLights();
	/** @brief Rebuilds the light cluster structure and performs GPU light culling. */
	void UpdateStructure();
	/** @brief Runs the light update and binds clustered light SRVs for the frame. */
	virtual void Prepass() override;
	/** @brief Copies the shadow maps the engine just rendered into the local shadow atlas. */
	virtual void EarlyPrepass() override;
	/** @brief Renders and caches the shadow maps taken from the engine this frame, right after it rendered its own. */
	void RenderManagedShadowMaps();

	eastl::vector<LocalShadowCaster> localShadowCasters;
	ankerl::unordered_dense::map<RE::BSShadowLight*, uint32_t> localShadowCasterLookup;
	eastl::vector<RE::BSShadowLight*> localShadowAllowed;
	eastl::vector<RE::BSShadowLight*> localShadowSlotOwner;
	struct LocalShadowActor
	{
		RE::NiPoint3 position;
		float speed = 0.0f;
	};

	eastl::vector<LocalShadowActor> localShadowActors;
	ankerl::unordered_dense::map<RE::FormID, RE::NiPoint3> localShadowActorHistory;
	ankerl::unordered_dense::map<RE::FormID, RE::NiPoint3> localShadowActorHistoryNext;
	/** @brief Who decides which point and spot lights cast shadows while a frame's shadow lights are chosen. */
	enum class LocalShadowSelection
	{
		kEngine,    ///< The engine, or nobody: no selection is running
		kRotation,  ///< The engine renders the few lights it is allowed this frame
		kExcluded,  ///< The engine gets none
		kManaged    ///< This feature prepares the lights itself
	};
	LocalShadowSelection localShadowSelection = LocalShadowSelection::kEngine;
	bool localShadowHooksInstalled = false;
	/** @brief False when another plugin relies on the engine choosing and rendering the local shadow maps. */
	bool localShadowsManageable = false;
	/** @brief Lights prepared this frame, whose maps RenderManagedShadowMaps renders. */
	eastl::vector<RE::NiPointer<RE::BSShadowLight>> localShadowQueue;
	bool localShadowPinInstalled = false;  ///< The EnableLight call hook is in place, so flickering casters are pinned for both EnableLight and UpdateCamera.
	/** @brief True inside the first-person pass, which rebases posAdjust, so shaders take the world eye from WorldEyePosition. */
	bool localShadowFirstPersonPass = false;
	uint32_t localShadowFrame = 0;
	uint32_t localShadowBudget = SHADOW_MASK_CHANNEL_COUNT - 1;
	bool localShadowManagedFrame = false;
	RE::NiPoint3 localShadowCameraPosition{};

	ShadowAtlas localShadowAtlas;
	eastl::unique_ptr<Texture2D> localShadowCache = nullptr;
	/** @brief Maps of still casters, which a new map of the same light starts from. */
	ShadowAtlas localShadowStillAtlas;
	eastl::unique_ptr<Texture2D> localShadowStill = nullptr;
	uint32_t localShadowRequestedStillPages = 0;
	eastl::unique_ptr<Buffer> localShadowBuffer = nullptr;
	eastl::vector<LocalShadowData> localShadowUploaded;  ///< What localShadowBuffer holds
	eastl::unique_ptr<Buffer> localShadowSignatures = nullptr;
	struct LocalShadowSignature
	{
		RE::BSShadowLight* light;  ///< Only compared
		uint32_t epoch;
	};
	std::unique_ptr<ReadbackRing<std::vector<LocalShadowSignature>>> localShadowSignatureReadback;
	std::vector<LocalShadowSignature> localShadowCopied;  ///< Maps copied this frame, in the order of localShadowSignatures
	float localShadowReduction = 0.0f;                    ///< Halvings taken off every map's side so that all of them fit
	bool localShadowMemoryEditing = false;                ///< The memory slider is held, so the atlas keeps its size
	ConstantBuffer* localShadowCopyCB = nullptr;
	ID3D11ComputeShader* localShadowCopyCS = nullptr;
	bool localShadowCopyCSCompiled = false;
	uint32_t localShadowCacheSlots = 0;
	uint32_t localShadowRequestedSlots = 0;
	uint32_t localShadowRequestedPages = 0;
	uint32_t localShadowCacheResolution = 0;
	uint32_t localShadowEngineResolution = 0;
	DXGI_FORMAT localShadowCacheFormat = DXGI_FORMAT_UNKNOWN;
	uint32_t localShadowEngineSlices = 0;
	uint32_t localShadowAllocFailedFrame = 0;
	RE::Setting* poissonRadiusScaleSetting = nullptr;
	bool poissonRadiusScaleLookedUp = false;

	uint32_t localShadowStatTracked = 0;
	uint32_t localShadowStatCached = 0;
	uint32_t localShadowStatRendered = 0;
	uint32_t localShadowStatAnimated = 0;
	uint32_t localShadowStatWaiting = 0;
	uint32_t localShadowStatUploaded = 0;
	uint32_t localShadowStatMerged = 0;   ///< Maps this frame that started from a still one
	uint64_t localShadowStatStored = 0;   ///< Still maps rendered, summed over frames
	uint64_t localShadowStatUses = 0;     ///< Cached maps on screen, summed over frames
	uint64_t localShadowStatRenders = 0;  ///< Maps rendered, summed over frames
	uint64_t localShadowStatChanges = 0;  ///< Rendered maps that differed from the cached one

	/** @brief True when local shadows are enabled and their hooks were installed at startup. */
	bool IsLocalShadowsEnabled() const { return settings.EnableGPULighting && settings.EnableLocalShadows && localShadowHooksInstalled; }
	/** @brief True when local shadows are enabled and the cache texture exists. */
	bool IsLocalShadowCacheActive() const { return IsLocalShadowsEnabled() && localShadowCache; }
	/** @brief Draws the experimental local shadow settings. */
	void DrawLocalShadowSettings();
	/** @brief Draws the settings for the game's own shadow-casting lights. */
	void DrawShadowQualitySettings();
	void DrawLightAttachSettings();
	/** @brief Compiles LocalShadowCopyCS and its constant buffer on first use; false when compilation failed. */
	bool EnsureLocalShadowCopyShader();
	/** @brief True when the engine found the caster in range within the camera hold window. */
	static bool IsLocalShadowCasterInView(const LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief True when the caster's light sphere touched the view frustum within the screen hold window. */
	static bool IsLocalShadowCasterOnScreen(const LocalShadowCaster& a_caster, uint32_t a_frame) { return a_frame - a_caster.lastOnScreenFrame <= LOCAL_SHADOW_SCREEN_HOLD_FRAMES; }
	/** @brief True when this feature, not the engine, has the point and spot shadow maps rendered. */
	bool IsLocalShadowsManaged() const;
	/** @brief Video memory of one atlas page; its format is always R16_UNORM or R32_FLOAT. */
	static uint64_t GetLocalShadowPageBytes(uint32_t a_resolution, DXGI_FORMAT a_format) { return static_cast<uint64_t>(a_resolution) * a_resolution * (a_format == DXGI_FORMAT_R16_UNORM ? 2 : 4); }
	/** @brief Ramps from near 0 to 1 over LOCAL_SHADOW_FADE_IN_FRAMES after the caster's slot was first filled. */
	static float GetLocalShadowFadeIn(const LocalShadowCaster& a_caster, uint32_t a_frame) { return std::min(static_cast<float>(a_frame - a_caster.shadowReadyFrame + 1) / LOCAL_SHADOW_FADE_IN_FRAMES, 1.0f); }

	/**
	 * @brief Ranks the shadow casters whose maps are due, so the atlas covers every caster over time.
	 * Runs before the engine selects its point/spot shadow-casting lights.
	 */
	void ScheduleLocalShadowCasters();
	/** @brief Has the engine cull the casters of the highest ranked lights, as many as the update budget allows. */
	void PrepareManagedShadowCasters();
	/** @brief Prepares one light the way the engine does for a light it selects. @return False when the light is out of range or its rooms are out of sight. */
	bool PrepareManagedShadowCaster(RE::ShadowSceneNode* a_node, LocalShadowCaster& a_caster, const RE::NiCamera* a_camera);
	/** @brief Point/spot shadow maps the engine can render this frame: every mask channel, minus one when the sun takes a shadow map. */
	static uint32_t GetEngineLocalShadowBudget();
	/**
	 * @brief Records the engine's own range test for a caster and hides casters not scheduled this frame.
	 * @param a_light The shadow light being evaluated by the engine.
	 * @param a_result The engine's UpdateCamera result.
	 * @return The result the engine should see.
	 */
	bool FilterLocalShadowCaster(RE::BSShadowLight* a_light, const RE::NiCamera* a_camera, bool a_result);
	/** @brief Moves a flickering caster's light to its rest position for UpdateCamera and EnableLight; returns the light to restore from a_saved, or nullptr. */
	RE::NiLight* PinLocalShadowOrigin(RE::BSShadowLight* a_light, RE::NiPoint3& a_saved);
	/** @brief Gives a caster's light the radius of its map, for the engine to render by, until the result goes out of scope. */
	static auto UseMapRadius(const LocalShadowCaster& a_caster)
	{
		auto& radius = a_caster.light->light->GetLightRuntimeData().radius.x;
		return SKSE::stl::scope_exit([&radius, saved = std::exchange(radius, a_caster.mapRadius)]() noexcept { radius = saved; });
	}
	/** @brief Movement amplitude of a light whose LIGH flickers or pulses, 0 otherwise. Slow flicker never moves the light, and the sign of the LIGH value is ignored. */
	static float GetFlickerAmplitude(RE::NiLight* a_niLight);
	/** @brief Factor from a light's current brightness to its average over the last seconds, which evens out flicker. Call once per frame and light. */
	float GetFlickerRestScale(const RE::NiLight* a_niLight, float a_fade);
	/** @brief World position of the parent node a flickering light jitters around, or nullopt when the light does not move or is not near it. */
	static std::optional<RE::NiPoint3> GetFlickerRestPosition(const RE::NiLight* a_niLight, float a_amplitude);
	/** @brief How far a flickering light may move from its parent node. */
	static float GetFlickerReach(const RE::NiLight* a_niLight, float a_amplitude);
	/** @brief Copies the maps of the lights the engine chose itself into the atlas. */
	void CopyEngineShadowMaps();
	/**
	 * @brief Puts an engine shadow map into the light's tile.
	 * @param a_merge The map holds the moving casters only, and the light's still map the rest.
	 * @return False when no slot or tile could be had.
	 */
	bool StoreLocalShadowMap(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps, bool a_merge = false);
	/** @brief Has GPU Shadows leave out still casters the light has a map of, or store them once they have settled. @return True when they are left out. */
	bool PrepareLocalShadowLayers(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps);
	/** @brief Finds room for a map of the light's still casters, if need be that of a light not drawn for a while. */
	bool AcquireLocalShadowStill(LocalShadowCaster& a_caster);
	void FreeLocalShadowStill(LocalShadowCaster& a_caster);
	/** @brief Copies the half of the engine map that is bound for drawing into the light's still map. */
	void StoreLocalShadowStill(RE::BSShadowLight* a_light, LocalShadowCaster& a_caster, ID3D11ShaderResourceView* a_engineShadowMaps);
	/**
	 * @brief Runs LocalShadowCopyCS on a slice of the engine's maps.
	 * @param a_still Tile of the still map to join it with, or null.
	 * @param a_region Offset and size of the part to copy, in texels of the tile.
	 */
	void CopyLocalShadowMap(ID3D11ShaderResourceView* a_engineShadowMaps, uint32_t a_slice, const ShadowAtlas::Tile& a_tile, const Texture2D& a_target, const ShadowAtlas::Tile* a_still, const std::array<uint32_t, 4>& a_region);
	/** @brief Uploads the descriptors that changed. */
	void UploadLocalShadowData();
	/** @brief Reads the depth sums that have arrived and notes the lights whose maps changed. */
	void ReadLocalShadowSignatures();
	/** @brief Binds the local shadow cache and projection buffer for pixel shaders. */
	void BindLocalShadowResources();
	/** @brief Creates or recreates the cache texture and projection buffer to match the settings and the engine shadow map. */
	void EnsureLocalShadowResources(ID3D11Texture2D* a_engineShadowMaps);
	/** @brief Releases the cache resources and forgets every slice assignment. */
	void ReleaseLocalShadowResources();
	/** @brief Finds a free slot or reclaims the least recently rendered reclaimable one; an actor-lit caster may take the least important static caster's slot. */
	bool AcquireLocalShadowSlot(LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief Gives the caster a tile of the size it needs, or the nearest smaller one to be had. */
	bool AcquireLocalShadowTile(LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief Gives the caster a slot and a tile to copy its map into. */
	bool AcquireLocalShadowMap(LocalShadowCaster& a_caster, uint32_t a_frame);
	/** @brief Finds the smallest size reduction at which the maps of all tracked casters fit in the atlas. */
	void UpdateLocalShadowReduction();
	/** @brief Halvings of the page side at which the caster's shadow still looks as sharp on screen. */
	float GetLocalShadowHalvings(const LocalShadowCaster& a_caster) const;
	/** @brief The tile size for the caster's map, after the current reduction. */
	uint32_t GetLocalShadowLevel(const LocalShadowCaster& a_caster) const;
	/** @brief Takes the cached map from a caster. */
	void DropLocalShadow(LocalShadowCaster& a_caster);
	/** @brief The least recently rendered caster, other than a_for, whose map may be taken, or nullptr. */
	LocalShadowCaster* FindReclaimableLocalShadow(const LocalShadowCaster& a_for, uint32_t a_frame);
	/** @brief The least important cached caster when a_for is clearly more important, or nullptr. */
	LocalShadowCaster* FindDisplaceableLocalShadow(const LocalShadowCaster& a_for, uint32_t a_frame);
	/** @brief True when taking the map from this owner cannot remove a shadow that is on screen. */
	static bool IsLocalShadowReclaimable(const LocalShadowCaster* a_owner, uint32_t a_frame);
	/** @brief Looks up the tracked caster entry for a light, or nullptr. */
	LocalShadowCaster* FindLocalShadowCaster(RE::BSShadowLight* a_light);
	/** @brief Flags a light as an engine shadow-mask light only when it owns one of the four mask channels. */
	static void TryAssignShadowMask(LightData& a_light, RE::BSShadowLight* a_shadowLight);
	/** @brief Returns the shadow mask channel of a light, or NO_SHADOW_MASK_INDEX when it has none. */
	static uint32_t GetShadowMaskIndex(RE::BSShadowLight* a_shadowLight);
	/** @brief True when the engine rendered this light's shadow map this frame; maskIndex alone goes stale once a light is removed. */
	static bool IsShadowMapRendered(RE::ShadowSceneNode* a_shadowSceneNode, RE::BSShadowLight* a_shadowLight);
	/**
	 * @brief Engine light LOD fade (fLightLODStartFade to its end distance) for a light.
	 * @param a_distanceSquared Squared camera distance minus the light's squared radius, as the engine measures it.
	 */
	static float GetLightLODDimmer(float a_distanceSquared);

	/** @brief Adjusts the saturation of an RGB color value. */
	static inline float3 Saturation(float3 color, float saturation);
	/**
	 * @brief Checks whether a BSLight is valid (non-null and not hidden).
	 * @param a_light The light to validate.
	 * @return True if the light is valid for processing.
	 */
	static inline bool IsValidLight(RE::BSLight* a_light);
	/**
	 * @brief Checks whether a BSLight is a global (non-portal-strict) light.
	 * @param a_light The light to check.
	 * @return True if the light is global and not restricted to a portal.
	 */
	static inline bool IsGlobalLight(RE::BSLight* a_light);

	struct Settings
	{
		// Off, the game does its own light work and shadow masks, whatever the settings of the parts say.
		bool EnableGPULighting = true;
		bool EnableParticleLights = true;
		bool EnableParticleLightsCulling = true;
		bool EnableLightsVisualisation = false;
		uint LightsVisualisationMode = 0;
		bool EnableLocalShadows = false;
		uint LocalShadowSlots = 64;
		uint LocalShadowMemory = 256;       ///< Megabytes
		uint LocalShadowStillMemory = 128;  ///< Megabytes, 0 to draw every caster every time
		uint LocalShadowUpdates = 6;
		uint LocalShadowResolution = 0;
		uint LocalShadowSamples = 8;
		float LocalShadowFilterScale = 1.0f;
		float ShadowNormalOffset = 1.0f;

		// Light attach gate: skips the engine's per-frame attach walk for unchanged dynamic lights.
		bool SkipRedundantLightAttach = true;
		// Keeps lights out of the per-geometry lists that only the engine's own lighting shaders read.
		bool SkipSurfaceLightLists = true;
	};

	uint clusterSize[3] = { 16 };

	Settings settings;

	/** @brief Pre-geometry setup: initializes strict light data and determines the room index for the pass. */
	void BSLightingShader_SetupGeometry_Before(RE::BSRenderPass* a_pass);

	/** @brief Collects portal-strict point lights from the render pass into the strict light constant buffer. */
	void BSLightingShader_SetupGeometry_GeometrySetupConstantPointLights(RE::BSRenderPass* a_pass);

	/** @brief Post-geometry setup: uploads the strict light constant buffer to the GPU if changed. */
	void BSLightingShader_SetupGeometry_After(RE::BSRenderPass* a_pass);

	struct Room
	{
		uint32_t index;
		uint32_t frame;  ///< Last frame a light named it
	};

	/** @brief Rooms keep their index while lights name them, so a light's roomFlags stay the same from frame to frame. */
	ankerl::unordered_dense::map<RE::NiNode*, Room> rooms;
	std::array<RE::NiNode*, MAX_ROOMS> roomOwners{};
	uint32_t roomFrame = 0;
	uint32_t roomsInUse = 0;

	/** @brief Index of a room lights name this frame, or nothing when MAX_ROOMS are named already. */
	std::optional<uint32_t> UseRoom(RE::NiNode* a_node);

	/** @brief Registered, visible and shadow light counts, cluster use and memory, for the debug section and remote tools. */
	json GetStatistics() const;
	uint64_t GetLightBufferBytes() const;
	uint64_t GetLocalShadowAtlasBytes() const;
	/** @brief Share of the cached maps on screen that did not have to be rendered, from 0 to 1. */
	double GetLocalShadowReuse() const;

	/** @brief Contains vtable hooks for BSLightingShader, BSEffectShader, and BSWaterShader geometry setup. */
	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSEffectShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSWaterShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct ValidLight
		{
			static bool thunk(RE::BSShaderProperty* a_property, RE::BSLight* a_light)
			{
				return func(a_property, a_light) && (a_light->portalStrict || !a_light->portalGraph || a_light->IsShadowLight()) && (N != 3 || !LightAttach::IsUnused(a_property, a_light));
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using ValidLight1 = ValidLight<1>;
		using ValidLight2 = ValidLight<2>;
		using ValidLight3 = ValidLight<3>;

		struct BSGeometry_Destroy
		{
			static void thunk(RE::BSGeometry* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct CalculateActiveShadowCasterLights
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowParabolicLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSShadowFrustumLight_UpdateCamera
		{
			static bool thunk(RE::BSShadowLight* This, const RE::NiCamera* a_camera);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The EnableLight call in CalculateActiveShadowCasterLights; enables a flickering caster at its pinned origin, as UpdateCamera renders it. */
		struct ShadowSceneNode_EnableLight
		{
			static void thunk(RE::ShadowSceneNode* This, RE::BSShadowLight* a_light);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install();
		/** @brief Installs the shadow caster rotation hooks; only called when local shadows are enabled at startup. */
		static void InstallLocalShadows();
	};

	virtual bool IsCore() const override { return true; }

	/**
	 * @brief Calculates the effective radius of an inverse-square light based on its intensity and cutoff.
	 * @param intensity The light's intensity value.
	 * @param shadowCaster Whether the light casts shadows (uses a tighter cutoff).
	 * @param cutoffOverride Per-light cutoff override from the light form data.
	 * @param size The physical size of the light source.
	 * @return The computed light radius in game units.
	 */
	static float CalculateRadius(float intensity, bool shadowCaster, float cutoffOverride, float size);

	/**
	 * @brief Builds the LightData for a light from its runtime data, applying inverse-square parameters when flagged.
	 * @param bsLight The game's BSLight instance.
	 * @param niLight The underlying NiLight with runtime extension data.
	 * @return The populated LightData.
	 */
	LightData ProcessLight(RE::BSLight* bsLight, RE::NiLight* niLight) const;

	/**
	 * @brief Computes the inverse-square attenuation at a given distance with smooth fade-out.
	 * @param distance Distance from the light source.
	 * @param radius The effective light radius.
	 * @param size The physical size of the light source.
	 * @return The attenuation factor in [0, 1].
	 */
	static float GetAttenuation(float distance, float radius, float size);

	/** @brief Hook that intercepts point light creation to inject inverse-square light extension data. */
	struct CreatePointLight
	{
		static RE::NiPointLight* thunk(RE::TESObjectLIGH* ligh, RE::TESObjectREFR* refr, RE::NiAVObject* root, bool forceDynamic, bool useLightRadius, bool affectRequesterOnly);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Hook that overrides BSLight luminance calculation to use inverse-square attenuation. */
	struct BSLight_GetLuminance
	{
		static float thunk(RE::BSLight* bsLight, RE::NiPoint3* targetPosition, RE::NiLight* refLight);
		static inline REL::Relocation<decltype(thunk)> func;
	};

private:
	static constexpr float DefaultCutoff = 0.05f;
	static constexpr float DefaultShadowCasterCutoff = 0.022f;

	static constexpr float Scale = 0.8f;
	static constexpr float MetresToUnits = 70.f;
	static constexpr float MetresToUnitsSq = MetresToUnits * MetresToUnits;
	static constexpr float ScaledUnitsSq = Scale * MetresToUnitsSq;
	static constexpr float FadeZoneBase = 4.5f * Scale * MetresToUnits;

	static void SetExtLightData(RE::NiLight* niLight, const RE::TESObjectLIGH* ligh);

	static inline float SmoothStep(float edge0, float edge1, float x);

	// Keep vector register saves off the common non-particle path.
	[[msvc::noinline]] bool ShouldCullParticleLight(const RE::BSRenderPass* a_pass);
	VertexColorCacheEntry GetParticleLightConfig(const RE::BSRenderPass* a_pass);
	bool QueueParticleLight(const RE::BSRenderPass* a_pass, VertexColorCacheEntry& a_reference);
};
