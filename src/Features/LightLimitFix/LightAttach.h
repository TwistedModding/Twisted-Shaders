#pragma once

/**
 * Skips the engine's per-frame attach walk for dynamic lights whose state has not changed.
 *
 * The engine re-enables every dynamic point light each frame, and each call re-walks the scene to rebuild that light's
 * attached-geometry list. In the world, Light Limit Fix lights surfaces from its clustered pipeline and reads only a light's own
 * room and portal data, so an unchanged light's walk reproduces the previous frame.
 */
namespace RE
{
	class BSLight;
	class BSShaderProperty;
}

namespace LightAttach
{
	/** @brief True once the gate is installed, which needs a runtime whose per-frame dynamic light call was verified. */
	[[nodiscard]] bool IsSupported();

	/**
	 * @brief True when nothing reads that this light is near this geometry, so the engine need not list it.
	 *
	 * Light Limit Fix finds the lights of world surfaces on the GPU. Menus, characters (whose light level stealth reads),
	 * water, effects and shadow lights still use the lists.
	 */
	[[nodiscard]] bool IsUnused(const RE::BSShaderProperty* a_property, RE::BSLight* a_light);

	/** @brief What attaching the world's lights took during the last frame. */
	struct Statistics
	{
		std::uint32_t skippedLists;
		std::uint32_t walks;
		std::uint32_t skippedWalks;
		float milliseconds;
	};
	[[nodiscard]] Statistics GetStatistics();

	/** @brief Replaces the per-frame dynamic light enable call so unchanged lights skip their attach walk, and notes whose lights the engine is attaching. */
	void Install();
}
