#pragma once

#include "Feature.h"
#include "I18n/I18n.h"

/**
 * @brief Releases video memory the game holds without using it.
 *
 * Idle render targets: the engine creates its whole render target list at full size at boot,
 * whether or not anything ever draws to it. Targets this mod does not address by name are swapped
 * for one-pixel stand-ins and rebuilt at full size the first time something writes to them. A
 * target in use costs one texture creation; a target that is never used costs one pixel.
 *
 * Cell purge: when free video memory falls under a reserve, the cells the game keeps buffered but
 * is not drawing are released, on the main thread.
 */
struct VRAMSaver : Feature
{
	std::string GetName() override { return "VRAM Saver"; }
	std::string GetDisplayName() override { return T("feature.vram_saver.name", "VRAM Saver"); }
	std::string GetShortName() override { return "VRAMSaver"; }
	std::string_view GetCategory() const override { return FeatureCategories::kUtility; }
	/** @brief Starts enabled even while in beta. */
	bool IsDisabledByDefault() const override { return false; }

	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.vram_saver.description", "Releases video memory the game holds without using it."),
			{ T("feature.vram_saver.key_feature_1", "Render targets nothing draws to are held at one pixel until first use"),
				T("feature.vram_saver.key_feature_2", "Buffered cells are released when video memory runs short") }
		};
	}

	/** @brief Swaps idle engine render targets for stand-ins, after every feature has set up. */
	void PostSetupResources() override;
	/** @brief Per frame: checks the video memory budget and queues a cell purge when it is short. */
	void Reset() override;

	void RestoreDefaultSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;
	void DrawSettings() override;

	struct Settings
	{
		bool ShrinkIdleTargets = true;
		bool PurgeCells = true;
		uint32_t ReserveMiB = 1024;
		uint32_t PurgeCooldownSeconds = 120;
	} settings;

private:
	using Clock = std::chrono::steady_clock;

	void ClampSettings();
	void QueuePurge(Clock::time_point a_now);

	Clock::time_point nextCheck{};
	Clock::time_point lastPurge{};
	Clock::time_point measureAt{};
	uint64_t videoUsage = 0;
	uint64_t videoBudget = 0;
	uint64_t usageBeforePurge = 0;
	// Multiplies the cooldown while purges free too little to be worth their reload cost.
	uint32_t backoff = 1;
	bool purgePending = false;
	// Negative until a purge has been measured.
	float lastFreedMiB = -1.0f;
};
