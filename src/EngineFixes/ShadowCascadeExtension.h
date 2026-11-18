#pragma once

#include "EngineFix.h"

/**
 * @brief Makes iNumSplits:Display 1..4 all work, switchable while playing.
 *
 * Vanilla (see docs/development/shadow-cascade-pipeline.md):
 * - BSShadowDirectionalLight ends with two 3-slot arrays (startSplitDistances @0x598,
 *   endSplitDistances @0x5A4) followed by the sun interpolation timer @0x5B0. With
 *   iNumSplits=4 the engine's uncapped cascade loop writes start[3] over end[0] and end[3]
 *   over the timer, collapsing cascade selection and re-snapping the sun every frame.
 * - iNumSplits=0 creates the shadowmap depth-stencil arrays with ArraySize=0; the failed
 *   CreateTexture2D is never checked and the null depth view crashes on first use.
 * - The volumetric lighting constant writer fills only two cascade matrices while its
 *   shader selects up to three, and reads its furthest-split constant out of bounds
 *   whenever the count is 3 or more.
 *
 * The fix enlarges the light's allocation and re-points every engine instruction that
 * touches the split arrays to 4-slot arrays behind the timer. Every site is checked
 * against the expected instruction first; on any mismatch nothing is patched and the
 * count is limited to the vanilla 3. With the patches live the engine boots allocated
 * for 4 cascades, so the count can change at runtime without reallocating anything.
 */
struct ShadowCascadeExtension : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Cascade Extension"; }

	/** @brief Verifies and applies the cascade patches, hooks and INI clamp. */
	void Install() override;

	static constexpr uint32_t kVanillaMaxCascades = 3;
	static constexpr uint32_t kExtendedMaxCascades = 4;

	/** @brief True when the split-array relocation patches are live (4 cascades supported). */
	static bool Extended() { return extended; }

	/** @brief Highest cascade count the engine supports with the current patch state. */
	static uint32_t MaxCascades() { return extended ? kExtendedMaxCascades : kVanillaMaxCascades; }

	/**
	 * @brief Highest cascade count that can be applied at runtime without reallocation.
	 *
	 * 4 with the patches live. Otherwise the count the engine booted with, since growing
	 * past it would index past the boot-sized descriptor array and shadowmap queue.
	 */
	static uint32_t RuntimeMaxCascades() { return bootCascadeCount != 0 ? std::min(bootCascadeCount, kExtendedMaxCascades) : MaxCascades(); }

	/** @brief The iNumSplits:Display setting, or nullptr if the engine has not registered it. */
	static RE::Setting* GetSetting();

	/**
	 * @brief Clamps iNumSplits:Display to [1..MaxCascades()].
	 *
	 * The game reads its INIs after plugins install, so this also runs right before the
	 * engine sizes the shadowmap depth-stencil arrays.
	 */
	static void ClampSetting();

	/** @brief Writes the current iNumSplits:Display value to the INI that owns it. */
	static void SaveSetting();

	/**
	 * @brief Copies the directional light's split distances into 4-wide arrays.
	 *
	 * Entries past the cascade count repeat the last valid value so shaders can index any lane.
	 *
	 * @return The cascade count in [1..4], or 0 if the light is null or has no cascades.
	 */
	static uint32_t GetSplitDistances(RE::BSShadowDirectionalLight* a_light, float (&a_start)[4], float (&a_end)[4]);

	/** @brief Engine formula converting a view-space split distance to the post-projection depth the shadow mask compares against. */
	static float WorldDistanceToShadowMapDepth(float a_distance, float a_near, float a_far)
	{
		const float denom = a_distance * (a_far - a_near);
		return denom <= 0.0f ? 1.0f : (a_distance * a_far - a_far * a_near) / denom;
	}

	/**
	 * @brief Applies iNumSplits:Display to the live directional light and advances the cascade fade.
	 *
	 * Must run at the frame boundary (the Present hook). Shadow accumulation runs at the top
	 * of Main::Draw, so a mid-frame change strands accumulated render passes in the dropped
	 * cascades; they dangle once the pass pool recycles and rendering them after a later
	 * grow is a use-after-free.
	 */
	static void EnforceCascadeCount();

	/** @brief Per-cascade fade-in weight in [0,1]; a cascade activated by raising the count ramps up from 0. */
	static std::span<const float, kExtendedMaxCascades> GetCascadeFade() { return cascadeFade; }

	/** @brief Forces iNumSplits:Display to 4 for a scope, so render target creation always allocates the maximum. No-op when unpatched. */
	struct AllocationSizeOverride
	{
		AllocationSizeOverride();
		~AllocationSizeOverride();

		AllocationSizeOverride(const AllocationSizeOverride&) = delete;
		AllocationSizeOverride& operator=(const AllocationSizeOverride&) = delete;

	private:
		RE::Setting* setting = nullptr;
		std::int32_t savedValue = 0;
	};

private:
	// Vanilla allocation and where the 4-slot arrays live inside the enlarged one.
	static constexpr uint32_t kVanillaAllocSize = 0x5B8;
	static constexpr uint32_t kExtendedAllocSize = 0x5D8;
	static constexpr uint32_t kRelocatedStartOffset = 0x5B8;
	static constexpr uint32_t kRelocatedEndOffset = 0x5C8;

	/// One disp32/imm32 rewrite inside a known engine instruction.
	struct PatchSite
	{
		uint32_t funcOffset;            ///< Instruction offset from the function entry.
		std::vector<uint8_t> expected;  ///< The whole instruction, as it must read before patching.
		uint32_t valueOffset;           ///< Offset of the disp32/imm32 inside the instruction.
		uint32_t newValue;
	};

	struct FunctionPatch
	{
		REL::RelocationID function;
		std::vector<PatchSite> sites;
	};

	/// ShadowSceneNode constructor offsets that are handled outside the displacement table.
	struct SceneNodeCtorSites
	{
		uint32_t numSplitsRead;  ///< MOV EBP,[iNumSplits]: sizes the descriptor array and the shadowmap queue.
		uint32_t dirLightCtor;   ///< CALL BSShadowDirectionalLight::ctor.
	};

	static std::vector<FunctionPatch> GetPatchTable();
	static SceneNodeCtorSites GetSceneNodeCtorSites();
	static bool VerifyAndApplyPatches();
	static void InstallVolumetricLightingFix();
	static void FixupVolumetricLightingConstants();

	struct ShadowSceneNode_ctor_CreateDirLight
	{
		static RE::BSShadowDirectionalLight* thunk(void* a_memory, uint32_t a_count);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct VolumetricLighting_WriteShadowConstants
	{
		static void thunk(void* a_context, RE::NiCamera* a_camera);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static inline bool extended = false;
	/// Cascade count the engine allocated for at boot; 4 when the patches are live.
	static inline uint32_t bootCascadeCount = 0;

	static constexpr float kCascadeFadeDuration = 0.25f;
	static inline float cascadeFade[kExtendedMaxCascades] = { 1.0f, 1.0f, 1.0f, 1.0f };
};
