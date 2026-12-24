#pragma once

namespace MeshInstancing
{
	// Bit 31 selects the fur depth variant only when the fur bit is also set.
	inline constexpr uint32_t vertexFlag = 1u << 31;
	inline bool enabled = true;
	inline bool occlusion = true;

	using RenderPass = void (*)(RE::BSRenderPass*, uint32_t, bool, uint32_t);

	struct Statistics
	{
		uint32_t frame = UINT32_MAX;
		uint32_t candidates = 0, indirectDraws = 0, drawsMerged = 0, nativeFallbacks = 0;
		bool dispatched = false, liveDepth = false, failed = false;
		uint32_t sampleFrame = 0, submitted = 0, culled = 0;
		uint64_t trianglesSkipped = 0;
	};

	/** Latest opaque pass and the last completed, nonblocking GPU sample. */
	const Statistics& GetStatistics();
	/** Installs the shared indexed draw hook after feature setup. */
	void Setup();
	/** Invalidates the compute shader on a shader cache reload. */
	void ClearShaderCache();
	/** Begins the main camera's opaque pass and dispatches visibility tests. */
	void Begin();
	/** Completes any pending run and closes the main camera pass. */
	void End();
	/** Routes accepted passes in engine order. False leaves the draw with the caller. */
	bool Submit(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_flags, RenderPass a_render);
}
