#pragma once

#include "CasterRenderer.h"

#include <mutex>

namespace ShadowScene
{
	/**
	 * @brief The game's shadow casters as the GPU sees them, kept in step with streaming and movement.
	 *
	 * Each light's cull asks it about every object. A still object whose whole subtree is resident is taken at its root,
	 * so the engine never walks it. Anything that animates, moves or holds geometry the GPU path does not draw is walked by
	 * the engine, and only its resident geometry is taken. Both answers leave no trace in the engine's lists, so it
	 * builds no render passes for them.
	 *
	 * Take, TakeRoot and TakeGeometry run on the engine's cull threads, between BeginView and EndView, and change nothing but
	 * the records of the object they were given. OnDestroyed may come from any thread, and waits while the registry
	 * reads objects outside the cull. The rest is the render thread's.
	 */
	class SceneRegistry
	{
	public:
		/** @brief Draws with equal keys share one indirect draw. */
		struct BatchKey
		{
			const RE::NiSourceTexture* texture = nullptr;  // alpha tested batches only
			int32_t clampMode = 0;
			bool twoSided = false;
			bool twoSidedIndoors = false;  // while Interior Sun draws shadow maps double-sided
			bool volumetricOnly = false;

			bool operator==(const BatchKey&) const = default;
		};

		struct Stats
		{
			uint32_t lights = 0;
			uint32_t casters = 0;  // geometry in this frame's shadows
			uint32_t batches = 0;  // draws they share, counted once per light
			uint32_t updates = 0;  // instances uploaded
		};

		/** @brief What one light's cull found. */
		struct View
		{
			const void* light = nullptr;
			ViewCasters casters;
			ViewCasters moving;          // the casters among them that moved lately, or that bones or wind deform
			uint64_t stillKey = 0;       // of the others: equal keys mean equal shadows
			std::vector<uint8_t> shown;  // by caster, written by the cull threads
		};

		/** @brief Takes in what was loaded, moved or destroyed since the last frame. Closes every view. */
		void BeginFrame();
		/** @brief Opens the registry to a light's cull, or opens it again to add to what an earlier part of the cull found. */
		void BeginView(const void* a_light);
		/**
		 * @brief Gathers what the cull found, and has the main view light it.
		 * @param a_lightMask The light's bits in BSShaderPropertyLightData::activeLightMask.
		 */
		void EndView(uint32_t a_lightMask);
		/** @brief This frame's view of a light, or null. */
		const View* FindView(const void* a_light) const;
		/** @brief Takes a geometry back out of what a view found, for one of its maps. */
		void Exclude(const RE::BSGeometry* a_geometry, ViewCasters& a_casters) const;

		/** @brief TakeRoot or TakeGeometry, by what the object is. */
		bool Take(const RE::NiAVObject& a_object);
		/** @brief True when every caster below this object was taken; the engine must then skip it. */
		bool TakeRoot(const RE::BSFadeNode* a_root);
		/** @brief True when this geometry was taken, or casts nothing; the engine must then not add it to its list. */
		bool TakeGeometry(const RE::BSGeometry& a_geometry);
		/** @brief Must be called before a fade node or triangle shape is destroyed. */
		void OnDestroyed(const void* a_object);

		/** @brief Sends the frame to the renderer, with the bones and sway of the casters in it. */
		void Upload(CasterRenderer& a_renderer);
		const BatchKey& Batch(uint32_t a_batch) const { return batches[a_batch].key; }
		const GeometryPool& Pool() const { return pool; }

		/** @brief Forgets the whole scene and frees the pooled geometry. */
		void Clear();

		const Stats& LastStats() const { return stats; }
		size_t ResidentRoots() const { return residentRoots; }
		size_t InstanceCount() const { return usedInstances; }

	private:
		static constexpr uint32_t kNone = ~0u;
		/** @brief Frames without movement after which a caster counts as still. */
		static constexpr uint32_t kStillFrames = 60;

		enum class Fate : uint8_t
		{
			kNothing,  // casts no shadow
			kPooled,
			kEngine
		};

		/** @brief Everything about a geometry that decides how it is drawn. A change of any of it makes it a new caster. */
		struct Identity
		{
			const RE::BSShaderProperty* property = nullptr;
			const RE::BSShaderMaterial* material = nullptr;
			const void* mesh = nullptr;
			const RE::NiSkinInstance* skin = nullptr;
			uint64_t flags = 0;
			float alpha = 0;
			uint32_t alphaState = 0;

			bool operator==(const Identity&) const = default;
		};

