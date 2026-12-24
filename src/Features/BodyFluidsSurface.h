#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace BodyFluidsSurface
{
	constexpr unsigned MaxTiles = 1024;
	constexpr unsigned MaxWords = 32768;
	constexpr unsigned TileSide = 16;
	constexpr unsigned VertexCount = (TileSide + 1) * (TileSide + 1);
	constexpr unsigned Link = 0x80000000u;

	struct Bounds
	{
		float u, v, du, dv;
	};

	inline Bounds Footprint(float u, float v, float runU, float runV, float width, float uu, float vv, float uv)
	{
		const float det = uu * vv - uv * uv;
		if (!(det > 1e-4f * uu * vv))
			return {};
		const float reach = 1.85f * width + 0.060f;
		return { u, v, reach * std::sqrt(vv / det) + std::abs(runU), reach * std::sqrt(uu / det) + std::abs(runV) };
	}

	// Shared vertices and their normal stencils must see the same kernels across tile edges.
	struct Grid
	{
		unsigned resolution;
		std::map<unsigned, std::vector<unsigned>> tiles;

		bool Add(unsigned index, unsigned fluid, Bounds a, Bounds b)
		{
			if (!(a.du > 0 && b.du > 0) || (index & ~Link) >= 2048 ||
			    !std::isfinite(a.u + a.v + a.du + a.dv + b.u + b.v + b.du + b.dv))
				return false;
			// Pack the UV support in texels above the 11-bit point index.
			const float du = std::ceil(a.du * resolution), dv = std::ceil(a.dv * resolution);
			if (!(du < 1024 && dv < 1024))
				return false;
			index |= (static_cast<unsigned>(du) << 11) | (static_cast<unsigned>(dv) << 21);
			const auto tile = [&](float uv, float border) {
				return static_cast<int>(std::clamp(uv * resolution + border, 0.0f, float(resolution - 1))) / int(TileSide);
			};
			const int left = tile(std::min(a.u - a.du, b.u - b.du), -2);
			const int right = tile(std::max(a.u + a.du, b.u + b.du), 2);
			const int top = tile(std::min(a.v - a.dv, b.v - b.dv), -2);
			const int bottom = tile(std::max(a.v + a.dv, b.v + b.dv), 2);
			if ((right - left + 1) * (bottom - top + 1) > 256)
				return false;
			for (int y = top; y <= bottom; ++y) {
				for (int x = left; x <= right; ++x) {
					auto& entries = tiles[(fluid << 16) | (unsigned(y) << 8) | unsigned(x)];
					if (tiles.size() > MaxTiles || entries.size() >= 64)
						return false;
					entries.push_back(index);
				}
			}
			return true;
		}

		bool Write(std::vector<unsigned>& words, size_t limit) const
		{
			size_t end = words.size() + 3 * tiles.size();
			for (const auto& tile : tiles)
				end += tile.second.size();
			if (end > limit || tiles.empty())
				return false;
			size_t header = words.size();
			words.resize(header + 3 * tiles.size());
			for (const auto& [key, entries] : tiles) {
				words[header++] = key;
				words[header++] = static_cast<unsigned>(words.size());
				words[header++] = static_cast<unsigned>(entries.size());
				words.insert(words.end(), entries.begin(), entries.end());
			}
			return true;
		}
	};
}
