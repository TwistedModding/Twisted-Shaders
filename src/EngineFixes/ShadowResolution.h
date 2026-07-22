#pragma once

#include <d3d11.h>

/**
 * @brief Live directional-shadow resolution: recreates the shadowmap depth-stencil arrays
 *        at a new size so iShadowMapResolution changes take effect without a restart.
 *
 * Why the vanilla setting looks dead when changed at runtime (see
 * docs/development/shadow-cascade-pipeline.md): the engine keeps two cached copies of
 * iShadowMapResolution. One (the "viewport" copy) sizes the per-cascade shadowmap
 * viewport recomputed every frame in BSShadowDirectionalLight::UpdateCamera; the other
 * (the "filter" copy) only scales the PCF texel radius in the shadow-mask shader. The
 * Dynamic Settings binding writes the filter copy, so the physical shadowmap textures and
 * the render viewport never move -- the visible change is negligible.
 *
 * This service makes the setting real: at the frame boundary it recreates the two
 * directional-shadow depth-stencil targets (cascade ESRAM and volumetric-lighting ESRAM,
 * both sized from the cascade viewport) at the requested resolution, then writes the
 * requested value into *both* cached copies so the engine's next-frame viewport math and
 * the shader's texel math agree with the new texture size. Recreation is debounced -- it
 * only runs on an actual change, not every frame. Focus/spot shadows (the kSHADOWMAPS
 * array) keep their boot resolution: their viewport is independent of this global and Light
 * Limit Fix manages that target's views itself.
 *
 * SE/AE only. VR keeps its boot resolution (its depth-target indices and cached globals
 * differ and are unverified here).
 */
struct ShadowResolution
{
	/**
	 * @brief Requests a resolution (Dynamic Settings combo value: concrete pixels, or -1
	 *        for "engine default" = the boot resolution). Applied at the next frame boundary.
	 */
	static void Request(int a_pixels) { pending = a_pixels; }

	/**
	 * @brief Recreates the shadow targets if the request differs from the applied size.
	 *
	 * Called from the Present hook (frame boundary): the previous frame's shadow renders
	 * are submitted and the next frame's culling/rendering has not started, so swapping the
	 * depth-stencil resources is safe (D3D11 defers the actual free of any resource still
	 * referenced by in-flight GPU work).
	 */
	static void Apply();

private:
	static bool RecreateTarget(std::uint32_t a_targetIndex, std::uint32_t a_width, std::uint32_t a_height);

	// Engine's cached iShadowMapResolution copies. Viewport copy sizes the per-cascade
	// shadowmap rect (UpdateCamera); filter copy scales the shader PCF texel radius.
	static inline std::int32_t* viewportResolution = nullptr;
	static inline std::int32_t* filterResolution = nullptr;

	static inline std::uint32_t bootResolution = 0;     ///< Resolution the engine booted at (native).
	static inline std::uint32_t appliedResolution = 0;  ///< Current physical shadowmap size.
	static inline int pending = 0;                      ///< Requested combo value; 0 = none, <0 = default.
	static inline bool descTableUsable = false;         ///< Stored-desc table verified against the boot texture.

	// Reasonable clamp so a bad request can't attempt a multi-GB allocation. 8192 is already
	// ~1 GB for the 4-slice cascade array; the combo's 16384 clamps down to this.
	static constexpr std::uint32_t kMinResolution = 256;
	static constexpr std::uint32_t kMaxResolution = 8192;
};
