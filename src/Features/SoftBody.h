#pragma once

#include "Buffer.h"
#include "Feature.h"

#include "softbody_interface.h"

/**
 * @brief Draws the shapes a soft body plugin publishes with their per-vertex deformation.
 *
 * Consumer side of the soft body interface (include/softbody_interface.h). Reads the shared block once
 * per frame and binds a published shape's vertex records to the vertex shader (t121) between
 * SetupGeometry and RestoreGeometry of the Lighting, Utility and Effect shaders. The SOFT_BODY define
 * adds the offset and the normal rotation after skinning in those three vertex shaders, so colour,
 * motion vectors, depth and shadows agree. Idle while no plugin publishes anything.
 */
struct SoftBody : Feature
{
	virtual inline std::string GetName() override { return "Soft Body"; }
	virtual inline std::string GetDisplayName() override { return T("feature.soft_body.name", "Soft Body"); }
	virtual inline std::string GetShortName() override { return "SoftBody"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SOFT_BODY"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override
	{
		return t == RE::BSShader::Type::Lighting || t == RE::BSShader::Type::Utility || t == RE::BSShader::Type::Effect;
	}
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.soft_body.description", "Draws the deformation a soft body plugin simulates for skinned meshes."),
			{ T("feature.soft_body.key_feature_1", "Lighting, motion vectors, depth and shadows all follow the deformed shape."),
				T("feature.soft_body.key_feature_2", "Does nothing until a soft body plugin is installed.") } };
	}

	virtual void DrawSettings() override;

	/** @brief Opens the shared block and installs the geometry hooks. */
	virtual void PostPostLoad() override;

	/** @brief Binds the vertex records of a published shape for the draw that follows. */
	void BeginDraw(const RE::BSRenderPass* a_pass);
	void EndDraw();

	struct Hooks;

private:
	struct Slot
	{
		std::unique_ptr<StructuredBuffer> buffer;
		uint32_t vertexCount = 0;
		uint64_t published = UINT64_MAX;  // directory frame the buffer holds
		bool settled = false;             // uploaded with the previous offsets replaced by the offsets
	};

	/** @brief Takes this frame's directory from the shared block, or none when the plugin is absent. */
	void BeginFrame();

	SoftbodyShared* shared = nullptr;
	// Read once per frame at its first draw and used for all of that frame's draws
	const SoftbodyDirectory* directory = nullptr;
	std::vector<Slot> slots;  // GPU copy of each directory entry's vertices, by entry index
	uint frame = UINT_MAX;
	bool repeated = false;  // the directory was already drawn in an earlier frame
	bool bound = false;

	// Shown on the settings page
	bool publishing = false;
	uint32_t publishedShapes = 0;
};
