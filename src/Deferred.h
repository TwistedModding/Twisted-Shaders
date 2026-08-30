#pragma once

#include <DirectXMath.h>

#include "Buffer.h"
#include "RE/B/BSShadowDirectionalLight.h"
#include "RE/B/BSShadowLight.h"
#include "Utils/VersionedRelocation.h"

#define ALBEDO RE::RENDER_TARGETS::kINDIRECT
#define SPECULAR RE::RENDER_TARGETS::kINDIRECT_DOWNSCALED
#define REFLECTANCE RE::RENDER_TARGETS::kRAWINDIRECT
#define NORMALROUGHNESS RE::RENDER_TARGETS::kRAWINDIRECT_DOWNSCALED
#define MASKS RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS
#define MASKS2 RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS_DOWNSCALED

class Deferred
{
public:
	/** @brief Gets the singleton instance. */
	static Deferred* GetSingleton()
	{
		static Deferred singleton;
		return &singleton;
	}

	struct alignas(16) DirectionalShadowLightData
	{
		float4x4 ShadowProj[4];
		float4x4 InvShadowProj[4];
		// World-space cascade split distances, one lane per cascade. Lanes at or past
		// CascadeCount repeat the last cascade's values so shaders may index any lane.
		float4 EndSplitDistances;
		float4 StartSplitDistances;
		// Post-projection depth equivalents of the split distances, used by passes that
		// compare against non-linear depth (the Utility.hlsl shadow mask).
		float4 EndSplitDepths;
		float4 StartSplitDepths;
		// Focus shadow projection matrices, written by SCM each frame for the
		// active FocusShadowActors (player + tracked NPCs, max 4). Each matrix
		// projects world-space to the focus shadow's clip space; HLSL samples
		// kSHADOWMAPS slice (4 + i) for matrix i to get the per-actor high-res
		// shadow. FocusShadowCount in [0..4]; entries beyond it are ignored.
		float4x4 FocusShadowProj[4];
		uint FocusShadowCount;
		// Directional cascade count in [0..4]; 0 means no directional shadows this frame.
		uint CascadeCount;
		uint pad0[2];
		// Per-cascade fade-in weight in [0,1]; 1 = fully faded in. A cascade newly
		// activated by raising iNumSplits ramps from 0 so its shadows appear smoothly
		// instead of popping in. Appended after the count fields so the earlier layout
		// (and the inline t98 mirrors that only read element 0) is unaffected.
		float4 CascadeFade;
	};
	STATIC_ASSERT_ALIGNAS_16(DirectionalShadowLightData);
	// Size guard catches silent layout drift between this and the HLSL mirror
	// in ShadowSampling.hlsli; any size change here corrupts every uploaded
	// directional shadow record so we want it to fail at compile time.
	// 12 float4x4 (Shadow + Inv + Focus) + 6 float4 (splits + depths + counts/pad + fade).
	static_assert(sizeof(DirectionalShadowLightData) == 12 * sizeof(float4x4) + 6 * sizeof(float4),
		"DirectionalShadowLightData layout drifted from its HLSL mirrors in ShadowSampling.hlsli, "
		"UpdateProbesCS.hlsl, and VolumetricFogLightScatteringCS.hlsl");
	// The size guard only catches drift that changes the total size, not a reorder that
	// preserves it. The mirrors declare this struct field-for-field and bind it as a
	// StructuredBuffer, so a size-preserving swap would silently misread every record.
	static_assert(offsetof(DirectionalShadowLightData, ShadowProj) == 0,
		"HLSL mirror drifted: ShadowProj offset");
	static_assert(offsetof(DirectionalShadowLightData, InvShadowProj) == 4 * sizeof(float4x4),
		"HLSL mirror drifted: InvShadowProj offset");
	static_assert(offsetof(DirectionalShadowLightData, EndSplitDistances) == 8 * sizeof(float4x4),
		"HLSL mirror drifted: EndSplitDistances offset");
	static_assert(offsetof(DirectionalShadowLightData, StartSplitDistances) == 8 * sizeof(float4x4) + sizeof(float4),
		"HLSL mirror drifted: StartSplitDistances offset");
	static_assert(offsetof(DirectionalShadowLightData, EndSplitDepths) == 8 * sizeof(float4x4) + 2 * sizeof(float4),
		"HLSL mirror drifted: EndSplitDepths offset");
	static_assert(offsetof(DirectionalShadowLightData, StartSplitDepths) == 8 * sizeof(float4x4) + 3 * sizeof(float4),
		"HLSL mirror drifted: StartSplitDepths offset");
	static_assert(offsetof(DirectionalShadowLightData, FocusShadowProj) == 8 * sizeof(float4x4) + 4 * sizeof(float4),
		"HLSL mirror drifted: FocusShadowProj offset");
	static_assert(offsetof(DirectionalShadowLightData, FocusShadowCount) == 12 * sizeof(float4x4) + 4 * sizeof(float4),
		"HLSL mirror drifted: FocusShadowCount offset");
	static_assert(offsetof(DirectionalShadowLightData, CascadeFade) == 12 * sizeof(float4x4) + 5 * sizeof(float4),
		"HLSL mirror drifted: CascadeFade offset");

