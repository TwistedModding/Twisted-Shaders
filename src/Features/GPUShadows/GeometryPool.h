#pragma once

#include "Utils/BufferRangeAllocator.h"

#include <ankerl/unordered_dense.h>
#include <d3d11.h>
#include <winrt/base.h>

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ShadowScene
{
	/** @brief Vertex attributes kept after the position, in this order. Mirrors GPUShadows/Common.hlsli. */
	enum VertexLayout : uint32_t
	{
		kPositionOnly = 0,
		kTexCoord = 1 << 0,
		kColor = 1 << 1,
		kNormal = 1 << 2,
		kSkin = 1 << 3
	};

	/** @brief Size of a pooled vertex in words. */
	uint32_t VertexWords(uint32_t a_layout);

	/** @brief Processor-side copy of a mesh. Attribute offsets are in bytes from the start of a vertex. */
	struct MeshSource
	{
		const void* key = nullptr;
		const uint8_t* vertices = nullptr;
		const uint16_t* indices = nullptr;
		uint32_t triangleCount = 0;
		uint32_t stride = 0;
		uint32_t layout = kPositionOnly;
		uint32_t texCoordOffset = 0;
		uint32_t colorOffset = 0;
		uint32_t normalOffset = 0;
		uint32_t skinOffset = 0;
	};

	/** @brief A run of consecutive triangles and its bounding sphere in mesh space. Mirrors GPUShadows/Common.hlsli. */
	struct Cluster
	{
		float center[3];
		float radius;
		uint32_t firstIndex;
		uint32_t triangleCount;
	};
	static_assert(sizeof(Cluster) == 24);

	/** @brief A growable GPU buffer whose contents survive growth, with ranges handed out by an allocator. */
	class PoolBuffer
	{
	public:
		PoolBuffer(const char* a_name, uint32_t a_stride, bool a_raw) :
			name(a_name), stride(a_stride), raw(a_raw) {}

		/** @brief Returns the first element of a free range, growing the buffer when none fits. Throws when it cannot. */
		uint32_t Allocate(uint32_t a_count);
		void Free(uint32_t a_first, uint32_t a_count) { ranges.Free(a_first, a_count); }
		void Upload(uint32_t a_first, uint32_t a_count, const void* a_data);
		ID3D11ShaderResourceView* SRV() const { return view.get(); }
		uint64_t Bytes() const { return uint64_t{ ranges.Capacity() } * stride; }

	private:
		void Grow(uint32_t a_capacity);

		const char* name;
		uint32_t stride;
		bool raw;
		Util::BufferRangeAllocator ranges;
		winrt::com_ptr<ID3D11Buffer> buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> view;
	};

	/**
	 * @brief Every caster mesh in one vertex, one index and one cluster buffer.
	 *
	 * A mesh is uploaded once, when its first instance registers, and freed with its last. Only the vertices its
	 * triangles use are kept, and of those only the attributes shadow maps read. Render thread only.
	 */
	class GeometryPool
	{
	public:
		static constexpr uint32_t kClusterTriangles = 128;

		struct Mesh
		{
			MeshSource source;
			uint32_t firstVertexWord = 0;
			uint32_t vertexWords = 0;
			uint32_t firstIndex = 0;
			uint32_t indexCount = 0;
			uint32_t firstCluster = 0;
			uint32_t clusterCount = 0;
			uint32_t users = 0;
		};

		/** @brief Adds a user to a mesh, uploading it first when it is new. Empty when the mesh cannot be pooled. */
		std::optional<uint32_t> Acquire(const MeshSource& a_source);
		void Release(uint32_t a_mesh);
		const Mesh& Get(uint32_t a_mesh) const { return meshes[a_mesh]; }

		ID3D11ShaderResourceView* Vertices() const { return vertices.SRV(); }
		ID3D11ShaderResourceView* Indices() const { return indices.SRV(); }
		ID3D11ShaderResourceView* Clusters() const { return clusters.SRV(); }
		size_t MeshCount() const { return lookup.size(); }
		uint64_t Bytes() const { return vertices.Bytes() + indices.Bytes() + clusters.Bytes(); }

	private:
		struct Key
		{
			const void* mesh;
			uint32_t layout;
			bool operator==(const Key&) const = default;
		};
		struct KeyHash
		{
			using is_avalanching = void;
			uint64_t operator()(const Key& a_key) const noexcept
			{
				return ankerl::unordered_dense::detail::wyhash::hash(reinterpret_cast<uintptr_t>(a_key.mesh) ^ a_key.layout);
			}
		};

		void Build(Mesh& a_mesh);

		ankerl::unordered_dense::map<Key, uint32_t, KeyHash> lookup;
		std::vector<Mesh> meshes;
		std::vector<uint32_t> freeMeshes;

		PoolBuffer vertices{ "GPUShadows::Vertices", sizeof(uint32_t), true };
		// Two indices to an element, the size raw buffer access needs
		PoolBuffer indices{ "GPUShadows::MeshIndices", sizeof(uint32_t), true };
		PoolBuffer clusters{ "GPUShadows::Clusters", sizeof(Cluster), false };

		std::vector<uint32_t> vertexScratch;
		std::vector<uint16_t> indexScratch;
		std::vector<Cluster> clusterScratch;
	};
}
