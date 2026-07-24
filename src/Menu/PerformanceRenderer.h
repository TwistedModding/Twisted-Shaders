#pragma once

/**
 * @brief Renders the "Performance" page: a central place that aggregates every
 * feature's performance controls (upscaling preset, shadow budgets, culling)
 * so users can manage performance in one place.
 *
 * The page owns no settings state. It iterates loaded features and calls
 * Feature::DrawVRPerformanceSettings() on each; controls bind directly to
 * feature settings. Ported from open-shaders #338 without the VR profile
 * broadcast (Performance/Balanced/Quality buttons) -- those profiles drive
 * VR render-resolution and foveation levers this build does not carry.
 */
struct Feature;

class PerformanceRenderer
{
public:
	/**
	 * @brief Draws the central Performance page.
	 * @param host The feature whose panel embeds the page (if any); its section header
	 *             is not drawn as a jump link to prevent redundant navigation.
	 */
	static void Render(Feature* host = nullptr);
};
