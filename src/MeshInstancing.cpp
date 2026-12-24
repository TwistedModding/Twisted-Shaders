#include "MeshInstancing.h"

#include "Deferred.h"
#include "Features/FurShells.h"
#include "Features/LightLimitFix.h"
#include "Features/SnowCover.h"
#include "Features/TreeWind.h"
#include "Globals.h"
#include "HiZPyramid.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object);

namespace MeshInstancing
{
	namespace
	{
		using winrt::com_ptr;
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Lighting = SIE::ShaderCache::LightingShaderFlags;
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		constexpr uint32_t capacity = 8192;
		constexpr uint32_t maxRun = 32;
		constexpr uint32_t instanceSlot = 125;
		constexpr uint32_t minSoloIndices = 128 * 3;
		Statistics stats;

		struct Coverage
		{
			uint32_t passes, other, shape, skin, wind, blend, depth, material, bounds, owner, capacity;
			uint32_t batchable, solo, cutouts, segmented, undersized, state, mesh, lights, surface, special, changed, draw;
			uint32_t alphaProperty, lit, effects, noWrite, nonStatic, lod, projected;
		};
		Coverage coverage{};

		bool IsMainOpaquePass(const State& a_state)
		{
			// activeReflections lasts until Present. IsReflections brackets the cubemap draw.
			return a_state.inWorld && globals::deferred->deferredPass &&
			       !(a_state.permutationData.ExtraShaderDescriptor & uint32_t(State::ExtraShaderDescriptors::IsReflections));
		}

		struct Transform
		{
			float current[3][4], previous[3][4];
		};

		struct Candidate
		{
			Transform transform;
			float sphere[4];
			uint32_t indexCount, batchSize, firstIndex;
			int32_t baseVertex;

			bool Matches(const Candidate& a_other) const
			{
				return firstIndex == a_other.firstIndex && baseVertex == a_other.baseVertex &&
				       std::memcmp(this, &a_other, offsetof(Candidate, batchSize)) == 0;
			}
		};

		struct Params
		{
			Matrix viewProjection;
			float4 camera, previousCamera;
			float2 depthSize;
			uint32_t mipCount, count;
		};
		static_assert(sizeof(Transform) == 96 && sizeof(Candidate) == 128 && sizeof(Params) == 112);

		struct Plan
		{
			std::array<Candidate, capacity> items;
			std::array<const RE::BSGeometry*, capacity> identities;
			ankerl::unordered_dense::map<const RE::BSGeometry*, uint32_t> starts;
			uint32_t size = 0;

			void Reset()
			{
				starts.clear();
				size = 0;
			}
		};

		struct Pass
		{
			RE::BSRenderPass* pass;
			RenderPass render;
			uint32_t technique, flags, cull, extra;
			bool alphaTest;

			void Draw() const
			{
				render(pass, technique, alphaTest, flags);
			}
		};

		struct Run
		{
			std::array<Pass, maxRun> passes;
			uint32_t first = 0, size = 0;
			bool consumed = false;
		};

		struct Ranges
		{
			const Pass& call;
			Candidate bounds;
			uint32_t ordinal = 0;
		};
		thread_local Ranges* ranges = nullptr;

		struct Resources
		{
			StructuredBuffer input{ StructuredBufferDesc<Candidate>(capacity, false, true), capacity, "MeshInstancing::Candidates" };
			StructuredBuffer output{ StructuredBufferDesc<Transform>(capacity, true, false), capacity, "MeshInstancing::Visible" };
			ConstantBuffer params{ ConstantBufferDesc<Params>(), "MeshInstancing::CullParams" };
			ConstantBuffer offset{ ConstantBufferDesc<uint32_t[4]>(), "MeshInstancing::FirstInstance" };
			Buffer args{ D3D11_BUFFER_DESC{ capacity * sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS), D3D11_USAGE_DEFAULT,
							 D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0 },
				nullptr, "MeshInstancing::Arguments" };
			com_ptr<ID3D11ComputeShader> shader;
			com_ptr<ID3D11Buffer> readback;
			std::vector<std::pair<uint32_t, uint32_t>> samples;
			bool pending = false;
			uint32_t sampleFrame = 0;