	struct alignas(16) ShadowLightData
	{
		float4x4 ShadowProj;
		float4x4 InvShadowProj;
		float4 ShadowParam;
		/// Shadow atlas tile as UV transform: xy = tile scale, zw = tile
		/// offset in atlas UV space. x == 0 is the sentinel for "no atlas
		/// tile" -- the shader then samples the kSHADOWMAPS array slice, so
		/// zero-filled slots and mixed builds keep the array path.
		float4 AtlasRect;
		/// x = shadow fade-in blend [0,1] (0 = just gained a shadow, blend
		/// fully toward lit; 1 = fade complete, sample normally). yzw reserved.
		float4 FadeParam;
	};

	STATIC_ASSERT_ALIGNAS_16(ShadowLightData);
	// Same guard for the per-slot point/spot shadow record (LightLimitFix.hlsli).
	static_assert(sizeof(ShadowLightData) == 2 * sizeof(float4x4) + 3 * sizeof(float4),
		"ShadowLightData layout drifted from LightLimitFix.hlsli mirror");

	/** @brief Creates render targets, samplers, and the directional shadow structured buffer. */
	void SetupResources();

	/** @brief Runs feature reflection prepasses with render targets unbound. */
	void ReflectionsPrepasses();

	/** @brief Runs early feature prepasses and uploads shadow light data after shadow map rendering. */
	void EarlyPrepasses();

	/** @brief Begins deferred rendering by binding GBuffer targets and overriding blend states. */
	void StartDeferred();

	/** @brief Replaces engine blend states with deferred-compatible variants for GBuffer output. */
	void OverrideBlendStates();

	/** @brief Restores original forward blend states after deferred pass completes. */
	void ResetBlendStates();

	/** @brief Dispatches the deferred composite compute shader and post-deferred feature passes. */
	void DeferredPasses();

	/** @brief Ends deferred rendering, restores forward targets, and triggers DeferredPasses. */
	void EndDeferred();

	/** @brief Runs feature prepasses between StartDeferred and geometry rendering. */
	void PrepassPasses();

	/** @brief Releases cached composite compute shaders, forcing recompilation on next use. */
	void ClearShaderCache();

	/**
	 * @brief Gets or compiles the exterior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with feature-dependent defines.
	 */
	ID3D11ComputeShader* GetComputeMainComposite();

	/**
	 * @brief Gets or compiles the interior deferred composite compute shader.
	 * @return Cached or freshly compiled compute shader with INTERIOR and feature-dependent defines.
	 */
	ID3D11ComputeShader* GetComputeMainCompositeInterior();

	/**
	 * @brief Uploads directional shadow parameters from BSShadowDirectionalLight to the t98 structured buffer.
	 *
	 * Reads cascade splits and world-to-shadow projections. Called during EarlyPrepasses
	 * once shadow maps have been rendered.
	 */
	void CopyShadowLightData();

	ID3D11BlendState* deferredBlendStates[7][2][13][2];
	ID3D11BlendState* forwardBlendStates[7][2][13][2];

	RE::RENDER_TARGET forwardRenderTargets[4];

	ID3D11ComputeShader* mainCompositeCS = nullptr;
	ID3D11ComputeShader* mainCompositeInteriorCS = nullptr;

	// Directional shadow structured buffer (t98): cascade splits and projections.
	Buffer* directionalShadowLights = nullptr;

	bool deferredPass = false;

	ID3D11SamplerState* linearSampler = nullptr;
	ID3D11SamplerState* pointSampler = nullptr;

private:
	template <typename T>
	void SetShadowCascadeParameters(T& lightData, DirectionalShadowLightData& dd);

public:
	struct Hooks
	{
		struct Main_RenderShadowMaps
		{
			static void thunk();
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld
		{
			static void thunk(bool a1);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_Start
		{
			static void thunk(RE::BSBatchRenderer* This, uint32_t StartRange, uint32_t EndRanges, uint32_t RenderFlags, int GeometryGroup);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderWorld_BlendedDecals
		{
			static void thunk(RE::BSShaderAccumulator* This, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct BSCubeMapCamera_RenderCubemap
		{
			static void thunk(RE::NiAVObject* camera, int a2, bool a3, bool a4, bool a5);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Main_RenderFirstPersonView
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Renderer_ResetState
		{
			static void thunk(void* This);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Installs all deferred rendering hooks into the game's vtables and call sites. */
		static void Install()
		{
			stl::write_vfunc<0x35, BSCubeMapCamera_RenderCubemap>(RE::VTABLE_BSCubeMapCamera[0]);

			stl::write_thunk_call<Main_RenderShadowMaps>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x2EC, 0x2EC, 0x30A));

			stl::write_thunk_call<Main_RenderWorld>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x831, 0x841, 0x85E));
			stl::write_thunk_call<Main_RenderWorld_Start>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x8E, 0x84));
			stl::write_thunk_call<Main_RenderWorld_BlendedDecals>(REL::RelocationID(99938, 106583).address() + REL::Relocate(0x319, 0x308, 0x321));

			stl::write_thunk_call<Main_RenderFirstPersonView>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x944, 0x954, 0x971));

			stl::detour_thunk<Renderer_ResetState>(REL::RelocationID(75570, 77371));

			logger::info("[Deferred] Installed hooks");
		}
	};
};
