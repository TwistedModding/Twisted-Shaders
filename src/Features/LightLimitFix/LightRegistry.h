#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

/**
 * @brief Gives every light a slot it keeps for as long as it is submitted, and finds which slots changed each frame.
 *
 * Keys are only compared, never dereferenced, so a light may be freed at any time. Knows nothing about the engine or the
 * GPU. An empty slot holds a zeroed record.
 */
template <class Record>
class LightRegistry
{
	static_assert(std::is_trivially_copyable_v<Record>);

public:
	struct Range
	{
		uint32_t first = 0;
		uint32_t count = 0;
		bool operator==(const Range&) const = default;
	};

	struct Statistics
	{
		uint32_t registered = 0;
		uint32_t added = 0;
		uint32_t updated = 0;
		uint32_t removed = 0;
		uint32_t rejected = 0;  ///< Submitted while every slot was taken
		uint32_t uploaded = 0;  ///< Slots covered by the ranges
	};

	/** @brief Unchanged slots an upload may run over to join two changed ones. */
	static constexpr uint32_t kMergeGap = 8;
	/** @brief More ranges than this are joined into one. */
	static constexpr size_t kMaxRanges = 32;

	explicit LightRegistry(uint32_t a_maxSlots) :
		maxSlots(a_maxSlots) {}

	void BeginFrame()
	{
		++frame;
		changed.clear();
		statistics = {};
	}

	/** @brief Adds or refreshes a light. @return Its slot, or nothing when every slot is taken. */
	std::optional<uint32_t> Submit(uint64_t a_key, const Record& a_record)
	{
		if (const auto known = slotOf.find(a_key); known != slotOf.end()) {
			const auto slot = known->second;
			owners[slot].frame = frame;
			if (std::memcmp(&records[slot], &a_record, sizeof(Record)) != 0) {
				records[slot] = a_record;
				changed.push_back(slot);
				++statistics.updated;
			}
			return slot;
		}
		const auto slot = TakeSlot();
		if (!slot) {
			++statistics.rejected;
			return std::nullopt;
		}
		slotOf.emplace(a_key, *slot);
		owners[*slot] = { a_key, frame, true };
		records[*slot] = a_record;
		changed.push_back(*slot);
		++statistics.added;
		return slot;
	}

	/** @brief True when the key was already submitted this frame. */
	bool IsSubmitted(uint64_t a_key) const
	{
		const auto known = slotOf.find(a_key);
		return known != slotOf.end() && owners[known->second].frame == frame;
	}

	/** @brief Removes lights that were not submitted this frame. @return The slots to upload, ascending. */
	std::span<const Range> EndFrame()
	{
		for (uint32_t slot = 0; slot < owners.size(); ++slot) {
			auto& owner = owners[slot];
			if (!owner.used || owner.frame == frame)
				continue;
			slotOf.erase(owner.key);
			owner = {};
			records[slot] = {};
			firstFree = std::min(firstFree, slot);
			changed.push_back(slot);
			++statistics.removed;
		}
		BuildRanges();
		// The removed slots at the end are uploaded all the same: a later light may leave them empty below its own
		while (!owners.empty() && !owners.back().used)
			owners.pop_back();
		statistics.registered = static_cast<uint32_t>(slotOf.size());
		return ranges;
	}

	/** @brief Slots in use, counted up to the last one taken. */
	uint32_t Count() const { return static_cast<uint32_t>(owners.size()); }
	/** @brief Every record, including those of slots past Count that were in use before. */
	std::span<const Record> Records() const { return records; }
	const Statistics& GetStatistics() const { return statistics; }

private:
	struct Owner
	{
		uint64_t key = 0;
		uint64_t frame = 0;
		bool used = false;
	};

	std::optional<uint32_t> TakeSlot()
	{
		while (firstFree < owners.size() && owners[firstFree].used)
			++firstFree;
		if (firstFree >= maxSlots)
			return std::nullopt;
		const auto slot = firstFree++;
		if (slot >= owners.size())
			owners.resize(slot + 1);
		if (slot >= records.size())
			records.resize(slot + 1);
		return slot;
	}

	void BuildRanges()
	{
		ranges.clear();
		std::ranges::sort(changed);
		for (const auto slot : changed) {
			if (!ranges.empty() && slot <= ranges.back().first + ranges.back().count + kMergeGap)
				ranges.back().count = std::max(ranges.back().count, slot + 1 - ranges.back().first);
			else
				ranges.push_back({ slot, 1 });
		}
		if (ranges.size() > kMaxRanges)
			ranges = { { changed.front(), changed.back() + 1 - changed.front() } };
		for (const auto& range : ranges)
			statistics.uploaded += range.count;
	}

	uint32_t maxSlots;
	uint32_t firstFree = 0;
	uint64_t frame = 0;
	std::vector<Record> records;
	std::vector<Owner> owners;
	std::unordered_map<uint64_t, uint32_t> slotOf;
	std::vector<uint32_t> changed;
	std::vector<Range> ranges;
	Statistics statistics;
};
