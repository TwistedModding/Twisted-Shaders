#pragma once

/**
 * Shrinks the textures of far objects in video memory and reloads them from their files as the camera comes closer.
 *
 * Ported from Skyrim Performance Solution by dnai92 (GPL-3.0), https://github.com/dnai92/skyrimPerformanceSolution
 *
 * The loaded scene is walked a slice per frame, behind the camera included, and each texture is judged by the nearest
 * object using it. Shrinking copies the smaller mips into a new texture on the GPU. Growing reads the file on a worker
 * thread. Either way the texture is replaced inside the engine's BSGraphics::Texture, so every material sees it.
 *
 * Only textures the engine's own DDS loader created are touched, recognised by a tag on the D3D resource: other mods
 * build or replace textures at run time under a file's name, and reloading those would lose their changes.
 *
 * All functions run on the thread that presents, which is also the one that updates the world.
 */
namespace TextureStream
{
	enum class Blocker
	{
		None,
		PerformanceSolution,
		TextureDownscaler,
		Unsupported
	};

	struct Options
	{
		bool enabled = false;
		// Shrink only while less than `reserve` is free; otherwise by distance alone.
		bool onlyWhenShort = true;
		uint32_t minEdge = 1024;
		uint64_t reserve = 0;
	};

	struct Status
	{
		uint32_t reduced = 0;
		uint64_t savedBytes = 0;
		uint32_t reloaded = 0;
		uint32_t failed = 0;
	};

	/** @brief Hooks the engine's DDS loader. Call before the game loads textures. */
	void InstallLoaderHook();
	/** @brief Hooks texture creation, to know which file the loader is reading. Call once every plugin has hooked it. */
	void InstallTextureHook();
	/** @brief Runs one frame of streaming. Usage and budget are the process's video memory in bytes. */
	void Update(const Options& a_options, uint64_t a_usage, uint64_t a_budget);
	/** @brief Drops every reference to the scene and its textures. Call before the world is torn down. */
	void ReleaseScene();

	[[nodiscard]] Blocker GetBlocker();
	/** @brief True when Faster Textures is loaded. It replaces the textures it loads itself, and those are left to it. */
	[[nodiscard]] bool SharesWithFasterTextures();
	[[nodiscard]] const Status& GetStatus();
}
