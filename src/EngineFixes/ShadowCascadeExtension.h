#pragma once

#include "EngineFix.h"

/**
 * @brief Extends the engine's directional shadow cascade support so iNumSplits:Display 1..4 all work.
 *
 * Vanilla background (see docs/development/shadow-cascade-pipeline.md for the full RE):
 * - BSShadowDirectionalLight ends with two hard 3-slot arrays (startSplitDistances @0x598,
 *   endSplitDistances @0x5A4) followed by the sun-interpolation timer @0x5B0. With
 *   iNumSplits=4 the engine's uncapped cascade loop writes start[3] over end[0] and end[3]
 *   over the sun timer, collapsing cascade selection and re-snapping the sun every frame.
 * - iNumSplits=0 creates the shadowmap depth-stencil arrays with ArraySize=0; the failed
 *   CreateTexture2D is never checked and the null depth view crashes on first use.
 *
 * The fix (SE/AE only; VR keeps the vanilla 3-cascade limit):
 * 1. Enlarges the BSShadowDirectionalLight allocation from 0x5B8 to 0x5D8 and re-points
 *    every engine instruction that touches the split-distance arrays to relocated 4-slot
 *    arrays at +0x5B8 (start) / +0x5C8 (end), past the sun timer instead of before it.
 *    Every patch site is byte-verified against the expected instruction first; any mismatch
 *    (unknown executable build) aborts all patching and falls back to a 3-cascade clamp.
 * 2. Clamps iNumSplits:Display to [1..4] ([1..3] when unpatched/VR) so ArraySize=0 can
 *    never reach render target creation and the split arrays can never overflow.
 * 3. Post-hooks the engine's volumetric-lighting shadow constant writer, which vanilla caps
 *    at min(count,2) cascade matrices while its shader selects up to 3, and which reads the
 *    "furthest split" constant from stale memory whenever count >= 3. The hook writes the
 *    missing third cascade matrix and correct split constants (VL itself stays 3-cascade;
 *    with 4 cascades its fog shadow range ends at cascade 2's far plane).
 *
 * The shadow mask and CS feature shaders read the full 4-cascade data from the t98
 * structured buffer uploaded by Deferred::CopyShadowLightData.
 */
