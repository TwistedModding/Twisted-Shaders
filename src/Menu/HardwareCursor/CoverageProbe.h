#pragma once

#include <array>
#include <d3d11.h>
#include <vector>
#include <winrt/base.h>

/**
 * @brief Tells whether anything is drawn over the game's pointer after its own layer.
 *
 * Copies the pixels under the pointer after that layer and again from the finished frame, and compares them a few
 * frames later without waiting for the GPU.
 */
class CoverageProbe
{
public:
	/** @brief Sets which pixels count: the alpha of an RGBA image and the pixel in it that points. */
	void SetShape(const std::vector<uint8_t>& rgba, int width, int height, int hotspotX, int hotspotY);

	/** @brief Copies the pixels at the pointer. Call once the pointer's layer is drawn. */
	void Begin(ID3D11Texture2D* target, int pointerX, int pointerY);

	/** @brief Copies the same pixels from the finished frame and takes in the comparisons that have arrived. */
	void End();

	/** @brief True until a few comparisons in a row have found nothing over the pointer. */
	bool IsCovered() const { return clearFrames < kClearFrames; }

	/** @brief Counts the pointer as covered until it is found clear again. */
	void Reset() { clearFrames = 0; }

private:
	static constexpr int kClearFrames = 3;

	struct Slot
	{
		winrt::com_ptr<ID3D11Texture2D> before;
		winrt::com_ptr<ID3D11Texture2D> after;
		D3D11_BOX box{};
		int shapeX = 0;
		int shapeY = 0;
		bool pending = false;
	};

	bool Prepare(Slot& slot, const D3D11_TEXTURE2D_DESC& target) const;
	/** @brief Compares a slot's copies. Returns false while they are still on their way. */
	bool Compare(Slot& slot);

	std::array<Slot, 4> slots;
	size_t next = 0;
	winrt::com_ptr<ID3D11Texture2D> current;  // target between Begin and End
	std::vector<bool> shape;
	int shapeWidth = 0;
	int shapeHeight = 0;
	int hotspotX = 0;
	int hotspotY = 0;
	int clearFrames = 0;
};
