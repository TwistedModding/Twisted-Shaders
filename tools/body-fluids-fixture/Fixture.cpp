#define NOMINMAX
#include <d3d11.h>
#include <wrl/client.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "BodyFluids/Contact.hlsli"
#include "../../src/Features/BodyFluidsSurface.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace
{
	constexpr UINT atlasSize = 1024;
	constexpr UINT sides = 24;
	constexpr UINT strips = 16;
	constexpr UINT indicesPerSegment = sides * strips * 6;
	constexpr UINT passes = 3;
	constexpr UINT fixtureTargets = 4;

	static_assert(BodyFluidsContact::SceneDepthRange(0, 1));
	static_assert(BodyFluidsContact::SceneDepthRange(0, 0.9999997615814209f));
	static_assert(BodyFluidsContact::SceneDepthRange(0, 0.9999979734420776f));
	static_assert(!BodyFluidsContact::SceneDepthRange(0, 0.99f));
	static_assert(!BodyFluidsContact::SceneDepthRange(0.1f, 1));

	struct Float4
	{
		float x, y, z, w;
	};

	struct FixtureData
	{
		UINT width, height, reverseZ, lightRig;
		UINT cameraRig, referenceSurface, padding[2];
	};

	struct StrandPoint
	{
		float position[3];
		float radius;
		float uv[2];
		UINT film, flags;
		float motion[3];
		float spread, along, seed, reach;
		float normal[3];
		float skinRun[2];
	};
	static_assert(sizeof(StrandPoint) == 80);

	struct StrandData
	{
		float previousShift[3];
		UINT segmentOffset;
		float halfHeight, patchOffset, resolution, padding;
		Float4 atlasShift[16];
	};
	static_assert(sizeof(StrandData) == 288);

	struct SplatData
	{
		float center[2], axis[2], radius, stretch, height;
		UINT size;
		int origin[2];
		float seed, unevenness;
		UINT merge;
		float taper;
		UINT profile, fluid;
	};
	static_assert(sizeof(SplatData) == 64);

	struct ImpactStage
	{
		float u, v, radius;
		UINT settled;
		bool baked;
		bool torso;
		bool wetJet = false;
		float spread = 1.0f;
		float run = 0.0f;
	};

	void Check(HRESULT result, const char* operation)
	{
		if (FAILED(result)) {
			std::cerr << operation << " returned 0x" << std::hex << result << '\n';
			throw std::runtime_error(operation);
		}
	}

	void Require(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message);
	}

	std::vector<char> ReadBytecode(const fs::path& path)
	{
		std::ifstream input(path, std::ios::binary);
		Require(input.good(), "Could not read fixture shader");
		return { std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
	}

	ComPtr<ID3D11Buffer> ConstantBuffer(ID3D11Device* device, UINT size)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = size;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		ComPtr<ID3D11Buffer> buffer;
		Check(device->CreateBuffer(&desc, nullptr, &buffer), "Create constant buffer");
		return buffer;
	}

	template <class T>
	ComPtr<ID3D11ShaderResourceView> MakeStructured(ID3D11Device* device, const std::vector<T>& values)
	{
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = static_cast<UINT>(values.size() * sizeof(T));
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = sizeof(T);
		D3D11_SUBRESOURCE_DATA data{ values.data() };
		ComPtr<ID3D11Buffer> buffer;
		Check(device->CreateBuffer(&desc, &data, &buffer), "Create strand buffer");
		ComPtr<ID3D11ShaderResourceView> view;
		Check(device->CreateShaderResourceView(buffer.Get(), nullptr, &view), "Create strand SRV");
		return view;
	}

	ComPtr<ID3D11Texture2D> MakeTexture(ID3D11Device* device, UINT width, UINT height,
		DXGI_FORMAT format, UINT bindings, bool staging = false)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = format;
		desc.BindFlags = bindings;
		desc.Usage = staging ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
		desc.CPUAccessFlags = staging ? D3D11_CPU_ACCESS_READ : 0;
		ComPtr<ID3D11Texture2D> texture;
		Check(device->CreateTexture2D(&desc, nullptr, &texture), "Create fixture texture");
		return texture;
	}

	struct ReadableTexture
	{
		ComPtr<ID3D11Texture2D> image;
		ComPtr<ID3D11ShaderResourceView> read;
		ComPtr<ID3D11UnorderedAccessView> write;
	};

	ReadableTexture MakeAtlas(ID3D11Device* device, DXGI_FORMAT format)
	{
		ReadableTexture result;
		result.image = MakeTexture(device, atlasSize, atlasSize, format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
		Check(device->CreateShaderResourceView(result.image.Get(), nullptr, &result.read), "Create atlas SRV");
		Check(device->CreateUnorderedAccessView(result.image.Get(), nullptr, &result.write), "Create atlas UAV");
		return result;
	}

	struct Frame
	{
		std::array<std::vector<Float4>, fixtureTargets> pixels;
		std::vector<float> depth;
		std::array<double, passes> milliseconds{};
	};

	enum class StrandPass { None, Indexed, Expanded, Transmission };

	struct Timer
	{
		ComPtr<ID3D11Query> interval;
		std::array<ComPtr<ID3D11Query>, passes + 1> markers;

		explicit Timer(ID3D11Device* device)
		{
			D3D11_QUERY_DESC desc{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			Check(device->CreateQuery(&desc, &interval), "Create disjoint query");
			desc.Query = D3D11_QUERY_TIMESTAMP;
			for (auto& marker : markers)
				Check(device->CreateQuery(&desc, &marker), "Create timestamp query");
		}

		template <class T>
		static T Read(ID3D11DeviceContext* context, ID3D11Query* query)
		{
			T result{};
			for (UINT attempt = 0; attempt < 30000; ++attempt) {
				const HRESULT status = context->GetData(query, &result, sizeof(result), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				Check(status, "Read fixture timing");
				if (status == S_OK)
					return result;
				Sleep(1);
			}
			throw std::runtime_error("Fixture timing query timed out");
		}

		std::array<double, passes> ReadTimes(ID3D11DeviceContext* context) const
		{
			const auto timing = Read<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT>(context, interval.Get());
			std::array<double, passes> results{};
			if (timing.Disjoint || timing.Frequency == 0)
				return results;
			UINT64 previous = Read<UINT64>(context, markers[0].Get());
			for (size_t i = 0; i < passes; ++i) {
				const UINT64 next = Read<UINT64>(context, markers[i + 1].Get());
				results[i] = 1000.0 * static_cast<double>(next - previous) / static_cast<double>(timing.Frequency);
				previous = next;
			}
			return results;
		}
	};

	class Fixture
	{
	public:
		Fixture(const fs::path& shaders, UINT width, UINT height, UINT light, UINT camera, UINT referenceSurface, bool hardware)
			: width_(width), height_(height), lightRig_(light), cameraRig_(camera), referenceSurface_(referenceSurface)
		{
			const D3D_FEATURE_LEVEL request = D3D_FEATURE_LEVEL_11_0;
			Check(D3D11CreateDevice(nullptr, hardware ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr,
				0, &request, 1, D3D11_SDK_VERSION, &device_, nullptr, &context_), "Create Direct3D 11 device");
			ComPtr<IDXGIDevice> dxgi;
			ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC adapterInfo{};
			Check(device_.As(&dxgi), "Get DXGI device");
			Check(dxgi->GetAdapter(&adapter), "Get fixture adapter");
			Check(adapter->GetDesc(&adapterInfo), "Read fixture adapter description");
			std::wcout << L"Direct3D adapter " << adapterInfo.Description << L'\n';
			LoadShaders(shaders);
			CreateAttachments();
			CreateStrands();
			fixtureCB_ = ConstantBuffer(device_.Get(), sizeof(FixtureData));
			strandCB_ = ConstantBuffer(device_.Get(), sizeof(StrandData));
			permutationCB_ = ConstantBuffer(device_.Get(), 16);
			const UINT flags[4]{ 1 << 15 };
			context_->UpdateSubresource(permutationCB_.Get(), 0, nullptr, flags, 0, 0);
			StrandData strand{};
			strand.halfHeight = static_cast<float>(height) * 0.5f;
			context_->UpdateSubresource(strandCB_.Get(), 0, nullptr, &strand, 0, 0);
		}

		Frame Run(bool reverse, StrandPass strands, bool reference = false, bool dry = false, bool capture = true, const SplatData* stamp = nullptr)
		{
			const FixtureData fixture{ width_, height_, reverse ? 1u : 0u, lightRig_, cameraRig_, referenceSurface_, {} };
			context_->UpdateSubresource(fixtureCB_.Get(), 0, nullptr, &fixture, 0, 0);
			ID3D11Buffer* fixtureBuffer = fixtureCB_.Get();
			context_->VSSetConstantBuffers(0, 1, &fixtureBuffer);
			context_->PSSetConstantBuffers(0, 1, &fixtureBuffer);
			ID3D11Buffer* strandBuffer = strandCB_.Get();
			context_->VSSetConstantBuffers(3, 1, &strandBuffer);
			ID3D11Buffer* permutation = permutationCB_.Get();
			context_->PSSetConstantBuffers(4, 1, &permutation);

			Timer timer(device_.Get());
			context_->Begin(timer.interval.Get());
			context_->End(timer.markers[0].Get());
			DrawAtlases(reference);
			if (stamp)
				DrawContactSplat(*stamp);
			context_->End(timer.markers[1].Get());
			BeginFrame(reverse);
			context_->VSSetShader(fullscreenVS_.Get(), nullptr, 0);
			context_->PSSetShader(reference ? referenceSkinPS_.Get() : opaquePS_.Get(), nullptr, 0);
			context_->Draw(3, 0);
			context_->End(timer.markers[2].Get());
			if (strands != StrandPass::None) {
				if (strands == StrandPass::Transmission)
					BeginTransmission(reverse);
				context_->VSSetShader(strands == StrandPass::Expanded ? expandedVS_.Get() : strandVS_.Get(), nullptr, 0);
				context_->PSSetShader(strands == StrandPass::Transmission ? opticalStrandPS_.Get() : strandPS_.Get(), nullptr, 0);
				if (surfaceTiles_) {
					DrawSurface(atlases_[surfaceAtlas_].read.Get());
				} else if (strands == StrandPass::Expanded) {
					context_->Draw(segmentCount_ * indicesPerSegment, 0);
				} else {
					context_->IASetIndexBuffer(indices_.Get(), DXGI_FORMAT_R16_UINT, 0);
					context_->DrawIndexedInstanced(indicesPerSegment, segmentCount_, 0, 0, 0);
				}
				if (strands == StrandPass::Transmission)
					ResolveTransmission(reverse);
			}
			if (reference && !dry)
				DrawReferenceComposite();
			context_->End(timer.markers[3].Get());
			context_->End(timer.interval.Get());

			context_->OMSetRenderTargets(0, nullptr, nullptr);
			Frame frame;
			if (!capture) {
				context_->Flush();
				frame.milliseconds = timer.ReadTimes(context_.Get());
				context_->ClearState();
				return frame;
			}
			for (size_t i = 0; i < targets_.size(); ++i)
				context_->CopyResource(readback_[i].Get(), targets_[i].Get());
			context_->CopyResource(depthReadback_.Get(), depthImage_.Get());
			context_->Flush();

			frame.milliseconds = timer.ReadTimes(context_.Get());
			for (size_t i = 0; i < frame.pixels.size(); ++i) {
				auto& pixels = frame.pixels[i];
				pixels.resize(static_cast<size_t>(width_) * height_);
				D3D11_MAPPED_SUBRESOURCE map{};
				Check(context_->Map(readback_[i].Get(), 0, D3D11_MAP_READ, 0, &map), "Read captured fixture image");
				for (UINT y = 0; y < height_; ++y) {
					const auto* row = reinterpret_cast<const Float4*>(static_cast<const char*>(map.pData) + y * map.RowPitch);
					std::copy_n(row, width_, pixels.begin() + static_cast<size_t>(y) * width_);
				}
				context_->Unmap(readback_[i].Get(), 0);
			}
			D3D11_MAPPED_SUBRESOURCE depthMap{};
			Check(context_->Map(depthReadback_.Get(), 0, D3D11_MAP_READ, 0, &depthMap), "Read captured fixture depth");
			frame.depth.resize(static_cast<size_t>(width_) * height_);
			for (UINT y = 0; y < height_; ++y) {
				const auto* row = reinterpret_cast<const float*>(static_cast<const char*>(depthMap.pData) + y * depthMap.RowPitch);
				std::copy_n(row, width_, frame.depth.begin() + static_cast<size_t>(y) * width_);
			}
			context_->Unmap(depthReadback_.Get(), 0);

			context_->ClearState();
			return frame;
		}

		void DrawSurface(ID3D11ShaderResourceView* atlas)
		{
			using namespace BodyFluidsSurface;
			D3D11_BUFFER_DESC desc{};
			desc.StructureByteStride = 3 * sizeof(Float4);
			desc.ByteWidth = desc.StructureByteStride * VertexCount * surfaceTiles_;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			ComPtr<ID3D11Buffer> vertices;
			ComPtr<ID3D11UnorderedAccessView> target;
			ComPtr<ID3D11ShaderResourceView> mesh;
			Check(device_->CreateBuffer(&desc, nullptr, &vertices), "Create surface vertices");
			Check(device_->CreateUnorderedAccessView(vertices.Get(), nullptr, &target), "Surface output view");
			Check(device_->CreateShaderResourceView(vertices.Get(), nullptr, &mesh), "Surface vertex view");
			ID3D11ShaderResourceView* inputs[]{ pointStream_.Get(), segmentStream_.Get(), atlas, atlas };
			context_->CSSetShader(surfaceCS_.Get(), nullptr, 0);
			context_->CSSetShaderResources(0, 4, inputs);
			context_->CSSetConstantBuffers(3, 1, strandCB_.GetAddressOf());
			context_->CSSetUnorderedAccessViews(0, 1, target.GetAddressOf(), nullptr);
			context_->Dispatch(surfaceTiles_, 1, 1);
			ID3D11UnorderedAccessView* empty = nullptr;
			context_->CSSetUnorderedAccessViews(0, 1, &empty, nullptr);
			context_->VSSetShaderResources(93, 1, mesh.GetAddressOf());
			context_->DrawInstanced(TileSide * TileSide * 6, surfaceTiles_, 0, 0);
		}

		Frame RunImpact(const ImpactStage& impact, bool optical = false, UINT drops = 1, bool join = false, float across = 0.0f, UINT surfaceAtlas = UINT_MAX)
		{
			using namespace BodyFluidsContact;
			StrandPoint point{};
			point.uv[0] = impact.u;
			point.uv[1] = impact.v;
			point.radius = impact.radius;
			point.film = 2;
			point.flags = 1 | 2 | 4 | ImpactFlag | (impact.torso ? 64 : 0) | (impact.settled << ImpactShift);
			if (impact.wetJet)
				point.flags |= WetJetFlag;
			point.spread = impact.spread;
			point.skinRun[1] = impact.run / (3.30f * std::hypot(1.0f, 0.54f));
			point.seed = 6.0f;
			point.reach = 1.0f;
			Require(drops > 0 && drops < PatchStride, "Invalid overlap fixture size");
			std::vector<StrandPoint> points(drops, point);
			std::vector<UINT> segments(drops * (1 + PatchStride));
			for (UINT i = 0; i < drops; ++i) {
				const float step = static_cast<float>(i) - 0.5f * (drops - 1);
				if (across > 0.0f) {
					points[i].uv[0] += step * across;
					points[i].position[0] = step * across * 2.86f;
					points[i].position[2] = 0.19f * points[i].position[0];
					points[i].normal[2] = -1.0f;
				} else {
					points[i].uv[1] += step * 0.047f;
				}
				segments[i] = 0x80000000u | i;
				auto* patch = segments.data() + drops + i * PatchStride;
				patch[0] = drops;
				for (UINT j = 0; j < drops; ++j)
					patch[j + 1] = j;
			}
			// UV to world metric for the fixture's inclined plate.
			constexpr float dU = 2.86f, dV = 3.30f;
			const float uu = dU * dU * (1.0f + 0.19f * 0.19f), vv = dV * dV * (1.0f + 0.54f * 0.54f);
			const float uv = -dU * dV * 0.19f * 0.54f;
			StrandData data{};
			data.halfHeight = static_cast<float>(height_) * 0.5f;
			if (surfaceAtlas < atlases_.size()) {
				surfaceAtlas_ = surfaceAtlas;
				using namespace BodyFluidsSurface;
				Grid grid{ 256, {} };
				for (UINT i = 0; i < drops; ++i) {
					const auto& p = points[i];
					auto box = BodyFluidsSurface::Footprint(p.uv[0], p.uv[1], p.skinRun[0], p.skinRun[1], p.radius * p.spread, uu, vv, uv);
					Require(grid.Add(i, 0, box, box), "Surface fixture bin overflow");
				}
				data.resolution = float(grid.resolution);
				data.segmentOffset = static_cast<UINT>(segments.size());
				Require(grid.Write(segments, MaxWords), "Surface fixture upload overflow");
				surfaceTiles_ = static_cast<UINT>(grid.tiles.size());
			}
			data.patchOffset = join ? static_cast<float>(drops) : 0.0f;
			context_->UpdateSubresource(strandCB_.Get(), 0, nullptr, &data, 0, 0);
			const auto savedPoints = std::exchange(pointStream_, MakeStructured(device_.Get(), points));
			const auto savedSegments = std::exchange(segmentStream_, MakeStructured(device_.Get(), segments));
			const auto savedCount = std::exchange(segmentCount_, drops);

			const float torso = impact.torso ? 1.0f : 0.0f;
			const float worldRadius = impact.radius * CoatWidth(point.spread, torso);
			const auto footprint = CircularFootprint(uu, vv, uv, worldRadius);
			const float peak = impact.baked ? impact.radius * CoatHeight(impact.radius, point.spread, torso) : 0.0f;
			const float reach = FilmSkirt * footprint.radius * footprint.stretch;
			const SplatData stamp{ { impact.u, impact.v }, { footprint.u, footprint.v }, footprint.radius, footprint.stretch, peak, atlasSize,
				{ static_cast<int>(std::floor((impact.u - reach) * atlasSize)), static_cast<int>(std::floor((impact.v - reach) * atlasSize)) },
				0, 0, 1, 0, 2, 0 };
			const auto pass = impact.baked ? StrandPass::None : optical ? StrandPass::Transmission : StrandPass::Indexed;
			const UINT flags[4]{ (1u << 15) | (impact.torso ? 1u << 16 : 0u) };
			context_->UpdateSubresource(permutationCB_.Get(), 0, nullptr, flags, 0, 0);
			Frame frame = Run(true, pass, false, false, true, &stamp);
			const UINT restore[4]{ 1u << 15 };
			context_->UpdateSubresource(permutationCB_.Get(), 0, nullptr, restore, 0, 0);
			pointStream_ = savedPoints;
			segmentStream_ = savedSegments;
			segmentCount_ = savedCount;
			surfaceTiles_ = 0;
			data.resolution = 0;
			data.segmentOffset = 0;
			data.patchOffset = 0;
			context_->UpdateSubresource(strandCB_.Get(), 0, nullptr, &data, 0, 0);
			return frame;
		}

		void CheckTransmissionResolve(bool reverse)
		{
			constexpr UINT count = 6;
			const std::array<Float4, count> scene{{ { .25f, .5f, .75f, .25f }, { 8, 6, 4, .5f }, { 0, 0, 0, .75f },
				{ 4, 2, .5f, .25f }, { .5f, .25f, 0, .5f }, { 3, 2, 1, .25f } }};
			const std::array<Float4, count> radiance{{ { 0, 0, 0, 1 }, { 0, 0, 0, 0 }, { .125f, .25f, .375f, .25f },
				{ 0, 0, 0, -1 }, { 0, 0, 0, 1 }, { .25f, .5f, .75f, 0 } }};
			const std::array<Float4, count> rays{{ { 1.f / count, 0, .25f, .5f }, {}, { 1.f / count, 0, .25f, .5f },
				{}, { -1.f / count, 0, .25f, .5f }, { 0, 0, .75f, .625f } }};
			const auto depth = [reverse](float value) { return reverse ? 1.f - value : value; };
			const std::array fluidDepth{ depth(.4f), depth(.4f), depth(.4f), depth(.4f), depth(.4f), depth(.4f) };
			const std::array opaqueDepth{ depth(.85f), depth(.2f), depth(.85f), depth(.85f), depth(.85f), depth(.85f) };
			const auto input = [&](DXGI_FORMAT format, const auto& values) {
				auto texture = MakeTexture(device_.Get(), count, 1, format, D3D11_BIND_SHADER_RESOURCE);
				context_->UpdateSubresource(texture.Get(), 0, nullptr, values.data(), static_cast<UINT>(sizeof(values)), 0);
				ComPtr<ID3D11ShaderResourceView> srv;
				Check(device_->CreateShaderResourceView(texture.Get(), nullptr, &srv), "Create resolve probe input");
				return srv;
			};
			constexpr auto rgba = DXGI_FORMAT_R32G32B32A32_FLOAT;
			constexpr auto rg = DXGI_FORMAT_R32G32_FLOAT;
			const std::array inputs{ input(rgba, scene), input(rgba, radiance), input(rgba, rays),
				input(DXGI_FORMAT_R32_FLOAT, fluidDepth), input(DXGI_FORMAT_R32_FLOAT, opaqueDepth) };
			auto color = MakeTexture(device_.Get(), count, 1, rgba, D3D11_BIND_UNORDERED_ACCESS);
			auto motion = MakeTexture(device_.Get(), count, 1, rg, D3D11_BIND_UNORDERED_ACCESS);
			const std::array<float, 2 * count> still{};
			context_->UpdateSubresource(color.Get(), 0, nullptr, scene.data(), sizeof(scene), 0);
			context_->UpdateSubresource(motion.Get(), 0, nullptr, still.data(), sizeof(still), 0);
			std::array<ComPtr<ID3D11UnorderedAccessView>, 2> outputs;
			Check(device_->CreateUnorderedAccessView(color.Get(), nullptr, &outputs[0]), "Create resolve probe color UAV");
			Check(device_->CreateUnorderedAccessView(motion.Get(), nullptr, &outputs[1]), "Create resolve probe motion UAV");
			auto constants = ConstantBuffer(device_.Get(), 16);
			const UINT dimensions[]{ count, 1, reverse ? 1u : 0u, 1u };
			context_->UpdateSubresource(constants.Get(), 0, nullptr, dimensions, 0, 0);
			ID3D11Buffer* cb = constants.Get();
			ID3D11ShaderResourceView* srv[]{ inputs[0].Get(), inputs[1].Get(), inputs[2].Get(), inputs[3].Get(), inputs[4].Get() };
			ID3D11UnorderedAccessView* uav[]{ outputs[0].Get(), outputs[1].Get() };
			context_->CSSetConstantBuffers(0, 1, &cb);
			context_->CSSetShaderResources(0, 5, srv);
			context_->CSSetUnorderedAccessViews(0, 2, uav, nullptr);
			context_->CSSetShader(resolveTransmissionCS_.Get(), nullptr, 0);
			context_->Dispatch(1, 1, 1);
			context_->ClearState();

			auto expected = scene;
			expected[2] = { 1.125f, .75f, .5f, scene[2].w };
			expected[4] = { scene[3].x, scene[3].y, scene[3].z, scene[4].w };
			expected[5] = { .25f, .5f, .75f, scene[5].w };
			std::array<float, 2 * count> expectedMotion{};
			expectedMotion[4] = .25f;
			expectedMotion[5] = .5f;
			expectedMotion[10] = .75f;
			expectedMotion[11] = .625f;
			const auto verify = [&](ID3D11Texture2D* texture, DXGI_FORMAT format, const auto& values) {
				auto staging = MakeTexture(device_.Get(), count, 1, format, 0, true);
				context_->CopyResource(staging.Get(), texture);
				D3D11_MAPPED_SUBRESOURCE mapped{};
				Check(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read resolve probe");
				const bool same = std::memcmp(mapped.pData, values.data(), sizeof(values)) == 0;
				context_->Unmap(staging.Get(), 0);
				Require(same, "Optical resolve failed deterministic foreground, HDR, or motion checks");
			};
			verify(color.Get(), rgba, expected);
			verify(motion.Get(), rg, expectedMotion);
		}

		void CheckJetFilm()
		{
			using namespace BodyFluidsContact;
			// A skew chart with U=(4,0), V=(2,3), stretched along world X.
			const auto stamp = StreakFootprint(16, 13, 8, 4, 2, 0.1f, 0.3f);
			const float width = FilmSkirt * stamp.radius;
			Require(std::abs(width * width * stamp.stretch * 12 - 0.03f) < 1e-6f, "Skew chart changed the contact area");

			constexpr UINT mid = atlasSize / 2;
			auto atlas = MakeAtlas(device_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
			std::vector<Float4> chart(atlasSize * atlasSize);
			for (UINT y = 0; y < atlasSize; ++y)
				for (UINT x = 0; x < atlasSize; ++x)
					chart[y * atlasSize + x] = { x * 0.04f, y * 0.04f, x < mid ? 0.0f : 2.0f, 1 };
			context_->UpdateSubresource(atlas.image.Get(), 0, nullptr, chart.data(), atlasSize * sizeof(Float4), 0);
			context_->CSSetShaderResources(0, 1, atlas.read.GetAddressOf());
			const SplatData trace{ { 0.5f - 2.0f / atlasSize, 0.5f }, { 0, 1 }, 6 / (FilmSkirt * atlasSize), 3, 0.014f,
				atlasSize, {}, 0, 0, 0, 0, JetProfile, 0 };
			DrawContactSplat(trace);
			context_->ClearState();
			auto staging = MakeTexture(device_.Get(), atlasSize, atlasSize, DXGI_FORMAT_R32_FLOAT, 0, true);
			context_->CopyResource(staging.Get(), film_.image.Get());
			D3D11_MAPPED_SUBRESOURCE map{};
			Check(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map), "Read jet film");
			double sum = 0.0;
			for (UINT y = 0; y < atlasSize; ++y) {
				const auto* row = reinterpret_cast<const float*>(static_cast<const char*>(map.pData) + y * map.RowPitch);
				for (UINT x = 0; x < atlasSize; ++x) {
					Require(x < mid || row[x] == 0.0f, "Jet film crossed a disconnected chart");
					sum += row[x];
				}
			}
			context_->Unmap(staging.Get(), 0);
			Require(std::abs(sum - 3.14159265 * 6 * 18 * JetMean * trace.height) < 1e-4, "Clipped film lost volume");
			std::cout << "Jet film metric, seam and volume checks passed\n";
		}

		void CheckMotionProbe(const fs::path& shaders, bool measure)
		{
			const auto bytecode = ReadBytecode(shaders / "MotionProbe.dxbc");
			ComPtr<ID3D11ComputeShader> probe;
			Check(device_->CreateComputeShader(bytecode.data(), bytecode.size(), nullptr, &probe), "Create survey compute shader");
			const auto current = MakeAtlas(device_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
			const auto previous = MakeAtlas(device_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
			const float clear[4]{};
			context_->ClearUnorderedAccessViewFloat(current.write.Get(), clear);
			context_->ClearUnorderedAccessViewFloat(previous.write.Get(), clear);
			constexpr UINT side = 32, origin = 496, slots = 256, count = 2 * slots;
			constexpr Float4 shift{ 8, -4, 2, 0 }, velocity{ 50, 15, 10, 0 };
			constexpr float seconds = 0.02f;
			std::array<Float4, side * side> after{}, before{};
			for (UINT y = 0; y < side; ++y) {
				for (UINT x = 0; x < side; ++x) {
					const float s = (static_cast<float>(x) - 16.0f) * 0.08f;
					const float t = (static_cast<float>(y) - 16.0f) * 0.08f;
					const bool curved = y >= 16;
					const float z = curved ? 0.125f * s * s : y < 6 && x > 20 ? -0.08f * (x - 20) : 0.0f;
					const size_t i = y * side + x;
					after[i] = { s, t, z, 1 };
					const float dt = curved ? seconds : 0.0f;
					before[i] = { s - shift.x - dt * velocity.x, t - shift.y - dt * velocity.y, z - shift.z - dt * velocity.z,
						x < 4 && y < 4 ? 0.0f : 1.0f };
				}
			}
			const D3D11_BOX patch{ origin, origin, 0, origin + side, origin + side, 1 };
			context_->UpdateSubresource(current.image.Get(), 0, &patch, after.data(), side * sizeof(Float4), 0);
			context_->UpdateSubresource(previous.image.Get(), 0, &patch, before.data(), side * sizeof(Float4), 0);
			std::vector<std::array<UINT, 32>> records(count);
			for (auto& record : records)
				record.fill(UINT_MAX);
			for (UINT i = 0; i < slots; ++i) {
				const UINT x = origin + (i == 2 ? 2 : i < 2 ? 16 : 5 + i % 21);
				const UINT y = origin + (i == 0 ? 8 : i == 1 ? 24 : i == 2 ? 2 : 5 + i / 16);
				records[slots + i][0] = y * atlasSize + x;
				records[slots + i][11] = std::bit_cast<UINT>((static_cast<float>(x) + 0.5f) / atlasSize);
				records[slots + i][12] = std::bit_cast<UINT>((static_cast<float>(y) + 0.5f) / atlasSize);
				records[slots + i][16] = std::bit_cast<UINT>(0.4f);
			}
			// Two beads above the same level spot. Only the wider one reaches the drop.
			for (UINT i : { 3u, 4u }) {
				auto& record = records[slots + i];
				record[0] = (origin + 3) * atlasSize + origin + 18;
				record[11] = std::bit_cast<UINT>((origin + 18.5f) / atlasSize);
				record[12] = std::bit_cast<UINT>((origin + 3.5f) / atlasSize);
				record[16] = std::bit_cast<UINT>(i == 3 ? 0.48f : 0.12f);
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = count * sizeof(records.front());
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			const D3D11_SUBRESOURCE_DATA initial{ records.data() };
			ComPtr<ID3D11Buffer> output;
			Check(device_->CreateBuffer(&desc, &initial, &output), "Create survey output");
			D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_R32_TYPELESS;
			view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			view.Buffer.NumElements = desc.ByteWidth / sizeof(UINT);
			view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			ComPtr<ID3D11UnorderedAccessView> uav;
			Check(device_->CreateUnorderedAccessView(output.Get(), &view, &uav), "Create survey UAV");
			auto constants = ConstantBuffer(device_.Get(), 80);
			std::array<UINT, 20> fields{};
			fields[3] = count;
			fields[16] = std::bit_cast<UINT>(shift.x);
			fields[17] = std::bit_cast<UINT>(shift.y);
			fields[18] = std::bit_cast<UINT>(shift.z);
			fields[19] = std::bit_cast<UINT>(seconds);
			context_->UpdateSubresource(constants.Get(), 0, nullptr, fields.data(), 0, 0);
			ID3D11Buffer* buffer = constants.Get();
			ID3D11ShaderResourceView* inputs[]{ current.read.Get(), nullptr, nullptr, nullptr, previous.read.Get() };
			ID3D11UnorderedAccessView* writable = uav.Get();
			context_->CSSetShaderResources(0, 5, inputs);
			context_->CSSetConstantBuffers(0, 1, &buffer);
			context_->CSSetUnorderedAccessViews(0, 1, &writable, nullptr);
			if (!measure) {
				const auto search = ReadBytecode(shaders / "Landing.dxbc");
				ComPtr<ID3D11ComputeShader> landing;
				Check(device_->CreateComputeShader(search.data(), search.size(), nullptr, &landing), "Create landing shader");
				// Flight records on the flat half of the patch. The last texel center is at x = 1.20.
				using Flight = std::array<Float4, 4>;
				const std::vector<Flight> paths{
					{ Float4{ 1.44f, -0.64f, 1, 0 }, Float4{ 0, 0, -10, 0.13f } },
					{ Float4{ 0.039f, -0.601f, 1, 0 }, Float4{ 0, 0, -10, 0.03f } },
					{ Float4{ 0, -0.64f, -1, 0 }, Float4{ 0, 0, -10, 0.13f }, {}, Float4{ 0, -0.64f, 1, 0.02f } },
					{ Float4{ 0, -0.64f, -1, 0 }, Float4{ 0, 0, 10, 0.13f } },
					{ Float4{ 1.44f, -0.64f, 1, 0 }, Float4{ 0, 0, -10, 0.30f } }
				};
				auto flights = MakeStructured(device_.Get(), paths);
				auto viewFlights = flights.Get();
				std::array<Float4, 5> bounds{ Float4{ -2, -2, -2, std::bit_cast<float>(static_cast<UINT>(paths.size())) },
					Float4{ 2, 2, 2, 0.2f }, Float4{ 0, 0, 0, 0.5f } };
				context_->UpdateSubresource(constants.Get(), 0, nullptr, bounds.data(), 0, 0);
				context_->CSSetShaderResources(1, 1, &viewFlights);
				context_->CSSetShader(landing.Get(), nullptr, 0);
				context_->Dispatch(atlasSize / 8, atlasSize / 8, 1);
				context_->UpdateSubresource(constants.Get(), 0, nullptr, fields.data(), 0, 0);
			}
			context_->CSSetShader(probe.Get(), nullptr, 0);
			const auto dispatch = [&] { context_->Dispatch(count / 64, 1, 1); };
			if (measure) {
				constexpr int batchSize = 64;
				std::array<double, 31> samples{};
				Timer timer(device_.Get());
				for (int i = -5; i < static_cast<int>(samples.size()); ++i) {
					context_->Begin(timer.interval.Get());
					context_->End(timer.markers[0].Get());
					for (int repeat = 0; repeat < batchSize; ++repeat)
						dispatch();
					for (size_t marker = 1; marker < timer.markers.size(); ++marker)
						context_->End(timer.markers[marker].Get());
					context_->End(timer.interval.Get());
					context_->Flush();
					const auto elapsed = timer.ReadTimes(context_.Get())[0] / batchSize;
					if (i >= 0)
						samples[i] = elapsed;
				}
				std::ranges::sort(samples);
				std::cout << "256 contact surveys median/p90 milliseconds " << samples[15] << '/' << samples[27] << '\n';
			} else
				dispatch();
			context_->ClearState();
			desc.Usage = D3D11_USAGE_STAGING;
			desc.BindFlags = desc.MiscFlags = 0;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			ComPtr<ID3D11Buffer> staging;
			Check(device_->CreateBuffer(&desc, nullptr, &staging), "Create survey staging buffer");
			context_->CopyResource(staging.Get(), output.Get());
			D3D11_MAPPED_SUBRESOURCE map{};
			Check(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map), "Read surveyed contacts");
			std::memcpy(records.data(), map.pData, desc.ByteWidth);
			context_->Unmap(staging.Get(), 0);
			if (!measure) {
				Require(records[0][0] == UINT_MAX && records[4][0] != UINT_MAX, "Strand radius did not control contact at the edge");
				Require(records[1][0] != UINT_MAX, "Thin flight slipped through a texel corner");
				Require((records[2][0] >> 24) == 12, "Missed the swept crossing at 10 ms");
				Require(records[3][0] == UINT_MAX && records[3][1] != UINT_MAX, "Inside flight did not register an exit");
				std::cout << "Landing radius, coarse texel, swept contact and exit checks passed\n";
			}
			const auto value = [&](UINT row, UINT word) { return std::bit_cast<float>(records[slots + row][word]); };
			Require(records[slots][28] == 1 && std::abs(value(0, 25)) < 1e-4f && std::abs(value(0, 18)) < 1e-4f,
				"Camera motion leaked into stationary contact, or the planar curvature was nonzero");
			Require(records[slots + 1][28] == 1 && std::abs(value(1, 25) - velocity.x) < 1e-4f &&
				std::abs(value(1, 26) - velocity.y) < 1e-4f && std::abs(value(1, 27) - velocity.z) < 1e-4f &&
				std::abs(value(1, 18) + 20.48f) < 0.03f && std::abs(value(1, 21)) < 1e-4f,
				"Curved contact velocity or normal derivative was wrong");
			Require(records[slots + 2][28] == 0, "An uncovered previous atlas sample was used");
			Require(value(3, 29) > 0.20f && std::abs(value(4, 29)) < 1e-5f && std::abs(value(0, 29)) < 1e-5f,
				"Only a bead reaching the ledge should feel the downhill slope");
			std::cout << "Contact probe: camera-only, moving curved patch, and missing previous geometry passed\n";
		}

	private:
		void LoadShaders(const fs::path& path)
		{
			const auto atlas = ReadBytecode(path / "MakeAtlases.dxbc");
			Check(device_->CreateComputeShader(atlas.data(), atlas.size(), nullptr, &atlasCS_), "Create atlas compute shader");
			const auto surface = ReadBytecode(path / "Surface.dxbc");
			Check(device_->CreateComputeShader(surface.data(), surface.size(), nullptr, &surfaceCS_), "Create surface compute shader");
			const auto splat = ReadBytecode(path / "ContactSplat.dxbc");
			Check(device_->CreateComputeShader(splat.data(), splat.size(), nullptr, &splatCS_), "Create contact splat compute shader");
			const auto fullscreen = ReadBytecode(path / "FullscreenVS.dxbc");
			Check(device_->CreateVertexShader(fullscreen.data(), fullscreen.size(), nullptr, &fullscreenVS_), "Create fixture fullscreen shader");
			const auto opaque = ReadBytecode(path / "OpaquePS.dxbc");
			Check(device_->CreatePixelShader(opaque.data(), opaque.size(), nullptr, &opaquePS_), "Create fixture opaque shader");
			const auto referenceFilm = ReadBytecode(path / "MakeReferenceFilm.dxbc");
			Check(device_->CreateComputeShader(referenceFilm.data(), referenceFilm.size(), nullptr, &referenceFilmCS_), "Create reference film shader");
			const auto referenceSkin = ReadBytecode(path / "ReferenceSkinPS.dxbc");
			Check(device_->CreatePixelShader(referenceSkin.data(), referenceSkin.size(), nullptr, &referenceSkinPS_), "Create reference substrate shader");
			const auto referenceWet = ReadBytecode(path / "ReferenceWetPS.dxbc");
			Check(device_->CreatePixelShader(referenceWet.data(), referenceWet.size(), nullptr, &referenceWetPS_), "Create reference composite shader");
			const auto knot = ReadBytecode(path / "StrandVS.dxbc");
			Check(device_->CreateVertexShader(knot.data(), knot.size(), nullptr, &strandVS_), "Create fixture strand vertex shader");
			const auto expanded = ReadBytecode(path / "ExpandedVS.dxbc");
			Check(device_->CreateVertexShader(expanded.data(), expanded.size(), nullptr, &expandedVS_), "Create fixture expanded vertex shader");
			const auto strand = ReadBytecode(path / "StrandPS.dxbc");
			Check(device_->CreatePixelShader(strand.data(), strand.size(), nullptr, &strandPS_), "Create fixture strand pixel shader");
			const auto opticalStrand = ReadBytecode(path / "OpticalStrandPS.dxbc");
			Check(device_->CreatePixelShader(opticalStrand.data(), opticalStrand.size(), nullptr, &opticalStrandPS_), "Create optical strand shader");
			const auto resolve = ReadBytecode(path / "ResolveTransmission.dxbc");
			Check(device_->CreateComputeShader(resolve.data(), resolve.size(), nullptr, &resolveTransmissionCS_), "Create transmission resolve shader");
		}

		void CreateAttachments()
		{
			for (auto& atlas : atlases_)
				atlas = MakeAtlas(device_.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT);
			film_ = MakeAtlas(device_.Get(), DXGI_FORMAT_R32_FLOAT);
			for (size_t i = 0; i < targets_.size(); ++i) {
				UINT bindings = D3D11_BIND_RENDER_TARGET;
				if (i == 0)
					bindings |= D3D11_BIND_UNORDERED_ACCESS;
				targets_[i] = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32G32B32A32_FLOAT, bindings);
				readback_[i] = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, true);
				Check(device_->CreateRenderTargetView(targets_[i].Get(), nullptr, &targetViews_[i]), "Create fixture render view");
			}
			depthImage_ = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
			depthReadback_ = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32_TYPELESS, 0, true);
			D3D11_DEPTH_STENCIL_VIEW_DESC view{};
			view.Format = DXGI_FORMAT_D32_FLOAT;
			view.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			Check(device_->CreateDepthStencilView(depthImage_.Get(), &view, &depth_), "Create fixture scene depth");
			for (UINT i = 0; i < 2; ++i) {
				D3D11_DEPTH_STENCIL_DESC desc{};
				desc.DepthEnable = true;
				desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				desc.DepthFunc = i == 0 ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_GREATER_EQUAL;
				Check(device_->CreateDepthStencilState(&desc, &depthStates_[i]), "Create forward/reverse depth state");
			}

			D3D11_RASTERIZER_DESC raster{};
			raster.FillMode = D3D11_FILL_SOLID;
			raster.CullMode = D3D11_CULL_NONE;
			raster.DepthClipEnable = true;
			Check(device_->CreateRasterizerState(&raster, &raster_), "Create fixture rasterizer");

			D3D11_SAMPLER_DESC sampler{};
			sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sampler.MaxLOD = D3D11_FLOAT32_MAX;
			Check(device_->CreateSamplerState(&sampler, &sampler_), "Create fixture sampler");

			const std::array<Float4, 2> material{{ { 0, 0, 0, 0 }, { 0, 0, 0.14f, 1 } }};
			D3D11_TEXTURE2D_DESC texture{};
			texture.Width = texture.Height = texture.MipLevels = texture.SampleDesc.Count = 1;
			texture.ArraySize = static_cast<UINT>(material.size());
			texture.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			texture.Usage = D3D11_USAGE_IMMUTABLE;
			texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			const std::array<D3D11_SUBRESOURCE_DATA, 2> initial{{
				{ &material[0], sizeof(Float4), 0 }, { &material[1], sizeof(Float4), 0 }
			}};
			ComPtr<ID3D11Texture2D> tex;
			Check(device_->CreateTexture2D(&texture, initial.data(), &tex), "Create fixture material");
			Check(device_->CreateShaderResourceView(tex.Get(), nullptr, &material_), "Create fixture material SRV");
		}

		void CreateTransmissionAttachments()
		{
			for (size_t i = 0; i < opticalTargets_.size(); ++i) {
				opticalTargets_[i] = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R16G16B16A16_FLOAT,
					D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
				Check(device_->CreateRenderTargetView(opticalTargets_[i].Get(), nullptr, &opticalViews_[i]), "Create optical render target");
				Check(device_->CreateShaderResourceView(opticalTargets_[i].Get(), nullptr, &opticalSRVs_[i]), "Create optical resource view");
			}
			opticalDepthImage_ = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
			D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
			depthView.Format = DXGI_FORMAT_D32_FLOAT;
			depthView.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			Check(device_->CreateDepthStencilView(opticalDepthImage_.Get(), &depthView, &opticalDepth_), "Create fixture optical depth");
			D3D11_SHADER_RESOURCE_VIEW_DESC readDepth{};
			readDepth.Format = DXGI_FORMAT_R32_FLOAT;
			readDepth.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			readDepth.Texture2D.MipLevels = 1;
			Check(device_->CreateShaderResourceView(opticalDepthImage_.Get(), &readDepth, &opticalDepthSRV_), "Create fixture optical depth SRV");
			Check(device_->CreateShaderResourceView(depthImage_.Get(), &readDepth, &opaqueDepthSRV_), "Create fixture opaque depth SRV");
			Check(device_->CreateUnorderedAccessView(targets_[0].Get(), nullptr, &colorUAV_), "Create fixture composite UAV");
			opticalCB_ = ConstantBuffer(device_.Get(), 16);
		}

		void CreateStrands()
		{
			constexpr UINT onSkin = 1, first = 2, last = 4, hanging = 32, torso = 64;
			std::vector<StrandPoint> points;
			std::vector<UINT> segments;
			for (UINT patch = 0; patch < 3; ++patch) {
				for (UINT i = 0; i < 6; ++i) {
					StrandPoint point{};
					point.uv[0] = 0.38f + 0.029f * std::sin(static_cast<float>(i));
					point.uv[1] = 0.20f + 0.105f * static_cast<float>(i);
					point.film = patch;
					point.flags = onSkin | (patch == 2 ? torso : 0) | (i == 0 ? first : 0) | (i == 5 ? last : 0);
					// Put a settled jet cap across the sphere's atlas boundary.
					if (patch == 0) {
						point.flags |= BodyFluidsContact::WetJetFlag | BodyFluidsContact::ImpactMask;
						if (i == 2)
							point.flags |= 140u << BodyFluidsContact::DrawShift;
						point.uv[0] = 0.82f + 0.09f * std::sin(static_cast<float>(i));
					}
					point.radius = 0.10f + 0.009f * static_cast<float>(i);
					point.spread = 1.15f;
					point.along = 0.35f * static_cast<float>(i);
					point.seed = static_cast<float>(patch + 4);
					point.reach = 1.4f;
					if (i != 5)
						segments.push_back(static_cast<UINT>(points.size()));
					points.push_back(point);
				}
			}
			for (UINT line = 0; line < 2; ++line) {
				for (UINT i = 0; i <= 8; ++i) {
					StrandPoint point{};
					point.position[0] = -4.70f + 1.175f * static_cast<float>(i);
					point.position[1] = line == 0 ? -0.94f : 0.94f;
					point.position[2] = line == 0 ? 2.8f : 7.1f;
					point.flags = (i == 0 ? first : 0) | (i == 8 ? last : 0);
					if (line == 0)
						point.flags |= hanging;
					point.radius = 0.090f;
					point.spread = 1.0f;
					point.along = 1.175f * static_cast<float>(i);
					point.seed = 0.2f;
					point.reach = 1.3f;
					if (i != 8)
						segments.push_back(static_cast<UINT>(points.size()));
					points.push_back(point);
				}
			}
			pointStream_ = MakeStructured(device_.Get(), points);
			segmentStream_ = MakeStructured(device_.Get(), segments);
			segmentCount_ = static_cast<UINT>(segments.size());
			std::array<uint16_t, indicesPerSegment> grid{};
			auto next = grid.begin();
			for (UINT ring = 0; ring < strips; ++ring) {
				for (UINT side = 0; side < sides; ++side) {
					const auto top = static_cast<uint16_t>(ring * (sides + 1) + side);
					const auto bottom = static_cast<uint16_t>(top + sides + 1);
					const uint16_t quad[]{ top, bottom, static_cast<uint16_t>(top + 1),
						static_cast<uint16_t>(top + 1), bottom, static_cast<uint16_t>(bottom + 1) };
					next = std::ranges::copy(quad, next).out;
				}
			}
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = sizeof(grid);
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
			const D3D11_SUBRESOURCE_DATA initial{ grid.data(), 0, 0 };
			Check(device_->CreateBuffer(&desc, &initial, &indices_), "Create fixture grid index buffer");
		}

		void DrawAtlases(bool reference)
		{
			std::array<ID3D11UnorderedAccessView*, 4> writes{
				atlases_[0].write.Get(), atlases_[1].write.Get(), atlases_[2].write.Get(), film_.write.Get()
			};
			context_->CSSetUnorderedAccessViews(0, static_cast<UINT>(writes.size()), writes.data(), nullptr);
			context_->CSSetShader(reference ? referenceFilmCS_.Get() : atlasCS_.Get(), nullptr, 0);
			context_->Dispatch(atlasSize / 8, atlasSize / 8, 1);
			writes.fill(nullptr);
			context_->CSSetUnorderedAccessViews(0, static_cast<UINT>(writes.size()), writes.data(), nullptr);
		}

		void DrawContactSplat(const SplatData& stamp)
		{
			const float clean[4]{};
			context_->ClearUnorderedAccessViewFloat(film_.write.Get(), clean);
			if (stamp.height <= 0.0f)
				return;
			auto constants = ConstantBuffer(device_.Get(), sizeof(stamp));
			context_->UpdateSubresource(constants.Get(), 0, nullptr, &stamp, 0, 0);
			ID3D11Buffer* buffer = constants.Get();
			ID3D11UnorderedAccessView* map = film_.write.Get();
			context_->CSSetConstantBuffers(0, 1, &buffer);
			context_->CSSetUnorderedAccessViews(0, 1, &map, nullptr);
			context_->CSSetShader(splatCS_.Get(), nullptr, 0);
			const UINT extent = static_cast<UINT>(std::ceil(2.0f * BodyFluidsContact::FilmSkirt * stamp.radius * stamp.stretch * atlasSize)) + 1;
			const UINT groups = stamp.profile == BodyFluidsContact::JetProfile ? 1 : (extent + 7) / 8;
			context_->Dispatch(groups, groups, 1);
			map = nullptr;
			context_->CSSetUnorderedAccessViews(0, 1, &map, nullptr);
		}

		void CopyOpaqueColor()
		{
			if (!opaqueReference_) {
				opaqueReference_ = MakeTexture(device_.Get(), width_, height_, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE);
				Check(device_->CreateShaderResourceView(opaqueReference_.Get(), nullptr, &opaqueReferenceView_), "Create opaque color snapshot view");
			}
			context_->OMSetRenderTargets(0, nullptr, nullptr);
			context_->CopyResource(opaqueReference_.Get(), targets_[0].Get());
		}

		void BeginTransmission(bool reverse)
		{
			if (!opticalDepth_)
				CreateTransmissionAttachments();
			const float empty[4]{ 0, 0, 0, -1 };
			context_->ClearRenderTargetView(opticalViews_[0].Get(), empty);
			context_->ClearDepthStencilView(opticalDepth_.Get(), D3D11_CLEAR_DEPTH, reverse ? 0.0f : 1.0f, 0);
			ID3D11RenderTargetView* targets[]{ opticalViews_[0].Get(), opticalViews_[1].Get() };
			context_->OMSetRenderTargets(2, targets, opticalDepth_.Get());
		}

		void ResolveTransmission(bool reverse)
		{
			CopyOpaqueColor();
			const UINT dimensions[]{ width_, height_, reverse ? 1u : 0u, 0u };
			context_->UpdateSubresource(opticalCB_.Get(), 0, nullptr, dimensions, 0, 0);
			ID3D11Buffer* constants = opticalCB_.Get();
			context_->CSSetConstantBuffers(0, 1, &constants);
			ID3D11ShaderResourceView* inputs[]{ opaqueReferenceView_.Get(), opticalSRVs_[0].Get(), opticalSRVs_[1].Get(), opticalDepthSRV_.Get(), opaqueDepthSRV_.Get() };
			context_->CSSetShaderResources(0, 5, inputs);
			ID3D11UnorderedAccessView* output = colorUAV_.Get();
			context_->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context_->CSSetShader(resolveTransmissionCS_.Get(), nullptr, 0);
			context_->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
			output = nullptr;
			context_->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			std::fill_n(inputs, 5, nullptr);
			context_->CSSetShaderResources(0, 5, inputs);
		}

		void DrawReferenceComposite()
		{
			CopyOpaqueColor();
			const auto targets = RenderTargets();
			context_->OMSetRenderTargets(fixtureTargets, targets.data(), nullptr);
			ID3D11ShaderResourceView* opaque = opaqueReferenceView_.Get();
			context_->PSSetShaderResources(5, 1, &opaque);
			context_->PSSetShader(referenceWetPS_.Get(), nullptr, 0);
			context_->Draw(3, 0);
			opaque = nullptr;
			context_->PSSetShaderResources(5, 1, &opaque);
		}

		std::array<ID3D11RenderTargetView*, fixtureTargets> RenderTargets() const
		{
			std::array<ID3D11RenderTargetView*, fixtureTargets> result{};
			std::ranges::transform(targetViews_, result.begin(), [](const auto& view) { return view.Get(); });
			return result;
		}

		void BeginFrame(bool reverse)
		{
			ID3D11ShaderResourceView* height = film_.read.Get();
			ID3D11ShaderResourceView* material = material_.Get();
			ID3D11SamplerState* sampler = sampler_.Get();
			context_->PSSetShaderResources(104, 1, &height);
			context_->PSSetShaderResources(108, 1, &material);
			context_->PSSetSamplers(0, 1, &sampler);
			std::array<ID3D11ShaderResourceView*, 5> inputs{
				pointStream_.Get(), segmentStream_.Get(), atlases_[0].read.Get(), atlases_[1].read.Get(), atlases_[2].read.Get()
			};
			context_->VSSetShaderResources(94, static_cast<UINT>(inputs.size()), inputs.data());
			context_->VSSetShaderResources(112, 3, inputs.data() + 2);
			const auto targets = RenderTargets();
			const float clear[4]{};
			for (auto* target : targets)
				context_->ClearRenderTargetView(target, clear);
			context_->ClearDepthStencilView(depth_.Get(), D3D11_CLEAR_DEPTH, reverse ? 0.0f : 1.0f, 0);
			context_->OMSetRenderTargets(fixtureTargets, targets.data(), depth_.Get());
			context_->OMSetDepthStencilState(depthStates_[reverse ? 1 : 0].Get(), 0);
			const D3D11_VIEWPORT viewport{ 0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1 };
			context_->RSSetViewports(1, &viewport);
			context_->RSSetState(raster_.Get());
			context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		}

		UINT surfaceTiles_ = 0, surfaceAtlas_ = 0;
		UINT width_, height_, lightRig_, cameraRig_, referenceSurface_, segmentCount_ = 0;
		ComPtr<ID3D11Device> device_;
		ComPtr<ID3D11DeviceContext> context_;
		ComPtr<ID3D11ComputeShader> surfaceCS_, atlasCS_, referenceFilmCS_, resolveTransmissionCS_, splatCS_;
		ComPtr<ID3D11VertexShader> fullscreenVS_, strandVS_, expandedVS_;
		ComPtr<ID3D11PixelShader> opaquePS_, strandPS_, referenceSkinPS_, referenceWetPS_, opticalStrandPS_;
		ComPtr<ID3D11RasterizerState> raster_;
		ComPtr<ID3D11SamplerState> sampler_;
		ComPtr<ID3D11DepthStencilView> depth_;
		ComPtr<ID3D11Texture2D> depthImage_, depthReadback_;
		ComPtr<ID3D11Texture2D> opaqueReference_;
		ComPtr<ID3D11ShaderResourceView> opaqueReferenceView_;
		std::array<ComPtr<ID3D11Texture2D>, 2> opticalTargets_;
		std::array<ComPtr<ID3D11RenderTargetView>, 2> opticalViews_;
		std::array<ComPtr<ID3D11ShaderResourceView>, 2> opticalSRVs_;
		ComPtr<ID3D11Texture2D> opticalDepthImage_;
		ComPtr<ID3D11DepthStencilView> opticalDepth_;
		ComPtr<ID3D11ShaderResourceView> opticalDepthSRV_, opaqueDepthSRV_;
		ComPtr<ID3D11UnorderedAccessView> colorUAV_;
		ComPtr<ID3D11Buffer> opticalCB_;
		std::array<ComPtr<ID3D11DepthStencilState>, 2> depthStates_;
		std::array<ComPtr<ID3D11Texture2D>, fixtureTargets> targets_, readback_;
		std::array<ComPtr<ID3D11RenderTargetView>, fixtureTargets> targetViews_;
		std::array<ReadableTexture, 3> atlases_;
		ReadableTexture film_;
		ComPtr<ID3D11ShaderResourceView> pointStream_, segmentStream_, material_;
		ComPtr<ID3D11Buffer> fixtureCB_, strandCB_, permutationCB_, indices_;
	};

	unsigned char DisplayByte(float value, bool scene)
	{
		value = std::max(value, 0.0f);
		if (scene)
			value /= 1.0f + value;
		if (scene)
			value = value <= 0.0031308f ? 12.92f * value : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
		return static_cast<unsigned char>(std::clamp(value * 255.0f + 0.5f, 0.0f, 255.0f));
	}

	void Capture(const fs::path& path, const Frame& frame, UINT width, UINT height, UINT mode)
	{
		std::ofstream output(path, std::ios::binary);
		Require(output.good(), "Could not create fixture image");
		output << "P6\n" << width << ' ' << height << "\n255\n";
		for (size_t i = 0; i < frame.pixels[0].size(); ++i) {
			const auto& water = frame.pixels[2][i];
			const auto& optics = frame.pixels[3][i];
			auto rgb = mode == 0 ? frame.pixels[0][i] : water;
			if (mode == 1) {
				rgb = frame.pixels[1][i];
				rgb = { rgb.x * 0.5f + 0.5f, rgb.y * 0.5f + 0.5f, rgb.z * 0.5f + 0.5f, 0 };
			} else if (mode == 2)
				rgb.x *= 7.0f;
			else if (mode == 3)
				rgb = { frame.depth[i], frame.depth[i], frame.depth[i], 0 };
			else if (mode >= 4) {
				const std::array values{ water.x * 12.0f, optics.x, water.z * 5.0f, optics.w,
					1.0f - (optics.y - 3.5f) * 0.75f, 1.0f - (optics.z - 3.5f) * 0.75f,
					(optics.y - optics.z) * 12.0f, frame.pixels[1][i].w };
				const float value = values.at(mode - 4);
				rgb = { value, value, value, 0 };
			}
			const std::array bytes{ DisplayByte(rgb.x, mode == 0 || mode == 6), DisplayByte(rgb.y, mode == 0 || mode == 6), DisplayByte(rgb.z, mode == 0 || mode == 6) };
			output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
		}
		Require(output.good(), "Fixture image write failed");
	}

	void CaptureTarget(const fs::path& path, const std::vector<Float4>& samples)
	{
		std::ofstream output(path, std::ios::binary);
		output.write(reinterpret_cast<const char*>(samples.data()), samples.size() * sizeof(Float4));
		Require(output.good(), "Fixture raw target write failed");
	}

	void CaptureReference(const fs::path& path, const Frame& wet, UINT width, UINT height)
	{
		const std::array names{ "color", "normals", "channels", "device-depth", "thickness", "opacity", "specular", "geometry",
			"opaque-depth", "surface-depth", "relief", "roughness" };
		for (UINT i = 0; i < names.size(); ++i)
			Capture(path / (std::string("reference-") + names[i] + ".ppm"), wet, width, height, i);
		for (UINT i = 0; i < fixtureTargets; ++i)
			CaptureTarget(path / ("reference-target" + std::to_string(i) + ".rgba32f"), wet.pixels[i]);
	}

	void Validate(const Frame& fwd, const Frame& rev, const Frame& scene, UINT width, UINT height, UINT camera)
	{
		std::array<UINT, 3> attached{};
		float sphereExtent = 0.0f;
		UINT visibleCrossings = 0, occludedCrossings = 0, depthDifferences = 0, interiorDifferences = 0, depthValueDifferences = 0, nonfinitePixels = 0;
		const float zoom = camera == 0 ? 1.0f : 1.18f;
		const float centerX = camera == 0 ? 0.0f : 0.3f;
		const float centerY = camera == 0 ? 0.0f : 0.2f;
		for (size_t i = 0; i < fwd.pixels[0].size(); ++i) {
			const auto& p = rev.pixels[2][i];
			for (size_t target = 0; target < rev.pixels.size(); ++target) {
				const auto& value = rev.pixels[target][i];
				if (std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) && std::isfinite(value.w))
					continue;
				if (++nonfinitePixels <= 4)
					std::cerr << "Nonfinite fixture output at " << i % width << ',' << i / width << " in target " << target
					          << " (draw " << p.w << ") " << value.x << ',' << value.y << ',' << value.z << ',' << value.w << '\n';
			}
			const float forward = fwd.pixels[2][i].w;
			if (p.w != forward) {
				++depthDifferences;
				const std::array neighbors{ i % width > 0 ? i - 1 : i, i % width + 1 < width ? i + 1 : i,
					i >= width ? i - width : i, i + width < fwd.depth.size() ? i + width : i };
				const bool onBoundary = std::ranges::any_of(neighbors, [&](size_t n) { return fwd.pixels[2][n].w == p.w; }) &&
					std::ranges::any_of(neighbors, [&](size_t n) { return rev.pixels[2][n].w == forward; });
				if (!onBoundary) {
					if (++interiorDifferences <= 4)
						std::cerr << "Interior depth coverage mismatch at " << i % width << ',' << i / width
						          << " (" << forward << " vs " << p.w << ")\n";
				}
			}
			if (std::abs(fwd.depth[i] + rev.depth[i] - 1.0f) > 0.0002f)
				++depthValueDifferences;
			const float x = (2.0f * (static_cast<float>(i % width) + 0.5f) / static_cast<float>(width) - 1.0f) * 5.3f * zoom + centerX;
			const float y = (1.0f - 2.0f * (static_cast<float>(i / width) + 0.5f) / static_cast<float>(height)) * 2.5f * zoom + centerY;
			const auto patch = std::clamp(static_cast<int>(std::floor((x + 5.1f) / 3.4f)), 0, 2);
			const float localX = x - static_cast<float>(patch - 1) * 3.4f;
			if (patch == 0 && p.w == 2)
				sphereExtent = std::max(sphereExtent, std::hypot(localX, y));
			const bool hasDrySurface = scene.pixels[2][i].w == 1;
			if (hasDrySurface && std::abs(y) < 0.75f && p.w == 2 && p.x > 0)
				++attached[patch];
			if (hasDrySurface && std::abs(localX) < 0.45f && std::abs(y + 0.94f) < 0.07f && p.w == 3)
				++visibleCrossings;
			if (hasDrySurface && std::abs(localX) < 0.45f && std::abs(y - 0.94f) < 0.07f && p.w == 4)
				++occludedCrossings;
		}
		std::cout << "Visible attached pixels (sphere/cylinder/plate) " << attached[0] << '/' << attached[1] << '/' << attached[2] << '\n';
		std::cout << "Settled jet extent on radius 1.38 sphere " << sphereExtent << '\n';
		Require(sphereExtent > 1.25f && sphereExtent < 1.38f + 0.15f, "Jet missed the rim or extended past its maximum bead height");
		std::cout << "Front/rear crossing visibility " << visibleCrossings << '/' << occludedCrossings << '\n';
		std::cout << "Forward/reverse coverage differences " << depthDifferences << " (interior " << interiorDifferences << ")\n";
		std::cout << "Forward/reverse depth differences " << depthValueDifferences << '\n';
		Require(nonfinitePixels == 0, "Nonfinite output in fixture capture");
		Require(std::ranges::all_of(attached, [](UINT count) { return count > 30; }), "Missing attached geometry on fixture surface");
		Require(visibleCrossings > 30 && occludedCrossings == 0, "Failed opaque scene depth occlusion fixture");
		const size_t edgeLimit = std::max<size_t>(6, fwd.depth.size() / 500000);
		Require(interiorDifferences == 0 && depthDifferences <= edgeLimit && depthValueDifferences <= 6, "Forward and reverse Z coverage or depths differ");
	}

	void ValidateGrid(const Frame& indexed, const Frame& expanded)
	{
		UINT differences = 0;
		for (size_t i = 0; i < indexed.depth.size(); ++i) {
			if (std::abs(indexed.depth[i] - expanded.depth[i]) > 0.0002f || indexed.pixels[2][i].w != expanded.pixels[2][i].w)
				++differences;
		}
		std::cout << "Indexed/expanded coverage or depth differences " << differences << '\n';
		Require(differences <= 6, "Indexed grid changed fixture coverage or depth");
	}

	void ValidateSlide(Fixture& fixture, const fs::path& output, UINT width, UINT height, UINT camera)
	{
		// Matched five-second contact states on the inclined plate, dimensions in game units.
		const float pixelX = 10.6f * (camera ? 1.18f : 1.0f) / width;
		const float pixelY = 5.0f * (camera ? 1.18f : 1.0f) * std::hypot(1.0f, 0.54f) / height;
		auto check = [&](float radius, float run, float length, float breadth, float depth, const char* name) {
			const ImpactStage stage{ 0.5f, 0.5f, radius, 255, false, true, true, 1.30f, run };
			const auto frame = fixture.RunImpact(stage);
			UINT left = width, top = height, right = 0, bottom = 0;
			float peak = 0;
			for (UINT i = 0; i < width * height; ++i) {
				const auto& sample = frame.pixels[2][i];
				if (sample.w != 2 || sample.x <= 0.008f)
					continue;
				left = std::min(left, i % width);
				right = std::max(right, i % width);
				top = std::min(top, i / width);
				bottom = std::max(bottom, i / width);
				peak = std::max(peak, sample.x);
			}
			Require(right > left && bottom > top, "Missing sliding contact");
			const float w = (right - left + 1) * pixelX;
			const float h = (bottom - top + 1) * pixelY;
			std::cout << name << " length/width/peak " << h << '/' << w << '/' << peak << '\n';
			Require(std::abs(h - length) < 0.04f * length + 2 * pixelY &&
				std::abs(w - breadth) < 0.04f * breadth + 2 * pixelX && std::abs(peak - depth) < 0.008f,
				"Sliding contact lost its elongated footprint or thickness");
			Capture(output / name, fixture.RunImpact(stage, true), width, height, 0);
		};
		check(0.18455f, 0.40671f, 0.781f, 0.379f, 0.091f, "slide-large.ppm");
		check(0.14209f, 0.17784f, 0.528f, 0.322f, 0.076f, "slide-small.ppm");
	}

	void ValidateHandoff(Fixture& fixture, const fs::path& output, UINT width, UINT height, UINT camera, bool torso)
	{
		using namespace BodyFluidsContact;
		fs::create_directories(output);
		const float radius = torso ? 0.053f : 0.10f;
		const auto impact = [=](UINT settled, bool baked = false) { return ImpactStage{ 0.35f, 0.50f, radius, settled, baked, torso }; };
		const std::array<UINT, 5> phases{ 0, 64, 128, 192, 255 };
		Frame settled;
		for (UINT phase : phases) {
			auto frame = fixture.RunImpact(impact(phase));
			Require(std::ranges::any_of(frame.pixels[2], [](const Float4& sample) { return sample.w > 1 && sample.x > 0.001f; }),
				"Impact phase lost its deposit");
			if (phase < 255)
				Capture(output / ("impact-" + std::to_string(phase) + ".ppm"), fixture.RunImpact(impact(phase), true), width, height, 0);
			if (phase == 255)
				settled = std::move(frame);
		}
		const Frame film = fixture.RunImpact(impact(255, true));
		Capture(output / "impact-film.ppm", film, width, height, 0);
		const Frame optical = fixture.RunImpact(impact(255), true);
		Capture(output / "impact-settled-transmission.ppm", optical, width, height, 0);
		const float targetPeak = CoatDepth(radius * CoatHeight(radius, 1.0f, torso ? 1.0f : 0.0f));
		Require(targetPeak <= MaxFilmDepth && CoatDepth(0.085f * CoatHeight(.085f, 1.0f, 1.0f)) > MaxFilmDepth,
			"Fixture is outside the bakeable depth or a deeper torso drop lost its relief");
		const float threshold = targetPeak * 0.25f;
		float meshPeak = 0.0f, filmPeak = 0.0f;
		UINT common = 0, covered = 0, meshPixels = 0, filmPixels = 0;
		double colorDifference = 0.0;
		std::ofstream masks(output / "impact-footprints.ppm", std::ios::binary);
		masks << "P6\n" << width << ' ' << height << "\n255\n";
		for (size_t i = 0; i < film.depth.size(); ++i) {
			const auto mesh = settled.pixels[2][i];
			// All fixture patches share one film texture. Only the inclined plate received this drip.
			const float x = (2.0f * (static_cast<float>(i % width) + 0.5f) / static_cast<float>(width) - 1.0f) *
				(5.3f * (camera ? 1.18f : 1.0f)) + (camera ? 0.3f : 0.0f);
			const bool onPlate = x > 1.7f;
			const float meshDepth = onPlate && mesh.w > 1 ? CoatDepth(mesh.x) : 0.0f;
			const float filmDepth = onPlate ? film.pixels[2][i].x : 0.0f;
			meshPeak = std::max(meshPeak, meshDepth);
			filmPeak = std::max(filmPeak, filmDepth);
			const bool inMesh = meshDepth >= threshold;
			const bool inFilm = filmDepth >= threshold;
			meshPixels += inMesh;
			filmPixels += inFilm;
			common += inMesh && inFilm;
			covered += inMesh || inFilm;
			if (inMesh && inFilm) {
				const auto a = optical.pixels[0][i];
				const auto b = film.pixels[0][i];
				colorDifference += (std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z)) / 3.0;
			}
			const char color[]{ static_cast<char>(inMesh ? 255 : 0), static_cast<char>(inFilm ? 255 : 0), 0 };
			masks.write(color, 3);
		}
		const float overlap = static_cast<float>(common) / static_cast<float>(std::max(1u, covered));
		std::cout << (torso ? "Torso" : "Face") << " settled mesh / baked film peak depth: " << meshPeak << '/' << filmPeak
				  << " (expected " << targetPeak << "). Footprint overlap " << overlap
				  << " with " << meshPixels << '/' << filmPixels << " pixels\n";
		const double meanColor = colorDifference / std::max(1u, common);
		std::cout << "Composited mean absolute RGB change across the shared footprint: " << meanColor << '\n';
		Require(std::abs(meshPeak - targetPeak) < 0.0012f && std::abs(filmPeak - targetPeak) < 0.0012f &&
			overlap > 0.77f, "Settled mesh and baked film disagree in footprint or depth");
		Require(meanColor < 0.02, "Color visibly changes when the drip becomes film");
	}

	void ValidateReference(const Frame& dry, const Frame& wet)
	{
		size_t dryPixels = 0, changedWetPixels = 0, specularPixels = 0;
		size_t rimPixels = 0, corePixels = 0;
		double rimRoughness = 0, coreRoughness = 0, rimScatter = 0, coreScatter = 0;
		float maxDepthError = 0.0f;
		for (size_t i = 0; i < wet.depth.size(); ++i) {
			const auto color = wet.pixels[0][i];
			const auto initial = dry.pixels[0][i];
			const auto layer = wet.pixels[2][i];
			const auto optics = wet.pixels[3][i];
			const float roughness = wet.pixels[1][i].w;
			if (layer.x >= 0.001f && layer.x <= 0.009f) {
				++rimPixels;
				rimRoughness += roughness;
				rimScatter += layer.y;
			} else if (layer.x >= 0.065f) {
				++corePixels;
				coreRoughness += roughness;
				coreScatter += layer.y;
			}
			maxDepthError = std::max(maxDepthError, std::abs(wet.depth[i] - (1.0f - optics.y / 16.0f)));
			Require(wet.depth[i] == dry.depth[i], "Optical compositing changed opaque device depth");
			Require(optics.x >= 0.0f && optics.x <= 1.0f && optics.z <= optics.y && optics.w == layer.w,
				"Invalid optical opacity, depth, or coverage");
			const float change = std::abs(color.x - initial.x) + std::abs(color.y - initial.y) + std::abs(color.z - initial.z);
			Require(std::isfinite(change) && std::isfinite(layer.x) && std::isfinite(layer.y) && std::isfinite(layer.z), "Nonfinite optical comparison output");
			if (layer.w == 0.0f) {
				Require(change < 1e-6f, "Optical composite changed dry substrate");
				++dryPixels;
			} else {
				if (change > 0.01f)
					++changedWetPixels;
				if (layer.z > 0.03f)
					++specularPixels;
			}
		}
		const auto area = wet.depth.size();
		Require(rimPixels && corePixels, "Missing film thickness samples");
		Require(coreRoughness / corePixels < rimRoughness / rimPixels && coreRoughness > 0,
			"Thick coating lost its smoother reflection");
		Require(rimScatter / rimPixels < 0.02 && coreScatter / corePixels > 0.20 && coreScatter / corePixels < 0.80,
			"Film should show the substrate through the rim and scatter light in the core");
		Require(maxDepthError <= 2e-6f, "Optical opaque depth differs from the reference surface");
		Require(dryPixels > area / 2 && changedWetPixels > area / 100 && specularPixels > area / 4000, "Optical comparison missed its dry, cloudy, or glossy regions");
		std::cout << "Reference: unchanged dry " << dryPixels << ", changed wet " << changedWetPixels
		          << ", wet highlight " << specularPixels << " pixels\n";
		std::cout << "Reference max opaque device depth error " << maxDepthError << '\n';
	}

	void ValidateTransmission(const Frame& opaqueScene, const Frame& opaqueFluid, const Frame& forward, const Frame& reverse)
	{
		auto difference = [](const Float4& a, const Float4& b) { return std::abs(a.x - b.x) + std::abs(a.y - b.y) + std::abs(a.z - b.z); };
		size_t visible = 0, front = 0, leaked = 0, reversed = 0;
		for (size_t i = 0; i < reverse.depth.size(); ++i) {
			const auto& color = reverse.pixels[0][i];
			const auto& scene = opaqueScene.pixels[0][i];
			const float marker = opaqueFluid.pixels[2][i].w;
			Require(reverse.depth[i] == opaqueScene.depth[i] && color.w == scene.w,
				"Transmission changed opaque depth or scene alpha");
			Require(std::isfinite(color.x) && std::isfinite(color.y) && std::isfinite(color.z), "Nonfinite transmission output");
			if (difference(color, forward.pixels[0][i]) > 0.004f)
				++reversed;
			if (difference(color, scene) > 1e-5f) {
				++visible;
				if (marker < 2)
					++leaked;
				if (marker == 3 && difference(color, opaqueFluid.pixels[0][i]) > 0.01f)
					++front;
			}
		}
		std::cout << "Transmission: changed " << visible << ", front with optical blending " << front
		          << ", opaque occlusion leaks " << leaked << ", depth convention differences " << reversed << '\n';
		Require(visible > 300 && front > 50 && leaked <= 6 && reversed <= 6, "Transmission coverage, occlusion, or depth convention failed");
	}

	void Benchmark(Fixture& fixture, StrandPass strands, bool reference, const char* label)
	{
		std::array<std::array<double, 31>, 3> measurements{};
		for (size_t i = 0; i < 5 + measurements.front().size(); ++i) {
			const auto times = fixture.Run(true, strands, reference, false, false).milliseconds;
			if (i >= 5)
				for (size_t pass = 0; pass < measurements.size(); ++pass)
					measurements[pass][i - 5] = times[pass];
		}
		std::cout << std::fixed << std::setprecision(4) << label << " median/p90 milliseconds";
		for (auto& pass : measurements) {
			std::ranges::sort(pass);
			std::cout << ' ' << pass[15] << '/' << pass[27];
		}
		std::cout << '\n';
	}
}

