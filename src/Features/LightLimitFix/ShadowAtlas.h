#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <set>

/**
 * @brief Divides square pages into square tiles whose side is the page's, or a half, quarter or eighth of it.
 *
 * Knows nothing about the engine or the GPU.
 */
class ShadowAtlas
{
public:
	static constexpr uint32_t kLevels = 4;

	/** @brief A tile's place, in units of its own size. */
	struct Tile
	{
		uint32_t page = 0;
		uint32_t y = 0;
		uint32_t x = 0;
		uint32_t level = 0;  ///< Halvings of the page's side

		auto operator<=>(const Tile&) const = default;
		float Scale() const { return 1.0f / static_cast<float>(1u << level); }
	};

	/** @brief Empties the atlas. @param a_levels Tile sizes in use, 1 for whole pages only. */
	void Reset(uint32_t a_pages, uint32_t a_levels)
	{
		pages = a_pages;
		levels = a_levels < 1 ? 1 : (a_levels > kLevels ? kLevels : a_levels);
		for (auto& tiles : free)
			tiles.clear();
		for (uint32_t page = 0; page < a_pages; ++page)
			free[0].insert({ page, 0, 0, 0 });
	}

	/** @brief Takes a tile, splitting the smallest free one that is large enough. */
	std::optional<Tile> Allocate(uint32_t a_level)
	{
		if (a_level >= levels)
			return std::nullopt;
		auto& tiles = free[a_level];
		if (tiles.empty()) {
			const auto parent = a_level ? Allocate(a_level - 1) : std::nullopt;
			if (!parent)
				return std::nullopt;
			for (uint32_t i = 0; i < 4; ++i)
				tiles.insert({ parent->page, parent->y * 2 + i / 2, parent->x * 2 + i % 2, a_level });
		}
		return tiles.extract(tiles.begin()).value();
	}

	/** @brief Returns a tile and joins it with its free neighbours. */
	void Free(Tile a_tile)
	{
		while (a_tile.level) {
			const Tile corner{ a_tile.page, a_tile.y & ~1u, a_tile.x & ~1u, a_tile.level };
			std::array<Tile, 4> siblings;
			bool whole = true;
			for (uint32_t i = 0; i < 4; ++i) {
				siblings[i] = { corner.page, corner.y + i / 2, corner.x + i % 2, corner.level };
				whole &= siblings[i] == a_tile || free[a_tile.level].contains(siblings[i]);
			}
			if (!whole)
				break;
			for (const auto& sibling : siblings)
				free[a_tile.level].erase(sibling);
			a_tile = { corner.page, corner.y / 2, corner.x / 2, corner.level - 1 };
		}
		free[a_tile.level].insert(a_tile);
	}

	uint32_t Pages() const { return pages; }
	uint32_t Levels() const { return levels; }
	/** @brief Share of the atlas in use, from 0 to 1. */
	float Occupancy() const
	{
		float unused = 0;
		for (uint32_t level = 0; level < kLevels; ++level)
			unused += static_cast<float>(free[level].size()) / static_cast<float>(1u << (2 * level));
		return pages ? 1.0f - unused / static_cast<float>(pages) : 0.0f;
	}

private:
	uint32_t pages = 0;
	uint32_t levels = 1;
	std::array<std::set<Tile>, kLevels> free;
};
