#include "GeometryPool.h"

#include "Globals.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace ShadowScene
{
	namespace
	{
		constexpr uint32_t kMinPoolBytes = 1 << 20;
		// Past this the pools stop growing and further meshes stay on the engine's path
		constexpr uint64_t kMaxPoolBytes = 512ull << 20;
		constexpr uint32_t kPositionWords = 3;
		constexpr uint32_t kSkinWords = 3;

		void Bound(Cluster& a_cluster, const std::vector<uint32_t>& a_vertices, uint32_t a_stride, std::span<const uint16_t> a_indices)
		{
			float low[3], high[3];
			std::ranges::fill(low, FLT_MAX);
			std::ranges::fill(high, -FLT_MAX);
			const auto position = [&](uint16_t a_index) { return reinterpret_cast<const float*>(&a_vertices[size_t{ a_index } * a_stride]); };
			for (const auto index : a_indices) {
				for (int axis = 0; axis < 3; ++axis) {
					low[axis] = std::min(low[axis], position(index)[axis]);
					high[axis] = std::max(high[axis], position(index)[axis]);
				}
			}
			for (int axis = 0; axis < 3; ++axis)
				a_cluster.center[axis] = (low[axis] + high[axis]) * 0.5f;
			float squared = 0;
			for (const auto index : a_indices) {
				float distance = 0;
				for (int axis = 0; axis < 3; ++axis) {
					const float delta = position(index)[axis] - a_cluster.center[axis];
					distance += delta * delta;
				}
				squared = std::max(squared, distance);
			}
			a_cluster.radius = std::sqrt(squared);
		}
	}

	uint32_t VertexWords(uint32_t a_layout)
	{
		return kPositionWords + std::popcount(a_layout & (kTexCoord | kColor | kNormal)) + (a_layout & kSkin ? kSkinWords : 0);
	}

	void PoolBuffer::Grow(uint32_t a_capacity)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = a_capacity * stride;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = raw ? 0 : stride;
		winrt::com_ptr<ID3D11Buffer> grown;
		DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, grown.put()));

		D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
		viewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		viewDesc.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
		viewDesc.BufferEx.NumElements = a_capacity;
		viewDesc.BufferEx.Flags = raw ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0;
		winrt::com_ptr<ID3D11ShaderResourceView> grownView;
		DX::ThrowIfFailed(globals::d3d::device->CreateShaderResourceView(grown.get(), &viewDesc, grownView.put()));
		Util::SetResourceName(grown.get(), "%s", name);
		Util::SetResourceName(grownView.get(), "%s SRV", name);

		if (buffer)
			globals::d3d::context->CopySubresourceRegion(grown.get(), 0, 0, 0, 0, buffer.get(), 0, nullptr);
		buffer = std::move(grown);
		view = std::move(grownView);
		ranges.Grow(a_capacity);
	}

	uint32_t PoolBuffer::Allocate(uint32_t a_count)
	{
		const auto first = ranges.Allocate(a_count);
		if (first != UINT32_MAX)
			return first;
		// Half as much again, so streaming in a cell does not copy the pool for every mesh
		const uint64_t capacity = ranges.Capacity();
		const uint64_t limit = kMaxPoolBytes / stride;
		if (capacity + a_count > limit)
			throw std::runtime_error("the shared geometry buffers are full");
		Grow(static_cast<uint32_t>(std::min(limit, std::max<uint64_t>({ kMinPoolBytes / stride, capacity + capacity / 2, capacity + a_count }))));
		return ranges.Allocate(a_count);
	}

	void PoolBuffer::Upload(uint32_t a_first, uint32_t a_count, const void* a_data)
	{
		const D3D11_BOX range{ a_first * stride, 0, 0, (a_first + a_count) * stride, 1, 1 };
		globals::d3d::context->UpdateSubresource(buffer.get(), 0, &range, a_data, 0, 0);
	}

	void GeometryPool::Build(Mesh& a_mesh)
	{
		const auto& source = a_mesh.source;
		const std::span sourceIndices{ source.indices, size_t{ source.triangleCount } * 3 };
		const auto [low, high] = std::ranges::minmax(sourceIndices);
		const uint32_t words = VertexWords(source.layout);
		const uint32_t count = high - low + 1u;

		vertexScratch.resize(size_t{ count } * words);
		auto* out = vertexScratch.data();
		for (uint32_t i = 0; i < count; ++i) {
			const auto* vertex = source.vertices + size_t{ low + i } * source.stride;
			const auto copy = [&](uint32_t a_offset, uint32_t a_words) {
				std::memcpy(out, vertex + a_offset, a_words * sizeof(uint32_t));
				out += a_words;
			};
			copy(0, kPositionWords);
			if (source.layout & kTexCoord)
				copy(source.texCoordOffset, 1);
			if (source.layout & kColor)
				copy(source.colorOffset, 1);
			if (source.layout & kNormal)
				copy(source.normalOffset, 1);
			if (source.layout & kSkin)
				copy(source.skinOffset, kSkinWords);
		}

		a_mesh.indexCount = static_cast<uint32_t>(sourceIndices.size());
		// Padded to whole elements
		indexScratch.assign((sourceIndices.size() + 1) & ~size_t{ 1 }, 0);
		for (size_t i = 0; i < sourceIndices.size(); ++i)
			indexScratch[i] = static_cast<uint16_t>(sourceIndices[i] - low);

		clusterScratch.clear();
		const uint32_t indexElements = static_cast<uint32_t>(indexScratch.size() / 2);
		a_mesh.vertexWords = static_cast<uint32_t>(vertexScratch.size());
		a_mesh.clusterCount = (source.triangleCount + kClusterTriangles - 1) / kClusterTriangles;

		a_mesh.firstVertexWord = vertices.Allocate(a_mesh.vertexWords);
		uint32_t firstElement;
		try {
			firstElement = indices.Allocate(indexElements);
		} catch (...) {
			vertices.Free(a_mesh.firstVertexWord, a_mesh.vertexWords);
			throw;
		}
		try {
			a_mesh.firstCluster = clusters.Allocate(a_mesh.clusterCount);
		} catch (...) {
			vertices.Free(a_mesh.firstVertexWord, a_mesh.vertexWords);
			indices.Free(firstElement, indexElements);
			throw;
		}
		a_mesh.firstIndex = firstElement * 2;

		for (uint32_t first = 0; first < source.triangleCount; first += kClusterTriangles) {
			const auto triangles = std::min(kClusterTriangles, source.triangleCount - first);
			auto& cluster = clusterScratch.emplace_back();
			cluster.firstIndex = a_mesh.firstIndex + first * 3;
			cluster.triangleCount = triangles;
			Bound(cluster, vertexScratch, words, std::span{ indexScratch }.subspan(size_t{ first } * 3, size_t{ triangles } * 3));
		}

		vertices.Upload(a_mesh.firstVertexWord, a_mesh.vertexWords, vertexScratch.data());
		indices.Upload(firstElement, indexElements, indexScratch.data());
		clusters.Upload(a_mesh.firstCluster, a_mesh.clusterCount, clusterScratch.data());
	}

	std::optional<uint32_t> GeometryPool::Acquire(const MeshSource& a_source)
	{
		const Key key{ a_source.key, a_source.layout };
		if (const auto known = lookup.find(key); known != lookup.end()) {
			auto& mesh = meshes[known->second];
			// The engine may have reused the address for another mesh while an old user still holds this entry
			if (mesh.source.vertices != a_source.vertices || mesh.source.indices != a_source.indices ||
				mesh.source.triangleCount != a_source.triangleCount || mesh.source.stride != a_source.stride)
				return std::nullopt;
			++mesh.users;
			return known->second;
		}
		if (!a_source.vertices || !a_source.indices || !a_source.triangleCount)
			return std::nullopt;

		Mesh mesh{ .source = a_source, .users = 1 };
		Build(mesh);
		uint32_t index = static_cast<uint32_t>(meshes.size());
		if (freeMeshes.empty()) {
			meshes.push_back(mesh);
		} else {
			index = freeMeshes.back();
			freeMeshes.pop_back();
			meshes[index] = mesh;
		}
		lookup.emplace(key, index);
		return index;
	}

	void GeometryPool::Release(uint32_t a_mesh)
	{
		auto& mesh = meshes[a_mesh];
		if (--mesh.users)
			return;
		vertices.Free(mesh.firstVertexWord, mesh.vertexWords);
		indices.Free(mesh.firstIndex / 2, (mesh.indexCount + 1) / 2);
		clusters.Free(mesh.firstCluster, mesh.clusterCount);
		lookup.erase(Key{ mesh.source.key, mesh.source.layout });
		mesh = {};
		freeMeshes.push_back(a_mesh);
	}
}
