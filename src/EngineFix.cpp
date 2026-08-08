#include "EngineFix.h"

#include "EngineFixes/EffectShaderNoDecalsFix.h"
#include "EngineFixes/ShadowCascadeExtension.h"
#include "EngineFixes/ShadowParabolicNullAccumulatorFix.h"
#include "EngineFixes/ShadowmapCascadeCullingFix.h"
#include "EngineFixes/ShadowmapCascadeRasterizerFix.h"

const std::vector<EngineFix*>& EngineFix::GetOnPostPostLoadFixesList()
{
	static EffectShaderNoDecalsFix effectShaderNoDecalsFix;
	static ShadowCascadeExtension shadowCascadeExtension;
	static ShadowmapCascadeCullingFix shadowmapCascadeCullingFix;
	static ShadowmapRasterizerFix shadowmapRasterizerFix;
	static ShadowParabolicNullAccumulatorFix shadowParabolicNullAccumulatorFix;

	static std::vector<EngineFix*> fixes = {
		&effectShaderNoDecalsFix,
		// The cascade extension must install before the other shadow fixes: it clamps
		// iNumSplits and relocates the split-distance arrays they operate around.
		&shadowCascadeExtension,
		&shadowmapCascadeCullingFix,
		&shadowmapRasterizerFix,
		&shadowParabolicNullAccumulatorFix
	};

	return fixes;
}

const std::vector<EngineFix*>& EngineFix::GetOnDataLoadedFixesList()
{
	static std::vector<EngineFix*> fixes = {};

	return fixes;
}

void EngineFix::InstallFixes(const std::vector<EngineFix*>& fixes)
{
	for (const auto fix : fixes) {
		fix->Install();
		logger::info("[Engine Fixes] Installed {}", fix->GetName());
	}
}

void EngineFix::InstallOnPostPostLoadFixes()
{
	InstallFixes(GetOnPostPostLoadFixesList());
}

void EngineFix::InstallOnDataLoadedFixes()
{
	InstallFixes(GetOnDataLoadedFixesList());
}
