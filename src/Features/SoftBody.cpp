#include "SoftBody.h"

#include <imgui.h>

#include "../I18n/I18n.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.soft_body."

namespace
{
	// Mirrors SoftBody::Vertices in SoftBody.hlsli
	constexpr UINT kVertexSlot = 121;
}

struct SoftBody::Hooks
{
	template <RE::BSShader::Type>
	struct SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			func(a_shader, a_pass, a_renderFlags);
			globals::features::softBody.BeginDraw(a_pass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <RE::BSShader::Type>
	struct RestoreGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			globals::features::softBody.EndDraw();
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <RE::BSShader::Type Type>
	static void Install(REL::VariantID a_vtable)
	{
		stl::write_vfunc<0x6, SetupGeometry<Type>>(a_vtable);
		stl::write_vfunc<0x7, RestoreGeometry<Type>>(a_vtable);
	}
};

void SoftBody::DrawSettings()
{
	if (publishing)
		ImGui::Text("%s", std::vformat(T(TKEY("status_active"), "Soft body plugin connected. Shapes published: {}"), std::make_format_args(publishedShapes)).c_str());
	else
		ImGui::Text("%s", T(TKEY("status_idle"), "No soft body plugin is publishing. This feature is idle."));
}

void SoftBody::PostPostLoad()
{
	wchar_t name[64];
	swprintf_s(name, SOFTBODY_MAPPING_FORMAT, GetCurrentProcessId());
	if (const HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, SOFTBODY_MAPPING_SIZE, name))
		shared = static_cast<SoftbodyShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, SOFTBODY_MAPPING_SIZE));
	if (!shared) {
		logger::warn("[Soft Body] Could not open the shared block (error {}); the feature stays idle", GetLastError());
		return;
	}

	Hooks::Install<RE::BSShader::Type::Lighting>(RE::VTABLE_BSLightingShader[0]);
	Hooks::Install<RE::BSShader::Type::Utility>(RE::VTABLE_BSUtilityShader[0]);
	Hooks::Install<RE::BSShader::Type::Effect>(RE::VTABLE_BSEffectShader[0]);
	shared->consumer_version = SOFTBODY_VERSION;
	logger::info("[Soft Body] Installed hooks - BSLightingShader, BSUtilityShader and BSEffectShader Setup/RestoreGeometry");
}

void SoftBody::BeginFrame()
{
	directory = nullptr;

	// Offsets go in every pass that draws a shape or in none, so all three vertex shaders must be replaced
	auto* state = globals::state;
	const bool replaced = globals::shaderCache->IsEnabled() && state->enableVShaders &&
	                      state->ShaderEnabled(RE::BSShader::Type::Lighting) &&
	                      state->ShaderEnabled(RE::BSShader::Type::Utility) &&
	                      state->ShaderEnabled(RE::BSShader::Type::Effect);
	if (replaced && shared->magic == SOFTBODY_MAGIC && shared->version == SOFTBODY_VERSION)
		directory = shared->directory;

	publishing = directory != nullptr;
	publishedShapes = publishing ? directory->count : 0;
	slots.resize(publishedShapes);
	if (publishing) {
		// From the second frame a directory is drawn in, nothing has moved and the previous offsets are the offsets
		repeated = directory->frame == shared->consumer_frame;
		shared->consumer_frame = directory->frame;
	}
}

void SoftBody::BeginDraw(const RE::BSRenderPass* a_pass)
{
	if (const uint current = globals::state->frameCount; frame != current) {
		frame = current;
		BeginFrame();
	}
	if (!directory)
		return;

	const void* geometry = a_pass->geometry;
	const auto* entries = directory->entries;
	const auto* entriesEnd = entries + directory->count;
	const auto* entry = std::lower_bound(entries, entriesEnd, geometry,
		[](const SoftbodyEntry& a_entry, const void* a_geometry) { return std::less<const void*>{}(a_entry.geometry, a_geometry); });
	if (entry == entriesEnd || entry->geometry != geometry || (entry->flags & SOFTBODY_ENTRY_REST) || !entry->vertices || !entry->vertex_count)
		return;

	auto& slot = slots[entry - entries];
	const size_t byteSize = sizeof(SoftbodyVertex) * entry->vertex_count;
	if (slot.vertexCount != entry->vertex_count) {
		slot = {};
		slot.buffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<SoftbodyVertex>(entry->vertex_count, true), entry->vertex_count, "SoftBody::Vertices");
		slot.buffer->CreateSRV();
		slot.vertexCount = entry->vertex_count;
	}
	if (slot.published != directory->frame || slot.settled != repeated) {
		if (repeated) {
			std::vector<SoftbodyVertex> still(entry->vertices, entry->vertices + entry->vertex_count);
			for (auto& vertex : still)
				std::copy_n(vertex.offset, 3, vertex.previous_offset);
			slot.buffer->Update(still.data(), byteSize);
		} else {
			slot.buffer->Update(entry->vertices, byteSize);
		}
		slot.published = directory->frame;
		slot.settled = repeated;
	}

	ID3D11ShaderResourceView* srv = slot.buffer->SRV();
	globals::d3d::context->VSSetShaderResources(kVertexSlot, 1, &srv);
	bound = true;
}

void SoftBody::EndDraw()
{
	if (!bound)
		return;
	ID3D11ShaderResourceView* srv = nullptr;
	globals::d3d::context->VSSetShaderResources(kVertexSlot, 1, &srv);
	bound = false;
}

#undef I18N_KEY_PREFIX
