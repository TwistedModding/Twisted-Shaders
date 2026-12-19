#pragma once

#include <d3d11.h>
#include <imgui.h>
#include <optional>
#include <vector>
#include <winrt/base.h>

/**
 * @brief Recognises the draw call of the mouse cursor that another mod's copy of ImGui draws.
 *
 * ImGui draws it last, in a call of its own: two shadows, a border and a fill of the same size. The vertices of
 * buffers seen in such calls are kept in memory as they are written, so the next calls can be checked at once. The
 * last few buffers stay watched while their menus are closed, so the cursor is known as soon as one opens again.
 */
class ImGuiCursorDetector
{
public:
	struct Cursor
	{
		ImGuiMouseCursor type;
		ImVec2 position;
	};

	static constexpr UINT kIndexCount = 24;

	/** @brief Hands the caller memory to write to in place of a watched buffer. Call after a successful Map. */
	void OnMap(ID3D11Resource* resource, D3D11_MAP mapType, D3D11_MAPPED_SUBRESOURCE* mapped);

	/** @brief Writes a watched buffer's memory to the buffer. Call before Unmap. */
	void OnUnmap(ID3D11Resource* resource);

	/** @brief Returns the cursor drawn by an indexed draw of kIndexCount indices with the bound vertex buffer. */
	std::optional<Cursor> Find(ID3D11DeviceContext* context, INT baseVertex);

private:
	struct WatchedBuffer
	{
		winrt::com_ptr<ID3D11Buffer> buffer;
		std::vector<uint8_t> data;
		void* mapped = nullptr;
		bool valid = false;  // data holds what the buffer holds
	};

	WatchedBuffer* Watched(ID3D11Resource* resource);

	std::vector<WatchedBuffer> buffers;  // last used at the end
};