struct ShadowCascadeExtension : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadow Cascade Extension"; }

	/** @brief Verifies and applies the cascade patches, hooks, and INI clamp. */
	void Install() override;

	static constexpr uint32_t kVanillaMaxCascades = 3;
	static constexpr uint32_t kExtendedMaxCascades = 4;

	// Relocated 4-slot split-distance arrays inside the enlarged allocation.
	static constexpr uint32_t kRelocatedStartOffset = 0x5B8;
	static constexpr uint32_t kRelocatedEndOffset = 0x5C8;
	static constexpr uint32_t kVanillaAllocSize = 0x5B8;
	static constexpr uint32_t kExtendedAllocSize = 0x5D8;

	/** @brief True when the split-array relocation patches are live (4 cascades supported). */
	static bool Extended() { return extended; }

	/** @brief Highest cascade count the engine can currently run with. */
	static uint32_t MaxCascades() { return extended ? kExtendedMaxCascades : kVanillaMaxCascades; }

	/**
	 * @brief Clamps iNumSplits:Display to [1..MaxCascades()].
	 *
	 * Called at install time and again from the renderer-init hook so the clamp is in
	 * force before the shadowmap depth-stencil arrays are created and before the
	 * ShadowSceneNode constructs the directional light.
	 */
	static void ClampINISetting();

	/**
	 * @brief Copies the directional light's split distances into 4-wide arrays.
	 *
	 * Reads the relocated arrays when the patches are live, the vanilla (or VR) layout
	 * otherwise. Entries past the cascade count repeat the last valid value so shaders
	 * can index [3] unconditionally.
	 *
	 * @return The cascade count clamped to [1..4], or 0 if the light is null.
	 */
	static uint32_t GetSplitDistances(RE::BSShadowDirectionalLight* a_light, float (&a_start)[4], float (&a_end)[4]);

	/**
	 * @brief Engine formula converting a world-space split distance to the post-projection
	 * depth compared against by the shadow mask and volumetric lighting shaders.
	 */
	static float WorldDistanceToShadowMapDepth(float a_distance, float a_near, float a_far)
	{
		const float denom = a_distance * (a_far - a_near);
		if (denom <= 0.0f)
			return 1.0f;
		return (a_distance * a_far - a_far * a_near) / denom;
	}

	/**
	 * @brief Highest cascade count that can be applied at runtime without reallocation.
	 *
	 * When the extension patches are live the engine boots allocated for 4 cascades
	 * (descriptors, ShadowSceneNode queue, depth-stencil slices), so the full [1..4]
	 * range is live-switchable. Otherwise the limit is whatever count the engine booted
	 * with: growing past it would index past the boot-sized ShadowSceneNode queue.
	 */
	static uint32_t RuntimeMaxCascades()
	{
		return bootCascadeCount != 0 ? std::min(bootCascadeCount, kExtendedMaxCascades) : MaxCascades();
	}

	/**
	 * @brief Applies the iNumSplits:Display setting to the live directional light.
	 *
	 * Every per-frame engine loop (camera update, accumulation, rendering, constant
	 * upload) iterates BSShadowLight::shadowMapCount, so writing the field switches the
	 * active cascade count instantly. Descriptors stay allocated at the boot maximum;
	 * shrunk counts simply leave the extra descriptors idle.
	 *
	 * MUST be called at the frame boundary (the Present hook): shadow accumulation runs
	 * at the top of Main::Draw, so a mid-frame count change strands accumulated render
	 * passes in shrunk cascades - they dangle when the pass pool recycles and rendering
	 * them after a later grow is a use-after-free.
	 */
	static void EnforceCascadeCount();

	/**
	 * @brief Per-cascade fade-in weight in [0,1] (1 = fully faded in).
	 *
	 * Uploaded to the t98 buffer by Deferred::CopyShadowLightData and consumed by the
	 * shadow shaders to ramp a freshly-activated cascade's shadows in when iNumSplits is
	 * raised. Defaults to all-1 (no fade) so directional shadows are never accidentally
	 * suppressed before EnforceCascadeCount has run.
	 */
	static void GetCascadeFade(float (&a_out)[4])
	{
		for (int i = 0; i < 4; i++)
			a_out[i] = cascadeFade[i];
	}

	/**
	 * @brief RAII: forces iNumSplits:Display to the extended boot maximum for a scope.
	 *
	 * Wrapped around the engine's render-target creation so the shadowmap depth-stencil
	 * arrays always allocate 4 slices when the extension is active, independent of the
	 * user's current cascade count. No-op when the extension patches are not live.
	 */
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
	/** @brief One displacement rewrite (or full-instruction replacement) at a known engine instruction. */
	struct PatchSite
	{
		uint32_t funcOffset;               ///< Instruction offset from the function entry.
		std::vector<uint8_t> expected;     ///< Full expected instruction bytes (verification).
		uint32_t dispOffset;               ///< Offset of the disp32/imm32 inside the instruction.
		uint32_t oldValue;                 ///< Expected current disp32/imm32 (redundant check).
		uint32_t newValue;                 ///< Replacement disp32/imm32.
		std::vector<uint8_t> replacement;  ///< When non-empty (same length as expected): full instruction rewrite instead of the disp32 write.
	};

	struct FunctionPatch
	{
		REL::RelocationID function;
		std::vector<PatchSite> sites;
	};

	/** @brief Returns the per-runtime patch tables (verified against 1.5.97 / 1.6.1170). */
	static std::vector<FunctionPatch> GetPatchTable();

	/** @brief memcmp-verifies every site, then applies all displacement writes. */
	static bool VerifyAndApplyPatches(const std::vector<FunctionPatch>& a_patches);

	// Thunk on ShadowSceneNode::ctor's call to BSShadowDirectionalLight::ctor: clamps the
	// cascade count and zeroes the relocated arrays in the enlarged allocation.
	struct ShadowSceneNode_ctor_CreateDirLight
	{
		static RE::BSShadowDirectionalLight* thunk(void* a_memory, uint32_t a_count);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Post-hook on the volumetric-lighting shadow constant writer (both call sites on AE,
	// single site on SE): fixes the missing cascade-2 matrix and stale split constants.
	struct VolumetricLighting_WriteShadowConstants
	{
		static void thunk(void* a_context, RE::NiCamera* a_camera);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/** @brief Writes cascade-2 VL constants after the engine's 2-cascade writer ran. */
	static void FixupVolumetricLightingConstants();

	static inline bool extended = false;
	/// Cascade count the engine allocated for at boot (captured on the first
	/// EnforceCascadeCount call; 4 when the extension patches are live).
	static inline uint32_t bootCascadeCount = 0;

	/// Seconds a newly-activated cascade takes to ramp from lit to full shadow.
	static constexpr float kCascadeFadeDuration = 0.25f;
	/// Per-cascade fade-in weight; default 1 so shadows are full until a grow starts a ramp.
	static inline float cascadeFade[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
};