			Resources()
			{
				input.CreateSRV();
				output.CreateSRV();
				output.CreateUAV();
				D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
				uav.Format = DXGI_FORMAT_R32_UINT;
				uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uav.Buffer.NumElements = args.desc.ByteWidth / sizeof(uint32_t);
				args.CreateUAV(uav);
				D3D11_BUFFER_DESC staging{ args.desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
				if (SUCCEEDED(globals::d3d::device->CreateBuffer(&staging, nullptr, readback.put()))) {
					Util::SetResourceName(readback.get(), "MeshInstancing::Sample");
					samples.reserve(capacity);
				}
				shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\MeshOcclusionCS.hlsl", {}, "cs_5_0")));
			}

			// Sample only commands that reached the driver. Rendering never waits for visibility results.
			void Poll(ID3D11DeviceContext* ctx)
			{
				if (!pending)
					return;
				D3D11_MAPPED_SUBRESOURCE map{};
				const auto result = ctx->Map(readback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
				if (result == DXGI_ERROR_WAS_STILL_DRAWING)
					return;
				if (SUCCEEDED(result)) {
					auto* commands = static_cast<const D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS*>(map.pData);
					uint32_t total = 0, hidden = 0;
					uint64_t triangles = 0;
					for (const auto& [first, count] : samples) {
						const auto& cmd = commands[first];
						const uint32_t rejected = count - std::min(count, cmd.InstanceCount);
						total += count;
						hidden += rejected;
						triangles += uint64_t(rejected) * cmd.IndexCountPerInstance / 3;
					}
					ctx->Unmap(readback.get(), 0);
					stats.sampleFrame = sampleFrame;
					stats.submitted = total;
					stats.culled = hidden;
					stats.trianglesSkipped = triangles;
					logger::info("[Mesh Instancing] sampled frame: submitted={} culled={} trianglesSkipped={}", total, hidden, triangles);
				}
				samples.clear();
				pending = false;
			}
		};

		std::unique_ptr<Resources> gpu;
		Plan plans[2];
		uint32_t writeIndex = 0;
		uint32_t head = 0;
		Pass last{};
		Run run{};
		thread_local bool collecting = false;
		thread_local Run* issuing = nullptr;
		bool sampling = false;
		uint32_t merged = 0, indirect = 0, fallback = 0;

		// All modified compute slots include those used by the shared Hi-Z reduction.
		struct ComputeScope
		{
			ID3D11DeviceContext* ctx;
			com_ptr<ID3D11ComputeShader> shader;
			com_ptr<ID3D11Buffer> cb;
			ID3D11ShaderResourceView* srvs[2]{};
			ID3D11UnorderedAccessView* uavs[6]{};

			explicit ComputeScope(ID3D11DeviceContext* a_ctx) :
				ctx(a_ctx)
			{
				ctx->CSGetShader(shader.put(), nullptr, nullptr);
				ctx->CSGetConstantBuffers(0, 1, cb.put());
				ctx->CSGetShaderResources(0, std::size(srvs), srvs);
				ctx->CSGetUnorderedAccessViews(0, std::size(uavs), uavs);
			}

			~ComputeScope()
			{
				ID3D11ShaderResourceView* empty[2]{};
				ctx->CSSetShaderResources(0, std::size(empty), empty);
				ctx->CSSetUnorderedAccessViews(0, std::size(uavs), uavs, nullptr);
				ctx->CSSetShaderResources(0, std::size(srvs), srvs);
				auto* buffer = cb.get();
				ctx->CSSetConstantBuffers(0, 1, &buffer);
				ctx->CSSetShader(shader.get(), nullptr, 0);
				for (auto* view : srvs)
					if (view)
						view->Release();
				for (auto* view : uavs)
					if (view)
						view->Release();
			}
		};

		bool Dispatch(const Plan& a_plan)
		{
			if (!gpu) {
				gpu = std::make_unique<Resources>();
				if (!gpu->shader) {
					stats.failed = true;
					logger::error("[Mesh Instancing] Cull shader unavailable, keeping native draws");
					return false;
				}
			}
			gpu->Poll(globals::d3d::context);
			const auto& frame = globals::game::frameBufferCached;
			Params params{ frame.GetCameraViewProj(), frame.GetCameraPosAdjust(), frame.GetCameraPreviousPosAdjust(), {}, 0, a_plan.size };
			const auto& m = params.viewProjection;
			const float w2 = m._41 * m._41 + m._42 * m._42 + m._43 * m._43;
			const float zw = m._31 * m._41 + m._32 * m._42 + m._33 * m._43;
			if (!(w2 > 0.9f && w2 < 1.1f && m._34 - m._44 * zw / w2 < 0))
				return false;

			auto* ctx = globals::d3d::context;
			ComputeScope saved(ctx);
			auto* pyramid = globals::hiZPyramid;
			if (MeshInstancing::occlusion && pyramid->Build(globals::d3d::device, ctx, true) && pyramid->HasCurrentSceneDepth()) {
				params.depthSize = pyramid->GetUVScale();
				params.mipCount = pyramid->GetMipCount();
			}
			stats.liveDepth = params.mipCount != 0;
			if (!stats.liveDepth && !MeshInstancing::enabled)
				return false;
			Profiler::ScopedPass timing(*globals::profiler, "MeshInstancing::Cull");
			gpu->input.UpdatePartial(a_plan.items.data(), sizeof(Candidate) * a_plan.size);
			gpu->params.Update(params);
			ID3D11ShaderResourceView* inputs[]{ gpu->input.SRV(), stats.liveDepth ? pyramid->GetSRV() : nullptr };
			ID3D11UnorderedAccessView* outputs[]{ gpu->args.uav.get(), gpu->output.UAV() };
			auto* cb = gpu->params.CB();
			ctx->CSSetShader(gpu->shader.get(), nullptr, 0);
			ctx->CSSetConstantBuffers(0, 1, &cb);
			ctx->CSSetShaderResources(0, 2, inputs);
			ctx->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
			ctx->Dispatch((a_plan.size + 63) / 64, 1, 1);
			return true;
		}

		void WriteTransform(float (&a_rows)[3][4], const RE::NiTransform& a_world)
		{
			const float translation[]{ a_world.translate.x, a_world.translate.y, a_world.translate.z };
			for (uint32_t row = 0; row < 3; ++row) {
				for (uint32_t col = 0; col < 3; ++col)
					a_rows[row][col] = a_world.rotate.entry[row][col] * a_world.scale;
				a_rows[row][3] = translation[row];
			}
		}

		enum class Route
		{
			Native,
			Individual,
			Batch
		};

		Route Capture(const Pass& a_call, Candidate& a_item)
		{
			const auto reject = [](uint32_t& a_reason) {
				++a_reason;
				return Route::Native;
			};
			const auto& pass = *a_call.pass;
			auto* shape = pass.geometry;
			const auto* prop = pass.shaderProperty;
			if (!shape || !prop || !pass.shader || pass.shader->shaderType.get() != RE::BSShader::Type::Lighting)
				return reject(coverage.other);
			using Type = RE::BSGeometry::Type;
			const auto type = shape->GetType().get();
			if (type != Type::kTriShape && type != Type::kMeshLODTriShape && type != Type::kSubIndexTriShape)
				return reject(coverage.shape);
			auto& data = shape->GetGeometryRuntimeData();
			auto* mesh = data.rendererData;
			if (!mesh || !mesh->vertexBuffer || !mesh->indexBuffer)
				return reject(coverage.shape);
			if (data.skinInstance || prop->flags.any(Flag::kSkinned, Flag::kFace, Flag::kFaceGenRGBTint))
				return reject(coverage.skin);
			const auto technique = SIE::ShaderCache::GetLightingPassTechnique(pass.passEnum);
			if (technique != Technique::None && technique != Technique::Envmap && technique != Technique::Glowmap &&
				technique != Technique::Parallax && technique != Technique::ParallaxOcc && technique != Technique::MultilayerParallax &&
				technique != Technique::MultiIndexSparkle && technique != Technique::LODObjects && technique != Technique::LODObjectHD &&
				technique != Technique::TreeAnim)
				return reject(coverage.shape);
			if (shape->controllers || prop->controllers || technique == Technique::TreeAnim ||
				prop->flags.any(Flag::kTreeAnim, Flag::kBillboard, Flag::kLODLandscape, Flag::kMultiTextureLandscape) ||
				(type == Type::kSubIndexTriShape && globals::features::treeWind.loaded &&
					TreeShapes::Classify(shape, prop, globals::features::treeWind.settings.TreeModSupport, shape->world.scale) != TreeShapes::Kind::None))
				return reject(coverage.wind);
			if (!prop->flags.all(Flag::kZBufferTest) ||
				prop->flags.any(Flag::kDynamicDecal, Flag::kDecal, Flag::kRefraction, Flag::kTempRefraction, Flag::kWeaponBlood))
				return reject(coverage.depth);
			static const auto lighting = RE::VTABLE_BSLightingShaderProperty[0].address();
			if (prop != data.shaderProperty.get() || *reinterpret_cast<const uintptr_t*>(prop) != lighting ||
				!prop->material || prop->material->GetType() != RE::BSShaderMaterial::Type::kLighting)
				return reject(coverage.material);
			if ((data.alphaProperty && data.alphaProperty->GetAlphaBlending()) || prop->alpha != 1.0f ||
				static_cast<const RE::BSLightingShaderMaterialBase*>(prop->material)->materialAlpha != 1.0f ||
				(prop->fadeNode && prop->fadeNode->GetRuntimeData().currentFade < 1.0f))
				return reject(coverage.blend);

			using Form = RE::FormType;
			const auto* ref = shape->GetUserData();
			const auto* base = ref ? ref->GetBaseObject() : nullptr;
			const bool stationary = !ref || (base && base->Is(Form::Static, Form::StaticCollection, Form::Flora, Form::Tree));
			if (!stationary && (!base || !base->Is(Form::MovableStatic, Form::Furniture, Form::Door, Form::Activator, Form::Container)))
				return reject(coverage.owner);

			const auto& bound = shape->worldBound;
			if (!(bound.radius > 0 && bound.radius < 50000) || !(shape->world.scale > 0) ||
				!std::isfinite(bound.center.x) || !std::isfinite(bound.center.y) || !std::isfinite(bound.center.z))
				return reject(coverage.bounds);

			// Individual draws retain their own shader constants, lights and index ranges.
			const bool batch = MeshInstancing::enabled && stationary && type == Type::kTriShape &&
				(technique == Technique::None || technique == Technique::Envmap || technique == Technique::Parallax || technique == Technique::Glowmap) &&
				!prop->effectData && prop->flags.all(Flag::kZBufferWrite) &&
				!prop->flags.any(Flag::kProjectedUV, Flag::kScreendoorAlphaFade, Flag::kExternalEmittance, Flag::kOwnEmit,
					Flag::kNoTransparencyMultiSample, Flag::kCharacterLighting, Flag::kLODObjects, Flag::kHDLODObjects);
			if (!batch && !MeshInstancing::occlusion)
				return reject(coverage.special);
			if (a_call.alphaTest || (data.alphaProperty && data.alphaProperty->GetAlphaTesting()))
				++coverage.cutouts;
			if (type != Type::kTriShape)
				++coverage.segmented;
			if (stats.frame % 300 == 0) {
				// These overlap. Count which former exclusions the new paths actually admit.
				coverage.alphaProperty += data.alphaProperty != nullptr;
				coverage.lit += pass.numShadowLights || pass.numLights > 1;
				coverage.effects += prop->effectData != nullptr;
				coverage.noWrite += !prop->flags.all(Flag::kZBufferWrite);
				coverage.nonStatic += base && !base->Is(Form::Static);
				coverage.lod += prop->flags.any(Flag::kLODObjects, Flag::kHDLODObjects);
				coverage.projected += prop->flags.any(Flag::kProjectedUV);
			}
			WriteTransform(a_item.transform.current, shape->world);
			WriteTransform(a_item.transform.previous, shape->previousWorld);
			a_item.sphere[0] = bound.center.x;
			a_item.sphere[1] = bound.center.y;
			a_item.sphere[2] = bound.center.z;
			a_item.sphere[3] = bound.radius + std::max(1.0f, bound.radius * 0.01f);
			a_item.firstIndex = 0;
			a_item.baseVertex = 0;
			a_item.batchSize = 0;
			a_item.indexCount = 3u * static_cast<RE::BSTriShape*>(shape)->GetTrishapeRuntimeData().triangleCount;
			if (!batch) {
				++coverage.solo;
				return Route::Individual;
			}
			if (!a_item.indexCount)
				return reject(coverage.bounds);
			++coverage.batchable;
			return Route::Batch;
		}

		bool Compatible(const Pass& a, const Pass& b)
		{
			const auto mismatch = [](uint32_t& a_reason) {
				++a_reason;
				return false;
			};
			const auto& left = *a.pass;
			const auto& right = *b.pass;
			if (a.render != b.render || a.technique != b.technique || a.flags != b.flags || a.cull != b.cull ||
				a.alphaTest != b.alphaTest || a.extra != b.extra || left.shader != right.shader || left.passEnum != right.passEnum ||
				left.extraParam != right.extraParam || left.accumulationHint != right.accumulationHint ||
				left.LODMode.index != right.LODMode.index || left.LODMode.singleLevel != right.LODMode.singleLevel)
				return mismatch(coverage.state);
			auto& l = left.geometry->GetGeometryRuntimeData();
			auto& r = right.geometry->GetGeometryRuntimeData();
			if (l.rendererData->vertexBuffer != r.rendererData->vertexBuffer ||
				l.rendererData->indexBuffer != r.rendererData->indexBuffer ||
				std::memcmp(&l.vertexDesc, &r.vertexDesc, sizeof(l.vertexDesc)) != 0)
				return mismatch(coverage.mesh);
			if (left.numLights != right.numLights || left.numShadowLights != right.numShadowLights ||
				left.numLights > 8 || left.numShadowLights > left.numLights ||
				(left.numLights && (!left.sceneLights || !right.sceneLights ||
					!std::equal(left.sceneLights, left.sceneLights + left.numLights, right.sceneLights))) ||
				(globals::features::lightLimitFix.roomsInUse && GetParentRoomNode(left.geometry) != GetParentRoomNode(right.geometry)))
				return mismatch(coverage.lights);
			const auto* p = static_cast<const RE::BSLightingShaderProperty*>(left.shaderProperty);
			const auto* q = static_cast<const RE::BSLightingShaderProperty*>(right.shaderProperty);
			const auto* aAlpha = l.alphaProperty.get();
			const auto* bAlpha = r.alphaProperty.get();
			if ((aAlpha != bAlpha && (!aAlpha || !bAlpha || aAlpha->alphaFlags != bAlpha->alphaFlags || aAlpha->alphaThreshold != bAlpha->alphaThreshold)) ||
				p->material != q->material || p->flags != q->flags ||
				(p->emissiveColor != q->emissiveColor && (!p->emissiveColor || !q->emissiveColor || *p->emissiveColor != *q->emissiveColor)) ||
				p->emissiveMult != q->emissiveMult || p->specularLODFade != q->specularLODFade ||
				p->envmapLODFade != q->envmapLODFade || left.geometry->GetFadeAmount() != right.geometry->GetFadeAmount())
				return mismatch(coverage.surface);
			auto& snow = globals::features::snowCover;
			if (globals::features::furShells.NeedsIndividualDraw(a.pass) || (snow.loaded && snow.GetPassFlags(&left) != snow.GetPassFlags(&right)))
				return mismatch(coverage.special);
			return true;
		}

		bool CanReplace(ID3D11DeviceContext* ctx, const Pass& a_call, bool a_batch)
		{
			using enum RE::BSGraphics::DepthStencilDepthMode;
			auto& state = *globals::state;
			const auto& runtime = globals::game::shadowState->GetRuntimeData();
			const auto* pass = a_call.pass;
			if (state.currentShader != pass->shader || !state.customVertexShader || !state.customPixelShader ||
				!IsMainOpaquePass(state) ||
				!(state.modifiedPixelDescriptor & uint32_t(Lighting::Deferred)) ||
				((state.modifiedVertexDescriptor | state.modifiedPixelDescriptor) &
					(uint32_t(Lighting::Skinned) | uint32_t(Lighting::WorldMap) | uint32_t(Lighting::FurShells) |
						uint32_t(Lighting::SoftBody) | uint32_t(Lighting::OIT))) ||
				runtime.depthStencil != uint32_t(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) ||
				(a_batch && (runtime.alphaTestEnabled != a_call.alphaTest || (state.modifiedVertexDescriptor & uint32_t(Lighting::ProjectedUV)))) ||
				runtime.renderTargets[0] != RE::RENDER_TARGET::kMAIN ||
				(runtime.depthStencilDepthMode != kTestEqual && runtime.depthStencilDepthMode != kTestWrite &&
					(a_batch || runtime.depthStencilDepthMode != kTest)))
				return false;

			const auto* mesh = pass->geometry->GetGeometryRuntimeData().rendererData;
			com_ptr<ID3D11Buffer> index, vertex;
			DXGI_FORMAT format;
			UINT indexOffset, vertexOffset, stride;
			ctx->IAGetIndexBuffer(index.put(), &format, &indexOffset);
			ctx->IAGetVertexBuffers(0, 1, vertex.put(), &stride, &vertexOffset);
			D3D11_PRIMITIVE_TOPOLOGY topology;
			ctx->IAGetPrimitiveTopology(&topology);
			if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || (a_batch && (indexOffset || vertexOffset)) ||
				index.get() != reinterpret_cast<ID3D11Buffer*>(mesh->indexBuffer) ||
				vertex.get() != reinterpret_cast<ID3D11Buffer*>(mesh->vertexBuffer))
				return false;
			if (stats.liveDepth) {
				D3D11_VIEWPORT vp{};
				UINT count = 1;
				ctx->RSGetViewports(&count, &vp);
				const auto size = globals::hiZPyramid->GetUVScale();
				if (count != 1 || vp.TopLeftX != 0 || vp.TopLeftY != 0 || vp.MinDepth != 0 ||
					vp.MaxDepth < 0.99999f || vp.MaxDepth > 1 ||
					std::abs(vp.Width - size.x * 4) > 0.5f || std::abs(vp.Height - size.y * 4) > 0.5f)
					return false;
			}
			return true;
		}

