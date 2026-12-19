#include "ImGuiCursorDetector.h"

namespace
{
	constexpr size_t kMaxWatchedBuffers = 8;
	constexpr UINT kMaxBufferSize = 16u << 20;

	// ImGui's vertex, unchanged since its first Direct3D 11 backend
	struct Vertex
	{
		ImVec2 position;
		ImVec2 uv;
		uint32_t color;
	};
	static_assert(sizeof(Vertex) == 20);

	// FONT_ATLAS_DEFAULT_TEX_CURSOR_DATA in imgui_draw.cpp. Both diagonal resize cursors are 17x17.
	struct Shape
	{
		ImGuiMouseCursor type;
		ImVec2 size;
		ImVec2 offset;
	};
	constexpr Shape kShapes[] = {
		{ ImGuiMouseCursor_Arrow, { 12, 19 }, { 0, 0 } },
		{ ImGuiMouseCursor_TextInput, { 7, 16 }, { 1, 8 } },
		{ ImGuiMouseCursor_ResizeAll, { 23, 23 }, { 11, 11 } },
		{ ImGuiMouseCursor_ResizeNS, { 9, 23 }, { 4, 11 } },
		{ ImGuiMouseCursor_ResizeEW, { 23, 9 }, { 11, 4 } },
		{ ImGuiMouseCursor_ResizeAll, { 17, 17 }, { 8, 8 } },
		{ ImGuiMouseCursor_Hand, { 17, 22 }, { 5, 0 } },
		{ ImGuiMouseCursor_NotAllowed, { 13, 15 }, { 6, 7 } },
	};

	bool Near(float a, float b)
	{
		return std::abs(a - b) < 0.1f;
	}

	bool Near(const ImVec2& a, const ImVec2& b)
	{
		return Near(a.x, b.x) && Near(a.y, b.y);
	}
}

ImGuiCursorDetector::WatchedBuffer* ImGuiCursorDetector::Watched(ID3D11Resource* a_resource)
{
	for (auto& watched : buffers)
		if (watched.buffer.get() == a_resource)
			return &watched;
	return nullptr;
}

void ImGuiCursorDetector::OnMap(ID3D11Resource* a_resource, D3D11_MAP a_mapType, D3D11_MAPPED_SUBRESOURCE* a_mapped)
{
	auto* watched = buffers.empty() ? nullptr : Watched(a_resource);
	if (!watched || !a_mapped)
		return;
	watched->valid = false;
	if (a_mapType == D3D11_MAP_WRITE_DISCARD)
		watched->mapped = std::exchange(a_mapped->pData, watched->data.data());
}

void ImGuiCursorDetector::OnUnmap(ID3D11Resource* a_resource)
{
	auto* watched = buffers.empty() ? nullptr : Watched(a_resource);
	if (!watched || !watched->mapped)
		return;
	std::memcpy(std::exchange(watched->mapped, nullptr), watched->data.data(), watched->data.size());
	watched->valid = true;
}

std::optional<ImGuiCursorDetector::Cursor> ImGuiCursorDetector::Find(ID3D11DeviceContext* a_context, INT a_baseVertex)
{
	winrt::com_ptr<ID3D11Buffer> buffer;
	UINT stride = 0;
	UINT offset = 0;
	a_context->IAGetVertexBuffers(0, 1, buffer.put(), &stride, &offset);
	if (!buffer || stride != sizeof(Vertex) || a_baseVertex < 0)
		return std::nullopt;

	auto* watched = Watched(buffer.get());
	if (!watched) {
		D3D11_BUFFER_DESC desc{};
		buffer->GetDesc(&desc);
		if (desc.Usage != D3D11_USAGE_DYNAMIC || desc.ByteWidth > kMaxBufferSize)
			return std::nullopt;
		if (buffers.size() == kMaxWatchedBuffers && !buffers.front().mapped)
			buffers.erase(buffers.begin());
		if (buffers.size() < kMaxWatchedBuffers)
			buffers.push_back({ .buffer = std::move(buffer), .data = std::vector<uint8_t>(desc.ByteWidth) });
		return std::nullopt;
	}

	std::array<Vertex, 16> vertices;
	const size_t start = offset + static_cast<size_t>(a_baseVertex) * sizeof(Vertex);
	if (!watched->valid || start + sizeof(vertices) > watched->data.size())
		return std::nullopt;
	std::memcpy(vertices.data(), watched->data.data() + start, sizeof(vertices));

	std::rotate(buffers.begin() + (watched - buffers.data()), buffers.begin() + (watched - buffers.data()) + 1, buffers.end());

	// Corners 0 and 2 of each image are its top left and bottom right
	const auto& firstShadow = vertices[0];
	const auto& secondShadow = vertices[4];
	const auto& border = vertices[8];
	const auto& fill = vertices[12];
	const float scale = secondShadow.position.x - firstShadow.position.x;
	if (!(scale > 0.0f) || !Near(border.position, fill.position) ||
		!Near(firstShadow.position, { border.position.x + scale, border.position.y }) ||
		!Near(secondShadow.position, { border.position.x + scale * 2.0f, border.position.y }) ||
		std::memcmp(&firstShadow.uv, &border.uv, sizeof(ImVec2)) != 0 || std::memcmp(&secondShadow.uv, &border.uv, sizeof(ImVec2)) != 0)
		return std::nullopt;

	const ImVec2 size{ (vertices[10].position.x - border.position.x) / scale, (vertices[10].position.y - border.position.y) / scale };
	for (int image = 0; image < 4; ++image) {
		const auto& topLeft = vertices[image * 4].position;
		const auto& bottomRight = vertices[image * 4 + 2].position;
		if (!Near({ (bottomRight.x - topLeft.x) / scale, (bottomRight.y - topLeft.y) / scale }, size))
			return std::nullopt;
	}
	for (const auto& shape : kShapes)
		if (Near(shape.size, size))
			return Cursor{ shape.type, { border.position.x + shape.offset.x, border.position.y + shape.offset.y } };
	return std::nullopt;
}
