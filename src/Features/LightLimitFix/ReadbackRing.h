#pragma once

#include "Buffer.h"

#include <array>
#include <cstdint>
#include <span>
#include <string>

/** @brief Reads a small buffer of uints back a few frames later, without ever waiting for the GPU. */
template <class Tag>
class ReadbackRing
{
public:
	ReadbackRing(uint32_t a_count, const char* a_name)
	{
		D3D11_BUFFER_DESC desc{};
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.ByteWidth = a_count * sizeof(uint32_t);
		for (auto& slot : slots)
			slot.buffer = std::make_unique<Buffer>(desc, nullptr, a_name);
		count = a_count;
	}

	/** @brief Copies the source for a later Poll, or skips this frame when every copy is still on its way. */
	bool Request(ID3D11Buffer* a_source, Tag a_tag)
	{
		auto& slot = slots[next];
		if (slot.pending)
			return false;
		globals::d3d::context->CopyResource(slot.buffer->resource.get(), a_source);
		slot.tag = std::move(a_tag);
		slot.pending = true;
		next = (next + 1) % slots.size();
		return true;
	}

	/** @brief Hands every copy that has arrived to a_read, oldest first. */
	template <class Read>
	void Poll(Read&& a_read)
	{
		for (size_t i = 0; i < slots.size(); ++i) {
			auto& slot = slots[(next + i) % slots.size()];
			if (!slot.pending)
				continue;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto result = globals::d3d::context->Map(slot.buffer->resource.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (result == DXGI_ERROR_WAS_STILL_DRAWING)
				return;
			slot.pending = false;
			if (FAILED(result))
				continue;
			a_read(slot.tag, std::span<const uint32_t>(static_cast<const uint32_t*>(mapped.pData), count));
			globals::d3d::context->Unmap(slot.buffer->resource.get(), 0);
		}
	}

private:
	struct Slot
	{
		std::unique_ptr<Buffer> buffer;
		Tag tag{};
		bool pending = false;
	};

	std::array<Slot, 4> slots;
	size_t next = 0;
	uint32_t count = 0;
};