		void DrawIndirect(ID3D11DeviceContext* ctx, uint32_t a_first, uint32_t a_size)
		{
			const UINT offset = a_first * sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS);
			ctx->DrawIndexedInstancedIndirect(gpu->args.resource.get(), offset);
			if (sampling)
				gpu->samples.emplace_back(a_first, a_size);
			++stats.indirectDraws;
		}

		// A segmented shape can issue several draws, each with a different index range.
		// Keep the original shader and bindings and test the entire shape's bounds.
		bool TryRange(ID3D11DeviceContext* ctx, UINT count, UINT first, INT base)
		{
			auto& next = plans[writeIndex];
			if (count < minSoloIndices || count % 3) {
				++coverage.undersized;
				return false;
			}
			if (next.size == capacity) {
				++coverage.capacity;
				return false;
			}
			if (!CanReplace(ctx, ranges->call, false)) {
				++coverage.draw;
				return false;
			}
			const auto index = next.size++;
			const auto* identity = next.identities[index] = ranges->call.pass->geometry;
			auto& item = next.items[index];
			item = ranges->bounds;
			item.indexCount = count;
			item.firstIndex = first;
			item.baseVertex = base;
			item.batchSize = 1;
			const auto ordinal = ranges->ordinal++;
			if (!ordinal)
				next.starts.emplace(identity, index);
			if (!stats.dispatched || !stats.liveDepth)
				return false;
			const auto& prev = plans[writeIndex ^ 1];
			const auto it = prev.starts.find(identity);
			if (it == prev.starts.end())
				return false;
			const auto at = it->second + ordinal;
			if (at >= prev.size || prev.identities[at] != identity || prev.items[at].batchSize != 1 || !item.Matches(prev.items[at])) {
				++coverage.changed;
				return false;
			}
			DrawIndirect(ctx, at, 1);
			return true;
		}