int wmain(int argc, wchar_t* argv[])
{
	try {
		const std::wstring mode = argc == 10 ? argv[9] : L"";
		Require(argc == 9 || mode == L"--timings" || mode == L"--handoff",
			"Usage: Fixture.exe <shaders> <output> <width> <height> <light 0|1> <camera 0|1> <surface 0|1|2> <warp|hardware> [--timings|--handoff]");
		const fs::path shaders = argv[1];
		const fs::path output = argv[2];
		const UINT width = std::stoul(argv[3]);
		const UINT height = std::stoul(argv[4]);
		const UINT light = std::stoul(argv[5]);
		const UINT camera = std::stoul(argv[6]);
		const UINT referenceSurface = std::stoul(argv[7]);
		const bool hardware = std::wstring(argv[8]) == L"hardware";
		Require(width >= 320 && height >= 180 && light <= 1 && camera <= 1 && referenceSurface <= 2, "Invalid fixture size or rig");
		fs::create_directories(output);
		Fixture fixture(shaders, width, height, light, camera, referenceSurface, hardware);
		if (mode == L"--handoff") {
			ValidateHandoff(fixture, output, width, height, camera, false);
			ValidateHandoff(fixture, output / "torso", width, height, camera, true);
			return 0;
		}
		fixture.CheckJetFilm();
		fixture.CheckMotionProbe(shaders, argc == 10);
		if (argc == 10) {
			Benchmark(fixture, StrandPass::Indexed, false, "Atlas/opaque/strand");
			Benchmark(fixture, StrandPass::Transmission, false, "Atlas/opaque/transmission");
			Benchmark(fixture, StrandPass::None, true, "Film/opaque/optical");
			return 0;
		}
		fixture.CheckTransmissionResolve(false);
		fixture.CheckTransmissionResolve(true);
		std::cout << "Transmission foreground taps, HDR, alpha, and motion checks passed\n";
		const Frame baseline = fixture.Run(true, StrandPass::None);
		ValidateSlide(fixture, output, width, height, camera);
		{
			const ImpactStage slide{ 0.50f, 0.5f, 0.12f, 255, false, true, true, 1.30f, 0.22f };
			auto coveredColumns = [&](float spacing, bool join, UINT atlas = UINT_MAX) {
				const auto frame = fixture.RunImpact(slide, false, 2, join, spacing, atlas);
				std::vector<bool> covered(width);
				for (size_t i = 0; i < frame.pixels[2].size(); ++i) {
					const auto& sample = frame.pixels[2][i];
					if (sample.w < 2)
						continue;
					if (atlas != UINT_MAX)
						Require(std::isfinite(sample.x) && sample.x < 0.11f, "Stacked or invalid surface height");
					if (sample.x > 0.005f)
						covered[i % width] = true;
				}
				if (atlas != UINT_MAX) {
					int runs = 0;
					for (UINT j = 0; j < width; ++j)
						runs += covered[j] && (!j || !covered[j - 1]);
					std::cout << "Skin surface atlas " << atlas << " spacing " << spacing << " runs " << runs << " pass ms " << frame.milliseconds[2] << '\n';
					Require(runs == (spacing < 0.1f ? 1 : 2), "Skin surface lost an overlap or bridged a dry gap");
				}
				return std::count(covered.begin(), covered.end(), true);
			};
			for (UINT atlas : { 0u, 1u, 2u }) {
				coveredColumns(0.06f, false, atlas);
				coveredColumns(0.20f, false, atlas);
			}
			Require(coveredColumns(0.137f, true) > coveredColumns(0.137f, false), "Nearby sliding contacts failed to meet");
			Require(coveredColumns(0.20f, true) == coveredColumns(0.20f, false), "Distant sliding contacts stretched across a gap");
		}
		{
			const Frame edge = fixture.RunImpact({ 0.96f, 0.5f, 0.21f, 255, false, false, true });
			size_t attached = 0, outside = 0;
			for (size_t i = 0; i < edge.depth.size(); ++i) {
				if (edge.pixels[2][i].w <= 1.0f)
					continue;
				if (baseline.depth[i] == 0.0f)
					++outside;
				else
					++attached;
			}
			std::cout << "Ledge pixels attached / outside " << attached << '/' << outside << '\n';
			Require(attached > 10 && outside * 10 < attached, "Wet bead projected a shelf past the plate edge");
		}
		{
			const ImpactStage wet{ 0.50f, 0.5f, 0.20f, 255, false, false, true };
			float separateJump = 0;
			size_t separateCoverage = 0;
			for (bool join : { false, true }) {
				const auto stack = fixture.RunImpact(wet, false, 5, join);
				Capture(output / (join ? "joined.ppm" : "separate.ppm"), stack, width, height, 0);
				size_t coverage = 0;
				float jump = 0;
				const auto& depth = stack.pixels[2];
				for (size_t i = 0; i < depth.size(); ++i) {
					if (depth[i].w != 2)
						continue;
					++coverage;
					if (i < width || depth[i - width].w != 2 || std::min(depth[i].x, depth[i - width].x) <= .023f)
						continue;
					const auto& a = stack.pixels[1][i];
					const auto& b = stack.pixels[1][i - width];
					const float delta = std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
					Require(std::isfinite(delta), "Invalid surface normal at a wet join");
					jump = std::max(jump, delta);
				}
				if (!join) {
					separateCoverage = coverage;
					separateJump = jump;
				} else {
					std::cout << "Overlapping drops, covered pixels " << separateCoverage << " -> " << coverage
					          << ", peak vertical normal change " << separateJump << " -> " << jump << '\n';
					Require(coverage > 0 && std::abs(double(coverage) - separateCoverage) < .02 * separateCoverage,
						"Wet join changed the contact footprint");
					if (height >= 450)
						Require(jump < .85f * separateJump, "Wet join left a hard ridge between overlapping drops");
				}
			}
		}
		const Frame forward = fixture.Run(false, StrandPass::Indexed);
		const Frame expanded = fixture.Run(true, StrandPass::Expanded);
		const Frame reverse = fixture.Run(true, StrandPass::Indexed);
		Capture(output / "fixture-beauty.ppm", reverse, width, height, 0);
		Capture(output / "fixture-normals.ppm", reverse, width, height, 1);
		Capture(output / "fixture-thickness-scatter-specular.ppm", reverse, width, height, 2);
		Capture(output / "fixture-depth.ppm", reverse, width, height, 3);
		Capture(output / "fixture-specular.ppm", reverse, width, height, 6);
		CaptureTarget(output / "fixture-material.rgba32f", reverse.pixels[2]);
		Validate(forward, reverse, baseline, width, height, camera);
		ValidateGrid(reverse, expanded);
		const Frame transmittedForward = fixture.Run(false, StrandPass::Transmission);
		const Frame transmittedReverse = fixture.Run(true, StrandPass::Transmission);
		ValidateTransmission(baseline, reverse, transmittedForward, transmittedReverse);
		Capture(output / "fixture-transmission.ppm", transmittedReverse, width, height, 0);
		const Frame dryReference = fixture.Run(true, StrandPass::None, true, true);
		const Frame wetReference = fixture.Run(true, StrandPass::None, true);
		ValidateReference(dryReference, wetReference);
		Capture(output / "fixture-reference-dry.ppm", dryReference, width, height, 0);
		Capture(output / "fixture-reference-wet.ppm", wetReference, width, height, 0);
		CaptureReference(output, wetReference, width, height);
		std::cout << std::fixed << std::setprecision(3) << "Timestamp ms (atlas/opaque/strand) "
			<< reverse.milliseconds[0] << '/' << reverse.milliseconds[1] << '/' << reverse.milliseconds[2]
			<< (hardware ? " hardware\n" : " WARP\n");
		std::cout << "Expanded strand timestamp ms " << expanded.milliseconds[2] << '\n';
		std::cout << "Reference timestamp ms (film/opaque/optical) " << wetReference.milliseconds[0] << '/'
		          << wetReference.milliseconds[1] << '/' << wetReference.milliseconds[2] << '\n';
		return 0;
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
