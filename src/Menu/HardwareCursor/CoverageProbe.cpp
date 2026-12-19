#include "CoverageProbe.h"

#include "Globals.h"
#include "Utils/D3D.h"

#include <DirectXTex.h>

void CoverageProbe::SetShape(const std::vector<uint8_t>& a_rgba, int a_width, int a_height, int a_hotspotX, int a_hotspotY)
{
	shapeWidth = a_width;
	shapeHeight = a_height;
	hotspotX = a_hotspotX;
	hotspotY = a_hotspotY;
	shape.resize(static_cast<size_t>(a_width) * a_height);
	for (size_t i = 0; i < shape.size(); ++i)
		shape[i] = a_rgba[i * 4 + 3] != 0;
	slots = {};
	current = nullptr;
	Reset();
}

bool CoverageProbe::Prepare(Slot& a_slot, const D3D11_TEXTURE2D_DESC& a_target) const
{
	D3D11_TEXTURE2D_DESC desc{};
	if (a_slot.after) {
		a_slot.after->GetDesc(&desc);
		if (desc.Format == a_target.Format)
			return true;
	}
	desc = a_target;
	desc.Width = static_cast<UINT>(shapeWidth);
	desc.Height = static_cast<UINT>(shapeHeight);
	desc.MipLevels = desc.ArraySize = 1;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	a_slot.before = nullptr;
	a_slot.after = nullptr;
	if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, a_slot.before.put())) ||
		FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, a_slot.after.put()))) {
		a_slot.after = nullptr;
		return false;
	}
	Util::SetResourceName(a_slot.before.get(), "HardwareCursor::BelowPointer");
	Util::SetResourceName(a_slot.after.get(), "HardwareCursor::FinalFrame");
	return true;
}

void CoverageProbe::Begin(ID3D11Texture2D* a_target, int a_pointerX, int a_pointerY)
{
	current = nullptr;
	auto& slot = slots[next];
	if (!a_target || shape.empty() || slot.pending)
		return;

	D3D11_TEXTURE2D_DESC desc{};
	a_target->GetDesc(&desc);
	const int left = a_pointerX - hotspotX;
	const int top = a_pointerY - hotspotY;
	const int x0 = std::max(left, 0);
	const int y0 = std::max(top, 0);
	const int x1 = std::min(left + shapeWidth, static_cast<int>(desc.Width));
	const int y1 = std::min(top + shapeHeight, static_cast<int>(desc.Height));
	if (x0 >= x1 || y0 >= y1 || desc.SampleDesc.Count != 1 || !Prepare(slot, desc))
		return;

	slot.box = { static_cast<UINT>(x0), static_cast<UINT>(y0), 0, static_cast<UINT>(x1), static_cast<UINT>(y1), 1 };
	slot.shapeX = x0 - left;
	slot.shapeY = y0 - top;
	globals::d3d::context->CopySubresourceRegion(slot.before.get(), 0, 0, 0, 0, a_target, 0, &slot.box);
	current.copy_from(a_target);
}

void CoverageProbe::End()
{
	if (current) {
		auto& slot = slots[next];
		globals::d3d::context->CopySubresourceRegion(slot.after.get(), 0, 0, 0, 0, current.get(), 0, &slot.box);
		slot.pending = true;
		next = (next + 1) % slots.size();
		current = nullptr;
	}
	for (size_t i = 0; i < slots.size(); ++i) {
		auto& slot = slots[(next + i) % slots.size()];
		if (slot.pending && !Compare(slot))
			return;
	}
}

bool CoverageProbe::Compare(Slot& a_slot)
{
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE before{};
	D3D11_MAPPED_SUBRESOURCE after{};
	// The later copy arrives last
	const HRESULT result = context->Map(a_slot.after.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &after);
	if (result == DXGI_ERROR_WAS_STILL_DRAWING)
		return false;
	a_slot.pending = false;
	if (FAILED(result))
		return true;

	if (SUCCEEDED(context->Map(a_slot.before.get(), 0, D3D11_MAP_READ, 0, &before))) {
		D3D11_TEXTURE2D_DESC desc{};
		a_slot.after->GetDesc(&desc);
		const size_t pixelSize = DirectX::BitsPerPixel(desc.Format) / 8;
		const size_t width = a_slot.box.right - a_slot.box.left;
		const size_t height = a_slot.box.bottom - a_slot.box.top;
		bool covered = false;
		for (size_t y = 0; y < height && !covered; ++y) {
			const auto* rowBefore = static_cast<const uint8_t*>(before.pData) + y * before.RowPitch;
			const auto* rowAfter = static_cast<const uint8_t*>(after.pData) + y * after.RowPitch;
			for (size_t x = 0; x < width && !covered; ++x)
				covered = shape[(a_slot.shapeY + y) * shapeWidth + a_slot.shapeX + x] && std::memcmp(rowBefore + x * pixelSize, rowAfter + x * pixelSize, pixelSize) != 0;
		}
		clearFrames = covered ? 0 : std::min(clearFrames + 1, kClearFrames);
		context->Unmap(a_slot.before.get(), 0);
	}
	context->Unmap(a_slot.after.get(), 0);
	return true;
}
