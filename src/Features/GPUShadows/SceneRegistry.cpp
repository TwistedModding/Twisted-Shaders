#include "SceneRegistry.h"

#include "Features/InteriorSun.h"
#include "Features/SoftBody.h"
#include "Globals.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>

namespace ShadowScene
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using VertexFlag = RE::BSGraphics::Vertex;

		// Streaming in a cell is spread over frames; what is not registered yet stays on the engine's path
		constexpr auto kRegistrationBudget = std::chrono::microseconds(500);
		constexpr size_t kMaxCandidates = 4096;
		constexpr uint32_t kValidatedPerFrame = 64;
		constexpr uint32_t kRetryFrames = 600;
		constexpr uint32_t kRowsPerBone = 3;
		constexpr uint32_t kMinBoneRows = 4096;
		constexpr uint32_t kMaxPartitions = 64;
		// A geometry flag: its passes carry the detail level of its fade node
		constexpr uint32_t kUsesFadeNodeDetail = 1 << 27;
		constexpr uint8_t kDetailLevelMask = 0xF;

		/** @brief What the engine does in the sun's cascades with a shape that has no shadow casting flag. */
		enum class NonCasterMode : int32_t
		{
			kIgnore = 1,
			kVolumetricLightingOnly = 2
		};

		std::uintptr_t VTable(const void* a_object)
		{
			return *static_cast<const std::uintptr_t*>(a_object);
		}

		struct VTables
		{
			std::uintptr_t node = RE::VTABLE_NiNode[0].address();
			std::uintptr_t fadeNode = RE::VTABLE_BSFadeNode[0].address();
			std::uintptr_t leafNode = RE::VTABLE_BSLeafAnimNode[0].address();
			std::uintptr_t treeNode = RE::VTABLE_BSTreeNode[0].address();
			std::uintptr_t triShape = RE::VTABLE_BSTriShape[0].address();
			std::uintptr_t lighting = RE::VTABLE_BSLightingShaderProperty[0].address();
			std::uintptr_t effect = RE::VTABLE_BSEffectShaderProperty[0].address();
			std::uintptr_t dismemberSkin = RE::VTABLE_BSDismemberSkinInstance[0].address();
		};

		const VTables& Types()
		{
			static const VTables tables;
			return tables;
		}

		bool IsRootType(const void* a_object)
		{
			const auto table = VTable(a_object);
			return table == Types().fadeNode || table == Types().leafNode || table == Types().treeNode;
		}

		const RE::BSLeafAnimNode* AsLeafNode(const RE::BSFadeNode* a_node)
		{
			if (!a_node || (VTable(a_node) != Types().leafNode && VTable(a_node) != Types().treeNode))
				return nullptr;
			return static_cast<const RE::BSLeafAnimNode*>(a_node);
		}

		const RE::BSLightingShaderMaterialBase* LightingMaterial(const RE::BSShaderProperty* a_property)
		{
			if (!a_property || VTable(a_property) != Types().lighting || !a_property->material)
				return nullptr;
			return static_cast<const RE::BSLightingShaderMaterialBase*>(a_property->material);
		}

		/** @brief False while an object fades, when the engine gives it no shadow pass. */
		bool IsFadedIn(const RE::BSShaderProperty* a_property)
		{
			const auto* material = LightingMaterial(a_property);
			return material && a_property->fadeNode && a_property->fadeNode->GetRuntimeData().currentFade * material->materialAlpha >= 1.0f;
		}

		/** @brief Objects the engine's cull passes over: hidden ones, and ones without a bound. */
		bool IsSkipped(const RE::NiAVObject& a_object)
		{
			const auto& flags = a_object.GetFlags();
			return flags.any(RE::NiAVObject::Flag::kHidden) || (a_object.worldBound.radius == 0 && flags.none(RE::NiAVObject::Flag::kAlwaysDraw));
		}

		void Mix(uint64_t& a_hash, uint64_t a_value)
		{
			a_hash = ankerl::unordered_dense::detail::wyhash::hash(a_hash ^ a_value);
		}

		template <class T>
		void MixBits(uint64_t& a_hash, const T& a_value)
		{
			Mix(a_hash, ankerl::unordered_dense::detail::wyhash::hash(&a_value, sizeof(T)));
		}

		template <class T>
		bool SameBits(const T& a_left, const T& a_right)
		{
			return std::memcmp(&a_left, &a_right, sizeof(T)) == 0;
		}

		uint32_t TakeIndex(std::vector<uint32_t>& a_free, size_t a_size)
		{
			if (a_free.empty())
				return static_cast<uint32_t>(a_size);
			const auto index = a_free.back();
			a_free.pop_back();
			return index;
		}

		MeshSource DescribeMesh(const RE::BSGraphics::TriShape& a_mesh, uint32_t a_triangles, uint32_t a_layout)
		{
			const auto& desc = a_mesh.vertexDesc;
			return {
				.key = &a_mesh,
				.vertices = a_mesh.rawVertexData,
				.indices = a_mesh.rawIndexData,
				.triangleCount = a_triangles,
				// A vertex description starts with the vertex size in words
				.stride = static_cast<uint32_t>(std::bit_cast<uint64_t>(desc) & 0xF) * 4,
				.layout = a_layout,
				.texCoordOffset = desc.GetAttributeOffset(VertexFlag::VA_TEXCOORD0),
				.colorOffset = desc.GetAttributeOffset(VertexFlag::VA_COLOR),
				.normalOffset = desc.GetAttributeOffset(VertexFlag::VA_NORMAL),
				.skinOffset = desc.GetAttributeOffset(VertexFlag::VA_SKINNING)
			};
		}

		bool HasLayout(const RE::BSGraphics::VertexDesc& a_desc, uint32_t a_layout)
		{
			return (!(a_layout & kTexCoord) || a_desc.HasFlag(VertexFlag::VF_UV)) &&
			       (!(a_layout & kColor) || a_desc.HasFlag(VertexFlag::VF_COLORS)) &&
			       (!(a_layout & kNormal) || a_desc.HasFlag(VertexFlag::VF_NORMAL)) &&
			       (!(a_layout & kSkin) || a_desc.HasFlag(VertexFlag::VF_SKINNED));
		}
	}

	SceneRegistry::Identity SceneRegistry::Identify(const RE::BSGeometry& a_geometry)
	{
		const auto& data = a_geometry.GetGeometryRuntimeData();
		Identity identity;
		identity.skin = data.skinInstance.get();
		identity.mesh = identity.skin ? static_cast<const void*>(identity.skin->skinPartition.get()) : data.rendererData;
		if (const auto* property = identity.property = data.shaderProperty.get()) {
			identity.material = property->material;
			identity.flags = property->flags.underlying();
			identity.alpha = property->alpha;
		}
		if (const auto* alpha = data.alphaProperty.get())
			identity.alphaState = 1u << 31 | uint32_t{ alpha->alphaThreshold } << 16 | alpha->alphaFlags;
		return identity;
	}

	void SceneRegistry::WalkSubtree(const RE::NiNode& a_node, const RE::BSFadeNode& a_root, Walk& a_walk)
	{
		const auto& children = a_node.GetChildren();
		for (uint16_t i = 0; i < children.free_idx() && a_walk.still; ++i) {
			const auto* child = children[i].get();
			if (!child)
				continue;
			const bool skipped = IsSkipped(*child);
			Mix(a_walk.structure, reinterpret_cast<uintptr_t>(child) << 1 | uint64_t{ skipped });
			if (skipped)
				continue;
			// Controllers and physics bodies below the root move parts of an object on their own
			if (child->controllers || child->collisionObject) {
				a_walk.still = false;
			} else if (VTable(child) == Types().node) {
				WalkSubtree(static_cast<const RE::NiNode&>(*child), a_root, a_walk);
			} else if (VTable(child) == Types().triShape) {
				const auto& geometry = static_cast<const RE::BSGeometry&>(*child);
				const auto& data = geometry.GetGeometryRuntimeData();
				const auto* property = data.shaderProperty.get();
				const auto* material = LightingMaterial(property);
				if (data.skinInstance || (property && (property->controllers || property->fadeNode != &a_root)) ||
					(data.alphaProperty && data.alphaProperty->controllers) || (material && material->materialAlpha < 1.0f)) {
					a_walk.still = false;
					return;
				}
				MixBits(a_walk.structure, Identify(geometry));
				MixBits(a_walk.placement, geometry.world);
				a_walk.geometry.push_back(&geometry);
			} else {
				a_walk.still = false;
			}
		}
	}

	template <class T>
	void SceneRegistry::Propose(std::vector<const T*>& a_list, const T* a_object)
	{
		std::scoped_lock lock(candidateLock);
		if (a_list.size() < kMaxCandidates)
			a_list.push_back(a_object);
	}

	void SceneRegistry::OnDestroyed(const void* a_object)
	{
		std::scoped_lock lock(destroyedLock);
		destroyed.push_back(a_object);
	}

	bool SceneRegistry::Take(const RE::NiAVObject& a_object)
	{
		return IsRootType(&a_object) ? TakeRoot(static_cast<const RE::BSFadeNode*>(&a_object)) : TakeGeometry(static_cast<const RE::BSGeometry&>(a_object));
	}

	bool SceneRegistry::TakeRoot(const RE::BSFadeNode* a_root)
	{
		// Only these announce their destruction
		if (!IsRootType(a_root))
			return false;
		const auto entry = roots.find(a_root);
		if (entry == roots.end()) {
			Propose(rootCandidates, a_root);
			return false;
		}
		const auto& root = entry->second;
		if (!root.resident || !SameBits(root.world, a_root->world)) {
			if (root.resident || static_cast<int32_t>(frame - root.retryFrame) >= 0)
				Propose(rootCandidates, a_root);
			return false;
		}
		if (a_root->GetRuntimeData().currentFade < 1.0f || a_root->GetFadeAmount() == 0)
			return false;
		for (const auto caster : root.casters) {
			views[openView].shown[caster] = 1;
			if (casters[caster].sway)
				Sway(casters[caster], a_root);
		}
		return true;
	}

	bool SceneRegistry::TakeGeometry(const RE::BSGeometry& a_geometry)
	{
		if (VTable(&a_geometry) != Types().triShape)
			return false;
		const auto entry = casterOf.find(&a_geometry);
		// Taken for another of the light's maps
		if (entry != casterOf.end() && views[openView].shown[entry->second])
			return true;
		if (entry == casterOf.end() || Identify(a_geometry) != casters[entry->second].identity) {
			Propose(geometryCandidates, &a_geometry);
			return false;
		}
		auto& caster = casters[entry->second];
		if (caster.fate == Fate::kNothing)
			views[openView].shown[entry->second] = 1;
		if (caster.fate != Fate::kPooled)
			return caster.fate == Fate::kNothing;
		if (!IsFadedIn(caster.identity.property) || (caster.skinned && globals::features::softBody.Deforms(a_geometry)))
			return false;

		Place(caster, a_geometry);
		if (caster.skinned)
			HidePartitions(caster);
		if (caster.sway)
			Sway(caster, caster.identity.property->fadeNode);
		views[openView].shown[entry->second] = 1;
		return true;
	}

	void SceneRegistry::Place(Caster& a_caster, const RE::BSGeometry& a_geometry)
	{
		const auto& world = a_geometry.world;
		const auto& bound = a_geometry.worldBound;
		// A skin's bones already hold its place in the world
		if (SameBits(a_caster.bound, bound) && (a_caster.skinned || SameBits(a_caster.world, world)))
			return;
		a_caster.world = world;
		a_caster.bound = bound;
		a_caster.changed = true;
		a_caster.version = ++versions;
		a_caster.movedFrame = frame;
		for (uint32_t i = 0; i < a_caster.instanceCount; ++i) {
			auto& instance = instances[a_caster.firstInstance + i];
			const float translation[]{ world.translate.x, world.translate.y, world.translate.z };
			for (int row = 0; row < 3; ++row) {
				for (int column = 0; column < 3; ++column)
					instance.world[row][column] = world.scale * world.rotate.entry[row][column];
				instance.world[row][3] = translation[row];
			}
			const float sphere[]{ bound.center.x, bound.center.y, bound.center.z, bound.radius };
			std::ranges::copy(sphere, instance.bound);
		}
	}

	void SceneRegistry::Sway(const Caster& a_caster, const RE::BSFadeNode* a_tree)
	{
		static const auto fadeStart = reinterpret_cast<const float*>(REL::RelocationID(513234, 390974).address());
		static const auto fadeEnd = reinterpret_cast<const float*>(REL::RelocationID(513235, 390975).address());
		constexpr float kTimeScale = 6.0f;

		// Mirrors the TreeParams BSUtilityShader sets for a swaying draw
		const float wind = globals::game::smState->shadowSceneNode[0]->GetWindMagnitude();
		const auto* leaf = AsLeafNode(a_tree);
		if (!leaf) {
			sway[a_caster.deformation] = { 0, wind, 0, 1 };
			return;
		}
		const auto& data = leaf->GetLeafAnimRuntimeData();
		const float fade = 1.0f - (std::sqrt(data.sqrDistanceToCamera) - *fadeStart) / (*fadeEnd - *fadeStart);
		const float amplitude = std::min(std::max(fade * data.leafAmplitudeRefr, 0.0f), data.leafAmplitudeRefr);
		sway[a_caster.deformation] = { data.runningTime * kTimeScale, wind, amplitude, data.leafFrequency };
	}

	void SceneRegistry::HidePartitions(Caster& a_caster)
	{
		const auto* skin = a_caster.identity.skin;
		if (VTable(skin) != Types().dismemberSkin)
			return;
		const auto& data = static_cast<const RE::BSDismemberSkinInstance*>(skin)->GetRuntimeData();
		const auto count = std::min<uint32_t>(a_caster.instanceCount, std::max(data.numPartitions, 0));
		uint64_t hidden = 0;
		for (uint32_t i = 0; i < count; ++i)
			hidden |= uint64_t{ !data.partitions[i].visible } << i;
		if (hidden == a_caster.hiddenPartitions)
			return;
		a_caster.hiddenPartitions = hidden;
		a_caster.changed = true;
		for (uint32_t i = 0; i < a_caster.instanceCount; ++i) {
			const auto index = a_caster.firstInstance + i;
			instances[index].clusterCount = hidden >> i & 1 ? 0 : costs[index].clusters;
		}
	}

	uint32_t SceneRegistry::JoinBatch(const BatchKey& a_key)
	{
		const auto known = std::ranges::find_if(batches, [&](const BatchEntry& a_batch) { return a_batch.users && a_batch.key == a_key; });
		auto index = static_cast<uint32_t>(known - batches.begin());
		if (known == batches.end()) {
			index = TakeIndex(freeBatches, batches.size());
			if (index == batches.size())
				batches.emplace_back();
			batches[index] = { a_key, RE::NiPointer<RE::NiSourceTexture>(const_cast<RE::NiSourceTexture*>(a_key.texture)), 0 };
		}
		++batches[index].users;
		return index;
	}

	void SceneRegistry::LeaveBatch(uint32_t a_batch)
	{
		if (--batches[a_batch].users)
			return;
		batches[a_batch] = {};
		freeBatches.push_back(a_batch);
	}

	bool SceneRegistry::BuildInstances(Caster& a_caster, std::span<const MeshSource> a_meshes, const BatchKey& a_batch, const Instance& a_common)
	{
		std::vector<uint32_t> meshes;
		const auto undo = [&] {
			for (const auto mesh : meshes)
				pool.Release(mesh);
			return false;
		};
		for (const auto& source : a_meshes) {
			std::optional<uint32_t> mesh;
			try {
				mesh = pool.Acquire(source);
			} catch (const std::exception& e) {
				if (!std::exchange(outOfRoom, true))
					logger::warn("[GPU Shadows] No room for more geometry, the rest stays on the game's path: {}", e.what());
			}
			if (!mesh)
				return undo();
			meshes.push_back(*mesh);
		}

		const auto count = static_cast<uint32_t>(meshes.size());
		instanceRanges.Grow(CasterRenderer::kMaxInstances);
		const auto first = instanceRanges.Allocate(count);
		if (first == UINT32_MAX)
			return undo();
		usedInstances += count;
		if (first + count > instances.size()) {
			instances.resize(first + count);
			costs.resize(first + count);
		}
		for (uint32_t i = 0; i < count; ++i) {
			const auto& mesh = pool.Get(meshes[i]);
			auto& instance = instances[first + i] = a_common;
			instance.firstVertexWord = mesh.firstVertexWord;
			instance.flags |= mesh.source.layout | VertexWords(mesh.source.layout) << kStrideShift;
			instance.firstCluster = mesh.firstCluster;
			instance.clusterCount = mesh.clusterCount;
			instance.batch = JoinBatch(a_batch);
			costs[first + i] = { instance.batch, mesh.indexCount, mesh.clusterCount, meshes[i] };
		}
		a_caster.firstInstance = static_cast<uint16_t>(first);
		a_caster.instanceCount = static_cast<uint16_t>(count);
		return true;
	}

	// Follows BSLightingShaderProperty's shadow map pass rules and what BSUtilityShader then reads from the material
	void SceneRegistry::Build(Caster& a_caster)
	{
		static const auto nonCasterMode = reinterpret_cast<const NonCasterMode*>(REL::RelocationID(513334, 391108).address());

		const auto& geometry = *a_caster.geometry;
		const auto* property = a_caster.identity.property;
		const auto* skin = a_caster.identity.skin;
		a_caster.fate = Fate::kNothing;
		if (!property || !a_caster.identity.mesh)
			return;
		const auto* material = LightingMaterial(property);
		if (!material) {
			// Effect shapes never cast; anything else keeps its own shadow passes
			if (VTable(property) != Types().effect)
				a_caster.fate = Fate::kEngine;
			return;
		}

		const auto& flags = property->flags;
		const auto* alpha = geometry.GetGeometryRuntimeData().alphaProperty.get();
		const bool blended = alpha && alpha->GetAlphaBlending();
		const bool decal = flags.any(Flag::kDecal, Flag::kDynamicDecal);
		if (flags.any(Flag::kTempRefraction, Flag::kRefraction))
			return;
		if (flags.all(Flag::kHairTint) && decal) {
			if (blended && flags.all(Flag::kZBufferWrite))
				a_caster.fate = Fate::kEngine;
			return;
		}
		if (blended)
			return;

		BatchKey batch{ .twoSided = flags.all(Flag::kTwoSided), .twoSidedIndoors = InteriorSun::IsDrawnDoubleSided(flags) };
		if (flags.none(Flag::kCastShadows)) {
			if (*nonCasterMode == NonCasterMode::kIgnore)
				return;
			batch.volumetricOnly = *nonCasterMode == NonCasterMode::kVolumetricLightingOnly;
		}

		a_caster.fate = Fate::kEngine;
		if (decal || flags.any(Flag::kMultiTextureLandscape, Flag::kLODLandscape, Flag::kLODObjects, Flag::kHDLODObjects) ||
			flags.all(Flag::kSkinned) != (skin != nullptr))
			return;

		Instance common{};
		common.flags = batch.volumetricOnly ? kVolumetricOnly : 0;
		uint32_t layout = skin ? kSkin : kPositionOnly;
		bool sways = false;
		if (alpha && alpha->GetAlphaTesting()) {
			batch.texture = material->diffuseTexture.get();
			batch.clampMode = material->textureClampMode;
			if (!batch.texture || property->controllers || alpha->controllers)
				return;
			// The engine scales the threshold first and drops the fraction
			common.alphaReference = static_cast<float>(static_cast<int>(alpha->alphaThreshold * property->alpha)) / 255.0f;
			const auto set = globals::game::smState->textureTransformCurrentBuffer;
			const auto& offset = material->texCoordOffset[set];
			const auto& scale = material->texCoordScale[set];
			const float transform[]{ offset.x, offset.y, scale.x, scale.y };
			std::ranges::copy(transform, common.texCoordOffsetScale);
			layout |= kTexCoord;

			const bool treeAnim = flags.all(Flag::kTreeAnim);
			if (treeAnim && skin)
				return;
			if (flags.all(Flag::kVertexColors)) {
				sways = treeAnim && flags.none(Flag::kModelSpaceNormals);
				if (sways)
					layout |= kColor | kNormal;
				else if (!treeAnim)
					layout |= kColor;
			}
			if (sways)
				common.flags |= kSway;
		}

		std::vector<MeshSource> meshes;
		uint32_t boneRows = 0;
		if (skin) {
			const auto* partitions = skin->skinPartition.get();
			const auto* data = skin->skinData.get();
			if (!data || !data->GetBoneCount() || !partitions->numPartitions || partitions->numPartitions > kMaxPartitions)
				return;
			if ((geometry.GetFlags().underlying() & kUsesFadeNodeDetail) && !(property->fadeNode && (property->fadeNode->GetRuntimeData().unk152 & kDetailLevelMask)))
				return;
			for (uint32_t i = 0; i < partitions->numPartitions; ++i) {
				const auto& partition = partitions->partitions[i];
				// Partitions above the base detail level come and go with distance
				if (!partition.buffData || partition.lodCategory || !HasLayout(partition.buffData->vertexDesc, layout))
					return;
				meshes.push_back(DescribeMesh(*partition.buffData, partition.triangles, layout));
			}
			boneRows = data->GetBoneCount() * kRowsPerBone;
		} else {
			const auto* mesh = static_cast<const RE::BSGraphics::TriShape*>(a_caster.identity.mesh);
			if (!HasLayout(mesh->vertexDesc, layout))
				return;
			meshes.push_back(DescribeMesh(*mesh, static_cast<const RE::BSTriShape&>(geometry).GetTrishapeRuntimeData().triangleCount, layout));
		}

		if (skin) {
			auto first = boneRanges.Allocate(boneRows);
			if (first == UINT32_MAX) {
				boneRanges.Grow(boneRanges.Capacity() + std::max(boneRows, kMinBoneRows));
				first = boneRanges.Allocate(boneRows);
			}
			a_caster.skinned = true;
			a_caster.boneRows = boneRows;
			a_caster.deformation = common.deformation = first;
		} else if (sways) {
			a_caster.sway = true;
			a_caster.deformation = common.deformation = TakeIndex(freeSway, sway.size());
			if (a_caster.deformation == sway.size())
				sway.emplace_back();
		}

		if (!BuildInstances(a_caster, meshes, batch, common))
			return;
		a_caster.fate = Fate::kPooled;
		// No live bound has a negative radius, so this always writes the placement
		a_caster.bound.radius = -1;
		Place(a_caster, geometry);
	}

	void SceneRegistry::Release(Caster& a_caster)
	{
		for (uint32_t i = 0; i < a_caster.instanceCount; ++i) {
			auto& cost = costs[a_caster.firstInstance + i];
			pool.Release(cost.mesh);
			LeaveBatch(cost.batch);
			cost = {};
		}
		instanceRanges.Free(a_caster.firstInstance, a_caster.instanceCount);
		usedInstances -= a_caster.instanceCount;
		if (a_caster.skinned)
			boneRanges.Free(a_caster.deformation, a_caster.boneRows);
		else if (a_caster.sway)
			freeSway.push_back(a_caster.deformation);
		a_caster = {};
	}

	void SceneRegistry::QueueUpload(Caster& a_caster)
	{
		if (!std::exchange(a_caster.changed, false))
			return;
		for (uint32_t i = 0; i < a_caster.instanceCount; ++i)
			changedInstances.push_back(a_caster.firstInstance + i);
	}

	uint32_t SceneRegistry::Register(const RE::BSGeometry& a_geometry)
	{
		const auto [entry, added] = casterOf.try_emplace(&a_geometry, 0u);
		if (added) {
			entry->second = TakeIndex(freeCasters, casters.size());
			if (entry->second == casters.size())
				casters.emplace_back();
		}
		const auto index = entry->second;
		auto& caster = casters[index];
		const auto identity = Identify(a_geometry);
		if (added || identity != caster.identity) {
			DropRoot(caster.root);
			Release(caster);
			caster.geometry = &a_geometry;
			caster.identity = identity;
			caster.property.reset(const_cast<RE::BSShaderProperty*>(identity.property));
			Build(caster);
		} else if (caster.fate == Fate::kPooled) {
			Place(caster, a_geometry);
		}
		QueueUpload(caster);
		return index;
	}

	void SceneRegistry::RegisterRoot(const RE::BSFadeNode& a_root)
	{
		Root root;
		root.retryFrame = frame + kRetryFrames;
		const auto known = roots.find(&a_root);
		const bool moved = known != roots.end() && known->second.resident && !SameBits(known->second.world, a_root.world);

		// Once it has moved, the engine walks it for a while, and its geometry is placed as it is found
		static const RE::BSFixedString behaviorGraph("BGED");
		Walk walk;
		walk.still = !moved && !a_root.controllers && !a_root.HasExtraData(behaviorGraph);
		WalkSubtree(a_root, a_root, walk);
		if (walk.still) {
			for (const auto* geometry : walk.geometry) {
				const auto index = Register(*geometry);
				if (casters[index].fate == Fate::kEngine) {
					walk.still = false;
					break;
				}
				root.casters.push_back(index);
			}
		}
		if (walk.still) {
			root.resident = true;
			root.structure = walk.structure;
			root.placement = walk.placement;
			root.world = a_root.world;
			for (const auto index : root.casters)
				casters[index].root = &a_root;
		}
		DropRoot(&a_root);
		residentRoots += root.resident;
		roots[&a_root] = std::move(root);
	}

	void SceneRegistry::DropRoot(const void* a_root)
	{
		if (const auto entry = roots.find(a_root); entry != roots.end()) {
			residentRoots -= entry->second.resident;
			roots.erase(entry);
		}
	}

	void SceneRegistry::Forget(const void* a_object)
	{
		DropRoot(a_object);
		const auto entry = casterOf.find(a_object);
		if (entry == casterOf.end())
			return;
		const auto index = entry->second;
		casterOf.erase(entry);
		DropRoot(casters[index].root);
		Release(casters[index]);
		freeCasters.push_back(index);
	}

	void SceneRegistry::Validate()
	{
		for (uint32_t i = 0; i < kValidatedPerFrame && !roots.empty(); ++i) {
			validated = validated + 1 < roots.size() ? validated + 1 : 0;
			auto& [object, root] = *(roots.begin() + validated);
			if (!root.resident)
				continue;
			const auto& node = *static_cast<const RE::BSFadeNode*>(object);
			Walk walk;
			WalkSubtree(node, node, walk);
			if (!walk.still || walk.structure != root.structure) {
				DropRoot(object);
			} else if (walk.placement != root.placement && SameBits(root.world, node.world)) {
				// Parts of it move without anything announcing it
				--residentRoots;
				root.resident = false;
				root.retryFrame = frame + kRetryFrames;
			}
		}
	}

	void SceneRegistry::BeginFrame()
	{
		++frame;
		viewCount = 0;
		bonesVisible = false;
		for (const auto index : visibleCasters)
			casters[index].visible = false;
		visibleCasters.clear();

		// Held throughout: an object that is not in the list yet cannot be destroyed before this is done with it
		std::scoped_lock lock(destroyedLock);
		std::ranges::sort(destroyed);
		for (const auto* object : destroyed)
			Forget(object);

		const auto deadline = std::chrono::steady_clock::now() + kRegistrationBudget;
		const auto registerAll = [&](auto& a_candidates, auto&& a_register) {
			// The cull of each cascade may offer the same object
			std::ranges::sort(a_candidates);
			a_candidates.erase(std::ranges::unique(a_candidates).begin(), a_candidates.end());
			for (const auto* object : a_candidates) {
				if (std::chrono::steady_clock::now() >= deadline)
					break;
				if (!std::ranges::binary_search(destroyed, static_cast<const void*>(object)))
					a_register(*object);
			}
			a_candidates.clear();
		};
		registerAll(rootCandidates, [&](const RE::BSFadeNode& a_root) { RegisterRoot(a_root); });
		registerAll(geometryCandidates, [&](const RE::BSGeometry& a_geometry) { Register(a_geometry); });
		Validate();
		destroyed.clear();

		// More entries than instances means frames went by without an upload
		if (changedInstances.size() > instances.size()) {
			std::ranges::sort(changedInstances);
			const auto repeated = std::ranges::unique(changedInstances);
			changedInstances.erase(repeated.begin(), repeated.end());
		}
	}

	void SceneRegistry::BeginView(const void* a_light)
	{
		const auto known = std::ranges::find(std::span(views.data(), viewCount), a_light, &View::light);
		openView = static_cast<size_t>(known - std::span(views.data(), viewCount).begin());
		if (openView < viewCount)
			return;
		if (viewCount++ == views.size())
			views.emplace_back();
		auto& view = views[openView];
		view.light = a_light;
		view.shown.assign(casters.size(), 0);
		view.casters.batches.clear();
	}

	const SceneRegistry::View* SceneRegistry::FindView(const void* a_light) const
	{
		const std::span open(views.data(), viewCount);
		const auto view = std::ranges::find(open, a_light, &View::light);
		return view != open.end() ? &*view : nullptr;
	}

	void SceneRegistry::Exclude(const RE::BSGeometry* a_geometry, ViewCasters& a_casters) const
	{
		const auto entry = casterOf.find(a_geometry);
		if (entry == casterOf.end())
			return;
		const auto& caster = casters[entry->second];
		for (uint32_t i = caster.firstInstance; i < uint32_t{ caster.firstInstance } + caster.instanceCount; ++i)
			a_casters.bits[i / 32] &= ~(1u << i % 32);
	}

	void SceneRegistry::Light(const Caster& a_caster, uint32_t a_lightMask)
	{
		auto* data = a_caster.property ? a_caster.property->lightData : nullptr;
		if (!data)
			return;
		// The main view builds its passes on another thread meanwhile
		std::atomic_ref mask(data->activeLightMask);
		if ((mask.load(std::memory_order_relaxed) & a_lightMask) != a_lightMask)
			mask.fetch_or(a_lightMask, std::memory_order_relaxed);
	}

	void SceneRegistry::Empty(ViewCasters& a_casters) const
	{
		a_casters.bits.assign(instances.size() / 32 + 1, 0);
		a_casters.batchIndices.assign(batches.size(), 0);
		a_casters.batches.clear();
		a_casters.clusters = 0;
		a_casters.chunks = 0;
	}

	void SceneRegistry::Add(const Caster& a_caster, ViewCasters& a_casters) const
	{
		for (uint32_t i = a_caster.firstInstance; i < uint32_t{ a_caster.firstInstance } + a_caster.instanceCount; ++i) {
			const auto& cost = costs[i];
			a_casters.bits[i / 32] |= 1u << i % 32;
			a_casters.batchIndices[cost.batch] += cost.indices;
			a_casters.clusters += cost.clusters;
			a_casters.chunks += CasterRenderer::Chunks(cost.clusters);
		}
	}

	void SceneRegistry::ListBatches(ViewCasters& a_casters) const
	{
		for (uint32_t i = 0; i < batches.size(); ++i) {
			if (a_casters.batchIndices[i])
				a_casters.batches.push_back(i);
		}
		std::ranges::sort(a_casters.batches, {}, [&](uint32_t a_batch) {
			const auto& key = batches[a_batch].key;
			return std::tuple(key.twoSided, key.twoSidedIndoors, key.texture != nullptr, a_batch);
		});
	}

	void SceneRegistry::Show(View& a_view, uint32_t a_caster)
	{
		auto& caster = casters[a_caster];
		if (!std::exchange(caster.visible, true))
			visibleCasters.push_back(a_caster);
		QueueUpload(caster);
		Add(caster, a_view.casters);
		if (caster.skinned || caster.sway || frame - caster.movedFrame < kStillFrames)
			Add(caster, a_view.moving);
		else
			a_view.stillKey += ankerl::unordered_dense::hash<uint64_t>{}(caster.version);
		bonesVisible |= caster.skinned;
	}

	void SceneRegistry::EndView(uint32_t a_lightMask)
	{
		auto& view = views[openView];
		const auto& shown = view.shown;
		Empty(view.casters);
		Empty(view.moving);
		view.stillKey = 0;

		constexpr size_t kStep = sizeof(uint64_t);
		for (size_t first = 0; first < shown.size(); first += kStep) {
			const auto count = std::min(kStep, shown.size() - first);
			uint64_t any = 0;
			std::memcpy(&any, &shown[first], count);
			if (!any)
				continue;
			for (size_t i = first; i < first + count; ++i) {
				if (!shown[i])
					continue;
				Light(casters[i], a_lightMask);
				if (casters[i].instanceCount)
					Show(view, static_cast<uint32_t>(i));
			}
		}

		ListBatches(view.casters);
		ListBatches(view.moving);
	}

	void SceneRegistry::Upload(CasterRenderer& a_renderer)
	{
		stats = { static_cast<uint32_t>(viewCount), static_cast<uint32_t>(visibleCasters.size()), 0, static_cast<uint32_t>(changedInstances.size()) };
		for (const auto& view : std::span(views.data(), viewCount))
			stats.batches += static_cast<uint32_t>(view.casters.batches.size());
		a_renderer.UploadInstances(instances, changedInstances);
		changedInstances.clear();

		if (!sway.empty()) {
			std::memcpy(a_renderer.treeSway.Map(static_cast<uint32_t>(sway.size())), sway.data(), sway.size() * sizeof(sway[0]));
			a_renderer.treeSway.Unmap();
		}
		if (!bonesVisible)
			return;

		// Brings a skin's bone matrices up to date, once per frame and skin; the engine's own draws then find them done
		static REL::Relocation<void (*)(RE::NiSkinInstance*, const RE::NiTransform*)> UpdateBoneMatrices{ REL::RelocationID(75655, 77461) };
		auto* rows = static_cast<std::array<float, 4>*>(a_renderer.bones.Map(boneRanges.Capacity()));
		{
			std::scoped_lock lock(destroyedLock);
			std::ranges::sort(destroyed);
			for (const auto index : visibleCasters) {
				const auto& caster = casters[index];
				if (!caster.skinned || std::ranges::binary_search(destroyed, static_cast<const void*>(caster.geometry)))
					continue;
				auto* skin = caster.geometry->GetGeometryRuntimeData().skinInstance.get();
				if (skin != caster.identity.skin || !skin->skinData || skin->skinData->GetBoneCount() * kRowsPerBone != caster.boneRows)
					continue;
				UpdateBoneMatrices(skin, &caster.geometry->world);
				std::memcpy(rows + caster.deformation, skin->boneMatrices, caster.boneRows * sizeof(rows[0]));
			}
		}
		a_renderer.bones.Unmap();
	}

	void SceneRegistry::Clear()
	{
		for (auto& caster : casters)
			Release(caster);
		casterOf.clear();
		roots.clear();
		casters.clear();
		freeCasters.clear();
		visibleCasters.clear();
		views.clear();
		viewCount = 0;
		instances.clear();
		costs.clear();
		changedInstances.clear();
		batches.clear();
		freeBatches.clear();
		sway.clear();
		freeSway.clear();
		rootCandidates.clear();
		geometryCandidates.clear();
		residentRoots = 0;
		pool = {};
		outOfRoom = false;
		stats = {};
		std::scoped_lock lock(destroyedLock);
		destroyed.clear();
	}
}
