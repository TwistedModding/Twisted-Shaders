#pragma once

#include "GeometryPool.h"

#include <array>

namespace ShadowScene
{
	/** @brief Instance flags above the vertex layout bits. Mirrors GPUShadows/Common.hlsli. */
	enum InstanceFlags : uint32_t
	{
		kStrideShift = 8,
		kSway = 1 << 16,
		kVolumetricOnly = 1 << 17
	};

	/** @brief One pooled mesh placed in the world. Mirrors GPUShadows/Common.hlsli. */
	struct Instance
	{
		float world[3][4];
		float bound[4];
		float texCoordOffsetScale[4]{ 0, 0, 1, 1 };
		uint32_t firstVertexWord = 0;
		uint32_t flags = 0;
		uint32_t firstCluster = 0;
		uint32_t clusterCount = 0;
		uint32_t batch = 0;
		uint32_t deformation = 0;
		float alphaReference = 0;
		uint32_t padding = 0;
	};
	static_assert(sizeof(Instance) == 112);

	/** @brief The part of the world a shadow map covers. Mirrors GPUShadows/Culling.hlsli. */
	struct CullVolume
	{
		std::array<std::array<float, 4>, 6> planes{};  // facing inwards
		std::array<float, 4> reach{};                  // sphere, unused without a radius
		uint32_t activePlanes = 0;
	};

	/** @brief Which casters a pass draws. Mirrors GPUShadows/Common.hlsli. */
	enum class CasterSet : uint32_t
	{
		kShadowCasters,
		kVolumetricOnly,
		kAll
	};

	/** @brief How casters land in a shadow map. */
	enum class Projection
	{
		kCascade,        // flattened onto the near plane
		kWindowCascade,  // and clipped where Interior Sun lets light in through a window
		kSpot,
		kParaboloid,  // half of a point light's surroundings
		kTotal
	};

	/** @brief The casters one light was given. Sizes are upper bounds over all of its shadow maps. */
	struct ViewCasters
	{
		std::vector<uint32_t> bits;          // by instance
		std::vector<uint32_t> batchIndices;  // most indices each batch can draw
		std::vector<uint32_t> batches;       // those with any, ordered to change state as little as possible
		uint32_t clusters = 0;
		uint32_t chunks = 0;
	};

	/** @brief A default-usage or processor-written GPU buffer that is replaced by a larger one on demand. */
	class GrowableBuffer
	{
	public:
		enum class Kind
		{
			kDynamic,     // structured, written by the processor
			kStructured,  // structured, written by compute shaders
			kIndices,     // raw, index buffer
			kArguments    // raw, indirect arguments
		};

		GrowableBuffer(const char* a_name, uint32_t a_stride, Kind a_kind) :
			name(a_name), stride(a_stride), kind(a_kind) {}

		/** @brief Makes room for a number of elements. Contents are lost when it grows. @return True when it grew. */
		bool Reserve(uint32_t a_count);
		/** @brief Discards a dynamic buffer and returns its memory to write; pair with Unmap. */
		void* Map(uint32_t a_count);
		void Unmap();

		ID3D11Buffer* Get() const { return buffer.get(); }
		ID3D11ShaderResourceView* SRV() const { return srv.get(); }
		ID3D11UnorderedAccessView* UAV() const { return uav.get(); }
		uint64_t Bytes() const { return uint64_t{ capacity } * stride; }

	private:
		const char* name;
		uint32_t stride;
		Kind kind;
		uint32_t capacity = 0;
		winrt::com_ptr<ID3D11Buffer> buffer;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};

	/**
	 * @brief Culls pooled casters on the GPU and draws the survivors with one indirect draw per batch.
	 *
	 * For every view, compute shaders test instances and then their clusters, and write one index buffer whose indices
	 * name both the instance and the vertex. The vertex shader pulls both, so meshes of any kind share a draw.
	 * Knows nothing about the engine. Render thread only.
	 */
	class CasterRenderer
	{
	public:
		// The generated indices keep the instance in their upper half
		static constexpr uint32_t kMaxInstances = 0xFFFF;

		static constexpr uint32_t Chunks(uint32_t a_clusters) { return (a_clusters + 63) / 64; }

		/** @brief Compiles every shader. @return False when one failed; the renderer must not be used then. */
		bool Compile();
		bool IsReady() const { return ready; }
		/** @brief Uploads the changed instances. This and Cull throw when a resource cannot be made. */
		void UploadInstances(std::span<const Instance> a_instances, std::span<const uint32_t> a_changed);
		/** @brief Fills the index buffer and draw arguments for one shadow map. */
		void Cull(const GeometryPool& a_pool, const ViewCasters& a_casters, const CullVolume& a_volume, CasterSet a_set);
		/** @brief Sets the half and scale of the paraboloid maps that follow. @param a_side 1 in front of the light, -1 behind it. */
		void SetParaboloid(float a_inverseRadius, float a_side);
		void BindDraw(const GeometryPool& a_pool, Projection a_projection, bool a_alphaTest);
		void Draw(uint32_t a_batch);
		void UnbindDraw();

		GrowableBuffer bones{ "GPUShadows::Bones", 16, GrowableBuffer::Kind::kDynamic };
		GrowableBuffer treeSway{ "GPUShadows::TreeSway", 16, GrowableBuffer::Kind::kDynamic };

		uint64_t Bytes() const;

	private:
		struct DrawShaders
		{
			winrt::com_ptr<ID3D11VertexShader> vertex;
			winrt::com_ptr<ID3D11PixelShader> pixel;
		};

		DrawShaders& GetDrawShaders(Projection a_projection, bool a_alphaTest) { return drawShaders[static_cast<size_t>(a_projection)][a_alphaTest]; }

		GrowableBuffer paraboloid{ "GPUShadows::Paraboloid", 16, GrowableBuffer::Kind::kDynamic };
		GrowableBuffer instances{ "GPUShadows::Instances", sizeof(Instance), GrowableBuffer::Kind::kStructured };
		GrowableBuffer updates{ "GPUShadows::InstanceUpdates", sizeof(Instance) + sizeof(uint32_t), GrowableBuffer::Kind::kDynamic };
		GrowableBuffer visibleBits{ "GPUShadows::VisibleBits", sizeof(uint32_t), GrowableBuffer::Kind::kDynamic };
		GrowableBuffer chunks{ "GPUShadows::Chunks", 8, GrowableBuffer::Kind::kStructured };
		GrowableBuffer visibleClusters{ "GPUShadows::VisibleClusters", 16, GrowableBuffer::Kind::kStructured };
		GrowableBuffer indices{ "GPUShadows::Indices", sizeof(uint32_t), GrowableBuffer::Kind::kIndices };
		GrowableBuffer chunkArgs{ "GPUShadows::ChunkArgs", sizeof(uint32_t), GrowableBuffer::Kind::kArguments };
		GrowableBuffer drawArgs{ "GPUShadows::DrawArgs", sizeof(uint32_t), GrowableBuffer::Kind::kArguments };
		std::vector<uint32_t> argsTemplate;
		uint32_t instanceCount = 0;

		winrt::com_ptr<ID3D11Buffer> constants;
		winrt::com_ptr<ID3D11ComputeShader> updateShader;
		winrt::com_ptr<ID3D11ComputeShader> cullInstancesShader;
		winrt::com_ptr<ID3D11ComputeShader> cullClustersShader;
		winrt::com_ptr<ID3D11ComputeShader> buildIndicesShader;
		std::array<std::array<DrawShaders, 2>, static_cast<size_t>(Projection::kTotal)> drawShaders;
		bool ready = false;
	};
}
