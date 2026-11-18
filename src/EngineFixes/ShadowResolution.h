#pragma once

/**
 * @brief Applies iShadowMapResolution while playing.
 *
 * The engine sizes the sun's shadowmap textures once at startup, so changing the setting
 * afterwards only moves the PCF texel radius. This recreates the cascade and volumetric
 * lighting shadowmap arrays at the new size, then updates the two places the engine reads
 * the size from: the renderer's stored target dimensions, which scale the cascade viewport,
 * and the cached setting copy the shadow mask filters with.
 *
 * Spot, omni and focus shadows (kSHADOWMAPS) keep the size the game started with.
 */
struct ShadowResolution
{
	/** @brief Requests a size in pixels, or a negative value for the size the game started with. Applied at the next frame boundary. */
	static void Request(int a_pixels) { pending = a_pixels; }

	/**
	 * @brief Recreates the shadowmap arrays if a requested size differs from the current one.
	 *
	 * Must run at the frame boundary (the Present hook), when no shadow pass is in flight.
	 */
	static void Apply();

private:
	static bool RecreateTarget(RE::RENDER_TARGET_DEPTHSTENCIL a_target, std::uint32_t a_width, std::uint32_t a_height);

	// 8192 is already about 1 GB for a four-slice cascade array.
	static constexpr std::uint32_t kMinResolution = 256;
	static constexpr std::uint32_t kMaxResolution = 8192;

	static inline std::uint32_t bootResolution = 0;
	static inline std::uint32_t appliedResolution = 0;
	static inline int pending = 0;  ///< 0 = nothing requested
	/// The stored target dimensions were found where expected on this executable.
	static inline bool usable = false;
};