		bool TryDraw(ID3D11DeviceContext* ctx, UINT count, UINT first, INT base)
		{
			auto& batch = *issuing;
			if (batch.consumed || first || base || plans[writeIndex ^ 1].items[batch.first].indexCount != count ||
				!CanReplace(ctx, batch.passes[0], batch.size > 1))
				return false;

			if (batch.size == 1) {
				DrawIndirect(ctx, batch.first, 1);
			} else {
				auto& state = *globals::state;
				auto* vs = globals::shaderCache->GetVertexShader(*state.currentShader,
					state.modifiedVertexDescriptor | vertexFlag);
				if (!vs || !vs->shader)
					return false;
				com_ptr<ID3D11VertexShader> original;
				ctx->VSGetShader(original.put(), nullptr, nullptr);
				if (original.get() != reinterpret_cast<ID3D11VertexShader*>(state.customVertexShader->shader))
					return false;

				D3D11_MAPPED_SUBRESOURCE map{};
				auto* cb = gpu->offset.CB();
				if (FAILED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
					return false;
				std::memcpy(map.pData, &batch.first, sizeof(batch.first));
				ctx->Unmap(cb, 0);

				com_ptr<ID3D11ShaderResourceView> savedView;
				com_ptr<ID3D11Buffer> savedCB;
				ctx->VSGetShaderResources(instanceSlot, 1, savedView.put());
				ctx->VSGetConstantBuffers(2, 1, savedCB.put());
				auto* instances = gpu->output.SRV();
				ctx->VSSetShaderResources(instanceSlot, 1, &instances);
				ctx->VSSetConstantBuffers(2, 1, &cb);
				ctx->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vs->shader), nullptr, 0);
				DrawIndirect(ctx, batch.first, batch.size);
				ctx->VSSetShader(original.get(), nullptr, 0);
				instances = savedView.get();
				cb = savedCB.get();
				ctx->VSSetConstantBuffers(2, 1, &cb);
				ctx->VSSetShaderResources(instanceSlot, 1, &instances);
				stats.drawsMerged += batch.size - 1;
			}
			batch.consumed = true;
			return true;
		}

		// Installed after Body Fluids so its private atlas draws bypass this hook.
		struct IndexedDraw
		{
			static void WINAPI thunk(ID3D11DeviceContext* ctx, UINT count, UINT first, INT base)
			{
				if (ctx == globals::d3d::context) {
					auto& fur = globals::features::furShells;
					if (fur.IsDrawing()) {
						if (fur.DrawShells(count, first, base))
							return;
					} else if (issuing && TryDraw(ctx, count, first, base)) {
						return;
					} else if (ranges && TryRange(ctx, count, first, base)) {
						return;
					}
				}
				func(ctx, count, first, base);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// Only a confirmed indirect draw consumes the other passes. An unavailable
		// shader, a different context entry point or an incomplete run is native.
		void Flush(bool a_complete)
		{
			if (!run.size)
				return;
			collecting = false;
			run.consumed = false;
			auto& runtime = globals::game::shadowState->GetRuntimeData();
			const auto cull = runtime.rasterStateCullMode;
			const auto alpha = runtime.alphaTestEnabled;
			auto& extra = globals::state->permutationData.ExtraFeatureDescriptor;
			const auto savedExtra = extra;
			auto restoreBatch = [&](uint32_t a_cull, bool a_test) {
				if (a_cull != runtime.rasterStateCullMode || a_test != runtime.alphaTestEnabled) {
					runtime.rasterStateCullMode = a_cull;
					runtime.alphaTestEnabled = a_test;
					runtime.stateUpdateFlags.set(RE::BSGraphics::DIRTY_RASTER_CULL_MODE);
					runtime.stateUpdateFlags.set(RE::BSGraphics::DIRTY_ALPHA_TEST_REF);
				}
			};
			if (!a_complete) {
				restoreBatch(run.passes[0].cull, run.passes[0].alphaTest);
				extra = run.passes[0].extra;
			}
			issuing = a_complete ? &run : nullptr;
			run.passes[0].Draw();
			issuing = nullptr;
			if (!run.consumed) {
				stats.nativeFallbacks += run.size;
				for (uint32_t i = 1; i < run.size; ++i)
					run.passes[i].Draw();
			}
			if (!a_complete) {
				restoreBatch(cull, alpha);
				extra = savedExtra;
			}
			run.size = 0;
			collecting = true;
		}
	}

	const Statistics& GetStatistics()
	{
		return stats;
	}

	void Setup()
	{
		static bool installed = false;
		if (!installed && globals::d3d::context) {
			stl::detour_vfunc<12, IndexedDraw>(globals::d3d::context);
			installed = true;
		}
		ClearShaderCache();
	}

	void ClearShaderCache()
	{
		gpu.reset();
		stats = {};
		merged = indirect = fallback = 0;
	}

	void Begin()
	{
		collecting = false;
		auto& state = *globals::state;
		if (stats.failed || REL::Module::IsVR() || !IsMainOpaquePass(state) ||
			state.IsFullScreenMenuOpen() || !globals::shaderCache->IsEnabled() ||
			(!MeshInstancing::enabled && !MeshInstancing::occlusion))
			return;
		writeIndex ^= 1;
		plans[writeIndex].Reset();
		last = {};
		auto& previous = plans[writeIndex ^ 1];
		stats.dispatched = stats.liveDepth = false;
		try {
			if (stats.frame != UINT32_MAX && stats.frame + 1 == state.frameCount && !previous.starts.empty())
				stats.dispatched = Dispatch(previous);
		} catch (const std::exception& e) {
			stats.failed = true;
			logger::error("[Mesh Instancing] Keeping native draws after resource failure: {}", e.what());
			return;
		}
		stats.frame = state.frameCount;
		coverage = {};
		stats.indirectDraws = stats.drawsMerged = stats.nativeFallbacks = 0;
		if (!stats.liveDepth)
			stats.submitted = 0;
		sampling = stats.dispatched && stats.liveDepth && (!stats.submitted || stats.frame % 300 == 0) &&
		           gpu->readback && !gpu->pending;
		collecting = true;
	}

	void End()
	{
		if (!collecting)
			return;
		Flush(false);
		collecting = false;
		stats.candidates = plans[writeIndex].size;
		merged += stats.drawsMerged;
		indirect += stats.indirectDraws;
		fallback += stats.nativeFallbacks;
		if (sampling && !gpu->samples.empty()) {
			globals::d3d::context->CopyResource(gpu->readback.get(), gpu->args.resource.get());
			gpu->sampleFrame = stats.frame;
			gpu->pending = true;
		}
		if (stats.frame % 300 == 0) {
			logger::info("[Mesh Instancing] candidates={} liveDepth={} indirectDraws={} drawsMerged={} nativeFallbacks={}",
				stats.candidates, stats.liveDepth, indirect, merged, fallback);
			logger::info("[Mesh Coverage] frame={} passes={} batchable={} individual={} cutouts={} segmented={} other={} shapeOrTechnique={} skin={} animationOrWind={} blendingOrFade={} depthOrDecal={} material={} owner={} bounds={} capacity={}",
				stats.frame, coverage.passes, coverage.batchable, coverage.solo, coverage.cutouts, coverage.segmented,
				coverage.other, coverage.shape, coverage.skin, coverage.wind, coverage.blend, coverage.depth, coverage.material,
				coverage.owner, coverage.bounds, coverage.capacity);
			logger::info("[Mesh Coverage] frame={} admitted alphaProperty={} multiLight={} effects={} noDepthWrite={} nonSTAT={} objectLOD={} projectedUV={}",
				stats.frame, coverage.alphaProperty, coverage.lit, coverage.effects, coverage.noWrite, coverage.nonStatic, coverage.lod, coverage.projected);
			logger::info("[Mesh Coverage] frame={} stateBreak={} bufferOrCountBreak={} lightsOrRoomBreak={} materialOrAlphaBreak={} special={} small={} changed={} drawState={} merged={} indirect={}",
				stats.frame, coverage.state, coverage.mesh, coverage.lights, coverage.surface, coverage.special,
				coverage.undersized, coverage.changed, coverage.draw, stats.drawsMerged, stats.indirectDraws);
			merged = indirect = fallback = 0;
		}
	}

	bool Submit(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_flags, RenderPass a_render)
	{
		if (!collecting)
			return false;
		auto& next = plans[writeIndex];
		const auto& prev = plans[writeIndex ^ 1];
		const auto& runtime = globals::game::shadowState->GetRuntimeData();
		Pass call{ a_pass, a_render, a_technique, a_flags, uint32_t(runtime.rasterStateCullMode),
			globals::state->permutationData.ExtraFeatureDescriptor, a_alphaTest };
		++coverage.passes;
		auto route = Route::Native;
		if (next.size == capacity)
			++coverage.capacity;
		else if (a_pass)
			route = Capture(call, next.items[next.size]);
		else
			++coverage.other;
		if (route != Route::Batch) {
			Flush(false);
			last = {};
			if (route == Route::Individual) {
				Ranges draw{ call, next.items[next.size] };
				collecting = false;
				ranges = &draw;
				call.Draw();
				ranges = nullptr;
				collecting = true;
				return true;
			}
			return false;
		}

		// Learn only actual consecutive submissions. Nothing from the previous
		// frame is dereferenced. Current passes must still agree on every shared state.
		const uint32_t index = next.size++;
		auto& item = next.items[index];
		const auto* identity = next.identities[index] = a_pass->geometry;
		const bool adjacent = last.pass && index - head < maxRun;
		if (adjacent && item.indexCount != next.items[head].indexCount)
			++coverage.mesh;
		const bool joins = adjacent && item.indexCount == next.items[head].indexCount && Compatible(last, call);
		if (!joins)
			head = index;
		// Leave small singletons inactive until a second compatible mesh arrives.
		if (joins || (MeshInstancing::occlusion && item.indexCount >= minSoloIndices)) {
			auto& count = next.items[head].batchSize;
			if (!count) {
				if (joins && item.indexCount < minSoloIndices)
					--coverage.undersized;
				next.starts.emplace(next.identities[head], head);
			}
			count = index - head + 1;
		} else if (item.indexCount < minSoloIndices)
			++coverage.undersized;
		last = call;
		if (!stats.dispatched)
			return false;

		if (run.size) {
			const auto at = run.first + run.size;
			if (!joins || identity != prev.identities[at] || !item.Matches(prev.items[at]))
				Flush(false);
		}
		if (!run.size) {
			const auto it = prev.starts.find(identity);
			if (it == prev.starts.end())
				return false;
			run.first = it->second;
			const auto& first = prev.items[run.first];
			if (!item.Matches(first) || (first.batchSize == 1 ? !stats.liveDepth : !MeshInstancing::enabled)) {
				++coverage.changed;
				return false;
			}
		}
		run.passes[run.size++] = call;
		if (run.size == prev.items[run.first].batchSize)
			Flush(true);
		return true;
	}
}