		struct Caster
		{
			const RE::BSGeometry* geometry = nullptr;
			Identity identity;
			RE::NiPointer<RE::BSShaderProperty> property;  // keeps its light data valid
			Fate fate = Fate::kEngine;
			bool skinned = false;
			bool sway = false;
			bool changed = false;
			bool visible = false;  // to any light this frame
			uint16_t firstInstance = 0;
			uint16_t instanceCount = 0;
			uint32_t deformation = kNone;  // bone rows or sway record
			uint32_t boneRows = 0;
			uint64_t hiddenPartitions = 0;
			uint64_t version = 0;  // unique to what it is and where
			uint32_t movedFrame = 0;
			const void* root = nullptr;  // the resident root that lists this caster
			RE::NiTransform world;
			RE::NiBound bound;
		};

		struct Root
		{
			bool resident = false;
			uint32_t retryFrame = 0;  // when an object the engine walks is looked at again
			uint64_t structure = 0;
			uint64_t placement = 0;
			RE::NiTransform world;
			std::vector<uint32_t> casters;  // and the geometry that only receives light
		};

		/** @brief What a walk over an object's subtree found. */
		struct Walk
		{
			uint64_t structure = 0;
			uint64_t placement = 0;
			bool still = true;
			std::vector<const RE::BSGeometry*> geometry;
		};

		struct BatchEntry
		{
			BatchKey key;
			RE::NiPointer<RE::NiSourceTexture> texture;
			uint32_t users = 0;
		};

		/** @brief The processor's share of an instance: what it adds to the working buffers when visible. */
		struct InstanceCost
		{
			uint32_t batch = 0;
			uint32_t indices = 0;
			uint32_t clusters = 0;
			uint32_t mesh = kNone;
		};

		static Identity Identify(const RE::BSGeometry& a_geometry);
		static void WalkSubtree(const RE::NiNode& a_node, const RE::BSFadeNode& a_root, Walk& a_walk);

		/** @brief Finds or builds the caster of a geometry. */
		uint32_t Register(const RE::BSGeometry& a_geometry);
		void Build(Caster& a_caster);
		/** @brief Pools the meshes and gives each an instance. @return False when there is no room or no processor copy. */
		bool BuildInstances(Caster& a_caster, std::span<const MeshSource> a_meshes, const BatchKey& a_batch, const Instance& a_common);
		void Release(Caster& a_caster);
		void Place(Caster& a_caster, const RE::BSGeometry& a_geometry);
		void Sway(const Caster& a_caster, const RE::BSFadeNode* a_tree);
		void HidePartitions(Caster& a_caster);
		void Forget(const void* a_object);
		void RegisterRoot(const RE::BSFadeNode& a_root);
		void DropRoot(const void* a_root);
		/** @brief Looks at a few resident objects again, so a change the cull cannot see is picked up soon after. */
		void Validate();
		uint32_t JoinBatch(const BatchKey& a_key);
		void LeaveBatch(uint32_t a_batch);
		/** @brief Mirrors what BSShaderAccumulator does for geometry in a shadow light's cull. The main view resets it. */
		static void Light(const Caster& a_caster, uint32_t a_lightMask);
		void Show(View& a_view, uint32_t a_caster);
		void Empty(ViewCasters& a_casters) const;
		void Add(const Caster& a_caster, ViewCasters& a_casters) const;
		void ListBatches(ViewCasters& a_casters) const;
		void QueueUpload(Caster& a_caster);
		template <class T>
		void Propose(std::vector<const T*>& a_list, const T* a_object);

		ankerl::unordered_dense::map<const void*, uint32_t> casterOf;
		ankerl::unordered_dense::map<const void*, Root> roots;
		std::vector<Caster> casters;
		std::vector<uint32_t> freeCasters;
		std::vector<uint32_t> visibleCasters;
		std::vector<View> views;  // the first viewCount are this frame's, the rest keep their memory
		size_t viewCount = 0;
		size_t openView = 0;

		Util::BufferRangeAllocator instanceRanges;
		std::vector<Instance> instances;
		std::vector<InstanceCost> costs;
		std::vector<uint32_t> changedInstances;
		size_t usedInstances = 0;

		std::vector<BatchEntry> batches;
		std::vector<uint32_t> freeBatches;

		Util::BufferRangeAllocator boneRanges;
		bool bonesVisible = false;
		std::vector<std::array<float, 4>> sway;
		std::vector<uint32_t> freeSway;

		GeometryPool pool;
		bool outOfRoom = false;

		std::mutex candidateLock;
		std::vector<const RE::BSFadeNode*> rootCandidates;
		std::vector<const RE::BSGeometry*> geometryCandidates;
		std::mutex destroyedLock;
		std::vector<const void*> destroyed;

		uint32_t frame = 0;
		uint64_t versions = 0;
		uint32_t validated = 0;
		size_t residentRoots = 0;
		Stats stats;
	};
}
