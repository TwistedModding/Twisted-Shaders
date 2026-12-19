#include "CasterRenderer.h"

#include "Globals.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace ShadowScene
{
	namespace
	{
		constexpr uint32_t kMinElements = 1024;
		constexpr uint32_t kGroupSize = 64;
		constexpr uint32_t kUpdatesPerUpload = 8192;
		constexpr UINT kVertexSlot = 110;

		// Argument buffer layout in words. Mirrors GPUShadows/Common.hlsli
		constexpr uint32_t kDispatchWords = 4;
		constexpr uint32_t kDrawWords = 5;
		constexpr std::array<uint32_t, kDispatchWords> kEmptyDispatch{ 64, 0, 1, 0 };

		// Mirrors GPUShadows/Culling.hlsli
		struct CullConstants
		{
			CullVolume volume;
			uint32_t instanceCount;
			CasterSet set;
			uint32_t padding;
		};
		static_assert(sizeof(CullConstants) == 128);

		struct UpdateConstants
		{
			uint32_t count;
			uint32_t padding[3];
		};

		struct InstanceUpdate
		{
			Instance data;
			uint32_t index;
		};
		static_assert(sizeof(InstanceUpdate) == sizeof(Instance) + sizeof(uint32_t));

		template <class T>
		void SetConstants(ID3D11Buffer* a_buffer, const T& a_value)
		{
			auto* context = globals::d3d::context;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			DX::ThrowIfFailed(context->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			std::memcpy(mapped.pData, &a_value, sizeof(T));
			context->Unmap(a_buffer, 0);
		}

		template <size_t Inputs, size_t Outputs>
		void Bind(ID3D11ComputeShader* a_shader, const std::array<ID3D11ShaderResourceView*, Inputs>& a_inputs, const std::array<ID3D11UnorderedAccessView*, Outputs>& a_outputs)
		{
			// Outputs first: each pass reads what the one before it wrote
			auto* context = globals::d3d::context;
			context->CSSetUnorderedAccessViews(0, static_cast<UINT>(Outputs), a_outputs.data(), nullptr);
			context->CSSetShaderResources(0, static_cast<UINT>(Inputs), a_inputs.data());
			context->CSSetShader(a_shader, nullptr, 0);
		}

		void UnbindCompute()
		{
			Bind<4, 2>(nullptr, {}, {});
			ID3D11Buffer* none = nullptr;
			globals::d3d::context->CSSetConstantBuffers(0, 1, &none);
		}
	}

	bool GrowableBuffer::Reserve(uint32_t a_count)
	{
		if (a_count <= capacity)
			return false;
		const uint64_t wanted = std::max<uint64_t>(kMinElements, uint64_t{ a_count } + a_count / 4);
		const bool raw = kind == Kind::kIndices || kind == Kind::kArguments;

		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = static_cast<UINT>(std::min<uint64_t>(wanted * stride, UINT32_MAX / 16 * 16));
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS : D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = raw ? 0 : stride;
		if (kind == Kind::kDynamic) {
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		} else {
			desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		}
		if (kind == Kind::kIndices)
			desc.BindFlags |= D3D11_BIND_INDEX_BUFFER;
		if (kind == Kind::kArguments)
			desc.MiscFlags |= D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;

		srv = nullptr;
		uav = nullptr;
		buffer = nullptr;
		capacity = 0;
		auto* device = globals::d3d::device;
		DX::ThrowIfFailed(device->CreateBuffer(&desc, nullptr, buffer.put()));
		Util::SetResourceName(buffer.get(), "%s", name);
		const uint32_t elements = desc.ByteWidth / stride;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
		srvDesc.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
		srvDesc.BufferEx.NumElements = elements;
		srvDesc.BufferEx.Flags = raw ? D3D11_BUFFEREX_SRV_FLAG_RAW : 0;
		DX::ThrowIfFailed(device->CreateShaderResourceView(buffer.get(), &srvDesc, srv.put()));
		Util::SetResourceName(srv.get(), "%s SRV", name);
		if (kind != Kind::kDynamic) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Format = srvDesc.Format;
			uavDesc.Buffer.NumElements = elements;
			uavDesc.Buffer.Flags = raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(buffer.get(), &uavDesc, uav.put()));
			Util::SetResourceName(uav.get(), "%s UAV", name);
		}
		capacity = elements;
		return true;
	}

	void* GrowableBuffer::Map(uint32_t a_count)
	{
		Reserve(a_count);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		DX::ThrowIfFailed(globals::d3d::context->Map(buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		return mapped.pData;
	}

	void GrowableBuffer::Unmap()
	{
		globals::d3d::context->Unmap(buffer.get(), 0);
	}

	bool CasterRenderer::Compile()
	{
		ready = false;
		updateShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\UpdateInstancesCS.hlsl", {}, "cs_5_0")));
		cullInstancesShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\CullInstancesCS.hlsl", {}, "cs_5_0")));
		cullClustersShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\CullClustersCS.hlsl", {}, "cs_5_0")));
		buildIndicesShader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\BuildIndicesCS.hlsl", {}, "cs_5_0")));
		if (!updateShader || !cullInstancesShader || !cullClustersShader || !buildIndicesShader)
			return false;

		Util::SetResourceName(updateShader.get(), "GPUShadows::UpdateInstances CS");
		Util::SetResourceName(cullInstancesShader.get(), "GPUShadows::CullInstances CS");
		Util::SetResourceName(cullClustersShader.get(), "GPUShadows::CullClusters CS");
		Util::SetResourceName(buildIndicesShader.get(), "GPUShadows::BuildIndices CS");

		constexpr std::array kProjectionDefines{ "CASCADE", "WINDOW_CASCADE", "SPOT", "PARABOLOID" };
		static_assert(kProjectionDefines.size() == static_cast<size_t>(Projection::kTotal));
		for (size_t i = 0; i < kProjectionDefines.size(); ++i) {
			const auto projection = static_cast<Projection>(i);
			for (const bool alphaTest : { false, true }) {
				std::vector<std::pair<const char*, const char*>> defines{ { kProjectionDefines[i], "" } };
				if (alphaTest)
					defines.push_back({ "ALPHA_TEST", "" });
				auto& [vertex, pixel] = GetDrawShaders(projection, alphaTest);
				vertex.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\Caster.hlsl", defines, "vs_5_0")));
				if (!vertex)
					return false;
				Util::SetResourceName(vertex.get(), "GPUShadows::%s%s VS", kProjectionDefines[i], alphaTest ? " AlphaTest" : "");
				if (!alphaTest && (projection == Projection::kCascade || projection == Projection::kSpot))
					continue;
				pixel.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\GPUShadows\\Caster.hlsl", defines, "ps_5_0")));
				if (!pixel)
					return false;
				Util::SetResourceName(pixel.get(), "GPUShadows::%s%s PS", kProjectionDefines[i], alphaTest ? " AlphaTest" : "");
			}
		}

		if (!constants) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(CullConstants);
			desc.Usage = D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			if (FAILED(globals::d3d::device->CreateBuffer(&desc, nullptr, constants.put())))
				return false;
			Util::SetResourceName(constants.get(), "GPUShadows::Constants");
		}
		return ready = true;
	}

	void CasterRenderer::UploadInstances(std::span<const Instance> a_instances, std::span<const uint32_t> a_changed)
	{
		instanceCount = static_cast<uint32_t>(a_instances.size());
		const bool all = instances.Reserve(instanceCount);
		const uint32_t count = all ? instanceCount : static_cast<uint32_t>(a_changed.size());
		if (!count)
			return;

		auto* context = globals::d3d::context;
		for (uint32_t first = 0; first < count; first += kUpdatesPerUpload) {
			const uint32_t batch = std::min(kUpdatesPerUpload, count - first);
			auto* out = static_cast<InstanceUpdate*>(updates.Map(batch));
			for (uint32_t i = 0; i < batch; ++i) {
				const uint32_t index = all ? first + i : a_changed[first + i];
				out[i] = { a_instances[index], index };
			}
			updates.Unmap();
			SetConstants(constants.get(), UpdateConstants{ batch, {} });
			Bind<1, 1>(updateShader.get(), { updates.SRV() }, { instances.UAV() });
			auto* buffer = constants.get();
			context->CSSetConstantBuffers(0, 1, &buffer);
			context->Dispatch((batch + kGroupSize - 1) / kGroupSize, 1, 1);
		}
		UnbindCompute();
	}

	void CasterRenderer::Cull(const GeometryPool& a_pool, const ViewCasters& a_casters, const CullVolume& a_volume, CasterSet a_set)
	{
		std::memcpy(visibleBits.Map(static_cast<uint32_t>(a_casters.bits.size())), a_casters.bits.data(), a_casters.bits.size() * sizeof(uint32_t));
		visibleBits.Unmap();

		argsTemplate.assign(kEmptyDispatch.begin(), kEmptyDispatch.end());
		uint64_t firstIndex = 0;
		for (const auto count : a_casters.batchIndices) {
			argsTemplate.insert(argsTemplate.end(), { 0, 1, static_cast<uint32_t>(firstIndex), 0, 0 });
			firstIndex += count;
		}
		if (firstIndex * sizeof(uint32_t) > UINT32_MAX)
			throw std::runtime_error("too many caster triangles for one index buffer");

		indices.Reserve(static_cast<uint32_t>(firstIndex));
		visibleClusters.Reserve(a_casters.clusters);
		chunks.Reserve(a_casters.chunks);
		chunkArgs.Reserve(kDispatchWords);
		drawArgs.Reserve(static_cast<uint32_t>(argsTemplate.size()));

		auto* context = globals::d3d::context;
		const auto reset = [&](const GrowableBuffer& a_buffer, std::span<const uint32_t> a_words) {
			const D3D11_BOX range{ 0, 0, 0, static_cast<UINT>(a_words.size_bytes()), 1, 1 };
			context->UpdateSubresource(a_buffer.Get(), 0, &range, a_words.data(), 0, 0);
		};
		reset(chunkArgs, kEmptyDispatch);
		reset(drawArgs, argsTemplate);
		SetConstants(constants.get(), CullConstants{ a_volume, instanceCount, a_set, 0 });
		auto* buffer = constants.get();
		context->CSSetConstantBuffers(0, 1, &buffer);

		Bind<2, 2>(cullInstancesShader.get(), { instances.SRV(), visibleBits.SRV() }, { chunks.UAV(), chunkArgs.UAV() });
		context->Dispatch((instanceCount + kGroupSize - 1) / kGroupSize, 1, 1);

		Bind<4, 2>(cullClustersShader.get(), { instances.SRV(), a_pool.Clusters(), chunks.SRV(), chunkArgs.SRV() }, { visibleClusters.UAV(), drawArgs.UAV() });
		context->DispatchIndirect(chunkArgs.Get(), 0);

		Bind<4, 2>(buildIndicesShader.get(), { visibleClusters.SRV(), drawArgs.SRV(), a_pool.Indices(), nullptr }, { indices.UAV(), nullptr });
		context->DispatchIndirect(drawArgs.Get(), 0);
		UnbindCompute();
	}

	void CasterRenderer::SetParaboloid(float a_inverseRadius, float a_side)
	{
		*static_cast<std::array<float, 4>*>(paraboloid.Map(1)) = { a_inverseRadius, a_side };
		paraboloid.Unmap();
	}

	void CasterRenderer::BindDraw(const GeometryPool& a_pool, Projection a_projection, bool a_alphaTest)
	{
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* views[]{ instances.SRV(), a_pool.Vertices(), bones.SRV(), treeSway.SRV(), paraboloid.SRV() };
		const auto& [vertex, pixel] = GetDrawShaders(a_projection, a_alphaTest);
		context->VSSetShaderResources(kVertexSlot, static_cast<UINT>(std::size(views)), views);
		context->VSSetShader(vertex.get(), nullptr, 0);
		context->PSSetShader(pixel.get(), nullptr, 0);
		context->IASetInputLayout(nullptr);
		context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R32_UINT, 0);
	}

	void CasterRenderer::Draw(uint32_t a_batch)
	{
		globals::d3d::context->DrawIndexedInstancedIndirect(drawArgs.Get(), (kDispatchWords + a_batch * kDrawWords) * sizeof(uint32_t));
	}

	void CasterRenderer::UnbindDraw()
	{
		auto* context = globals::d3d::context;
		ID3D11ShaderResourceView* views[5]{};
		context->VSSetShaderResources(kVertexSlot, static_cast<UINT>(std::size(views)), views);
		context->IASetIndexBuffer(nullptr, DXGI_FORMAT_R32_UINT, 0);
	}

	uint64_t CasterRenderer::Bytes() const
	{
		uint64_t bytes = 0;
		for (const auto* buffer : { &bones, &treeSway, &paraboloid, &instances, &updates, &visibleBits, &chunks, &visibleClusters, &indices, &chunkArgs, &drawArgs })
			bytes += buffer->Bytes();
		return bytes;
	}
}
