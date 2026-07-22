#include "ShadowCascadeExtension.h"

#include <DirectXMath.h>

#include "Globals.h"
#include "Utils/Game.h"

namespace
{
	/// Verifies that a_address holds a rel32 CALL to a_expectedTarget before hooking it.
	bool IsCallTo(uintptr_t a_address, uintptr_t a_expectedTarget)
	{
		const auto* code = reinterpret_cast<const uint8_t*>(a_address);
		if (code[0] != 0xE8)
			return false;
		int32_t rel = 0;
		std::memcpy(&rel, code + 1, 4);
		return a_address + 5 + rel == a_expectedTarget;
	}
}

std::vector<ShadowCascadeExtension::FunctionPatch> ShadowCascadeExtension::GetPatchTable()
{
	constexpr uint32_t kStart = kRelocatedStartOffset;  // 0x5B8
	constexpr uint32_t kEnd = kRelocatedEndOffset;      // 0x5C8
	constexpr uint32_t kEnd1 = kEnd + 4;                // 0x5CC (endSplitDistances[1])

	if (REL::Module::IsAE()) {
		// Instruction bytes verified against 1.6.1170. Other AE builds fail verification
		// and gracefully keep the vanilla 3-cascade limit.
		return {
			// BSShadowDirectionalLight::UpdateCamera - split store/load sites
			{ REL::RelocationID(101499, 108496),
				{
					{ 0xFC0, { 0xF3, 0x46, 0x0F, 0x11, 0x94, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, 0x598, kStart },
					{ 0x117F, { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, 0x598, kStart },
					{ 0xFDE, { 0xF3, 0x42, 0x0F, 0x11, 0x8C, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
					{ 0x120E, { 0xF3, 0x42, 0x0F, 0x10, 0x94, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
					{ 0x12EC, { 0xF3, 0x46, 0x0F, 0x10, 0xA4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
					{ 0x25D2, { 0xF3, 0x44, 0x0F, 0x10, 0x94, 0x86, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
				} },
			// BSUtilityShader::SetupTechnique - RENDER_SHADOWMASK split constant reads
			{ REL::RelocationID(100976, 107759),
				{
					{ 0x450, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0xA4, 0x05, 0x00, 0x00 }, 5, 0x5A4, kEnd },
					{ 0x472, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0x98, 0x05, 0x00, 0x00 }, 5, 0x598, kStart },
				} },
			// Volumetric lighting shadow constant writer - endSplitDistances[0]/[1] reads
			{ REL::RelocationID(100310, 107027),
				{
					{ 0x9A, { 0xF3, 0x0F, 0x10, 0x96, 0xA4, 0x05, 0x00, 0x00 }, 4, 0x5A4, kEnd },
					{ 0xBD, { 0xF3, 0x0F, 0x10, 0x96, 0xA8, 0x05, 0x00, 0x00 }, 4, 0x5A8, kEnd1 },
				} },
			// ShadowSceneNode::ctor - BSShadowDirectionalLight allocation size, plus the
			// iNumSplits read that sizes both the descriptor count and the shadowmap queue
			// (count + 8 entries): rewritten to a constant 4 so the engine always boots
			// allocated for the maximum and the count becomes freely switchable at runtime.
			{ REL::RelocationID(99686, 106320),
				{
					{ 0x318, { 0xBA, 0xB8, 0x05, 0x00, 0x00 }, 1, kVanillaAllocSize, kExtendedAllocSize },
					{ 0x2F0, { 0x8B, 0x2D, 0x4A, 0x59, 0xB9, 0x00 }, 0, 0, 0,  // MOV EBP,[iNumSplits]
						{ 0xBD, 0x04, 0x00, 0x00, 0x00, 0x90 } },              // MOV EBP,4; NOP
				} },
		};
	}

	// SE 1.5.97
	return {
		{ REL::RelocationID(101499, 108496),
			{
				{ 0xECB, { 0xF3, 0x42, 0x0F, 0x11, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, 0x598, kStart },
				{ 0x1087, { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, 0x598, kStart },
				{ 0xEE9, { 0xF3, 0x42, 0x0F, 0x11, 0xB4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
				{ 0x110F, { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
				{ 0x11ED, { 0xF3, 0x46, 0x0F, 0x10, 0xA4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, 0x5A4, kEnd },
				{ 0x24C6, { 0xF3, 0x0F, 0x10, 0x8C, 0x8E, 0xA4, 0x05, 0x00, 0x00 }, 5, 0x5A4, kEnd },
			} },
		{ REL::RelocationID(100976, 107759),
			{
				{ 0x450, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0xA4, 0x05, 0x00, 0x00 }, 5, 0x5A4, kEnd },
				{ 0x475, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0x98, 0x05, 0x00, 0x00 }, 5, 0x598, kStart },
			} },
		{ REL::RelocationID(100310, 107027),
			{
				{ 0x7D, { 0xF3, 0x41, 0x0F, 0x10, 0x96, 0xA4, 0x05, 0x00, 0x00 }, 5, 0x5A4, kEnd },
				{ 0xB2, { 0xF3, 0x41, 0x0F, 0x10, 0x96, 0xA8, 0x05, 0x00, 0x00 }, 5, 0x5A8, kEnd1 },
			} },
		{ REL::RelocationID(99686, 106320),
			{
				{ 0x317, { 0xBA, 0xB8, 0x05, 0x00, 0x00 }, 1, kVanillaAllocSize, kExtendedAllocSize },
				{ 0x2EF, { 0x8B, 0x2D, 0x1B, 0x7D, 0xB5, 0x00 }, 0, 0, 0,  // MOV EBP,[iNumSplits]
					{ 0xBD, 0x04, 0x00, 0x00, 0x00, 0x90 } },              // MOV EBP,4; NOP
			} },
	};
}

bool ShadowCascadeExtension::VerifyAndApplyPatches(const std::vector<FunctionPatch>& a_patches)
{
	// Verify every site up front so the engine is never left half-patched.
	for (const auto& functionPatch : a_patches) {
		const uintptr_t base = functionPatch.function.address();
		for (const auto& site : functionPatch.sites) {
			const auto* code = reinterpret_cast<const uint8_t*>(base + site.funcOffset);
			if (std::memcmp(code, site.expected.data(), site.expected.size()) != 0) {
				logger::warn(
					"ShadowCascadeExtension: unexpected code at {:X}+{:X}; this executable build is "
					"not supported - keeping the vanilla 3 cascade limit",
					base, site.funcOffset);
				return false;
			}
			if (!site.replacement.empty()) {
				if (site.replacement.size() != site.expected.size()) {
					logger::warn("ShadowCascadeExtension: malformed replacement at {:X}+{:X}", base, site.funcOffset);
					return false;
				}
				continue;  // full-instruction rewrite; the memcmp above is the whole check
			}
			uint32_t currentValue = 0;
			std::memcpy(&currentValue, code + site.dispOffset, sizeof(currentValue));
			if (currentValue != site.oldValue) {
				logger::warn("ShadowCascadeExtension: displacement mismatch at {:X}+{:X}", base, site.funcOffset);
				return false;
			}
		}
	}

	// The constructor-call thunk is part of the same all-or-nothing transaction: without it
	// the enlarged allocation is never zeroed and the count is never clamped at the source.
	const uintptr_t ctorCallSite =
		REL::RelocationID(99686, 106320).address() + REL::Relocate(0x337, 0x338);
	if (!IsCallTo(ctorCallSite, REL::RelocationID(101491, 108485).address())) {
		logger::warn("ShadowCascadeExtension: BSShadowDirectionalLight ctor call site mismatch - keeping vanilla limit");
		return false;
	}

	for (const auto& functionPatch : a_patches) {
		const uintptr_t base = functionPatch.function.address();
		for (const auto& site : functionPatch.sites) {
			if (!site.replacement.empty()) {
				REL::safe_write(base + site.funcOffset, site.replacement.data(), site.replacement.size());
			} else {
				REL::safe_write(base + site.funcOffset + site.dispOffset, &site.newValue, sizeof(site.newValue));
			}
		}
	}
	return true;
}

void ShadowCascadeExtension::Install()
{
	if (globals::game::isVR) {
		// VR uses different object offsets (start/end arrays at 0x5F8/0x604); unverified, so
		// VR keeps the vanilla engine limit. The clamp still prevents the iNumSplits=0 crash.
		ClampINISetting();
		return;
	}

	extended = VerifyAndApplyPatches(GetPatchTable());

	if (extended) {
		stl::write_thunk_call<ShadowSceneNode_ctor_CreateDirLight>(
			REL::RelocationID(99686, 106320).address() + REL::Relocate(0x337, 0x338));
		logger::info("ShadowCascadeExtension: 4 cascade support active");
	}

	// The volumetric-lighting constant fix applies regardless of the relocation patches:
	// vanilla already breaks VL shadows at iNumSplits=3 (missing cascade-2 matrix and a
	// stale furthest-split constant), which is reachable without any of our patches.
	const uintptr_t vlWriter = REL::RelocationID(100310, 107027).address();
	const uintptr_t vlCallSite = REL::RelocationID(100308, 107025).address() + 0x9;
	if (IsCallTo(vlCallSite, vlWriter)) {
		stl::write_thunk_call<VolumetricLighting_WriteShadowConstants>(vlCallSite);
		if (REL::Module::IsAE()) {
			// AE has a second caller that SE routes through the wrapper above.
			const uintptr_t vlCallSite2 = REL::Relocation<uintptr_t>(REL::ID(107023)).address() + 0x1F3;
			if (IsCallTo(vlCallSite2, vlWriter)) {
				stl::write_thunk_call<VolumetricLighting_WriteShadowConstants>(vlCallSite2);
			} else {
				logger::warn("ShadowCascadeExtension: secondary VL call site mismatch; skipping");
			}
		}
	} else {
		logger::warn("ShadowCascadeExtension: VL call site mismatch; volumetric cascade fix skipped");
	}

	ClampINISetting();
}

void ShadowCascadeExtension::ClampINISetting()
{
	auto* setting = RE::GetINISetting("iNumSplits:Display");
	if (!setting)
		return;

	const auto value = setting->GetInteger();
	const auto clamped = std::clamp(value, 1, static_cast<int32_t>(MaxCascades()));
	if (clamped != value) {
		logger::info("ShadowCascadeExtension: clamping iNumSplits:Display {} -> {}", value, clamped);
		setting->data.i = clamped;
	}
}

void ShadowCascadeExtension::EnforceCascadeCount()
{
	auto* smState = globals::game::smState;
	if (!smState)
		return;
	auto* shadowSceneNode = smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;
	auto* light = shadowSceneNode->GetRuntimeData().sunShadowDirLight;
	if (!light || light->shadowMapCount == 0)
		return;

	// First sight of the light: its count is the boot allocation size (descriptor array
	// and ShadowSceneNode shadowmap queue). With the extension patches live this is 4.
	if (bootCascadeCount == 0)
		bootCascadeCount = light->shadowMapCount;

	auto* setting = RE::GetINISetting("iNumSplits:Display");
	if (!setting)
		return;
	const auto desired = static_cast<uint32_t>(
		std::clamp(setting->GetInteger(), 1, static_cast<int32_t>(RuntimeMaxCascades())));
	const uint32_t previous = light->shadowMapCount;
	if (previous != desired) {
		logger::info("ShadowCascadeExtension: cascade count {} -> {}", previous, desired);
		light->shadowMapCount = desired;
		// Newly activated cascades start fully faded out so their shadows ramp in instead
		// of popping (a raw grow can flash a cascade slice that hasn't rendered this config
		// yet). Shrinking needs no fade -- those cascades simply stop being sampled.
		for (uint32_t c = previous; c < desired && c < kExtendedMaxCascades; c++)
			cascadeFade[c] = 0.0f;
	}

	// Advance the fade every frame (not just on change) so an in-progress ramp completes.
	const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f);
	const float step = kCascadeFadeDuration > 0.0f ? dt / kCascadeFadeDuration : 1.0f;
	for (uint32_t c = 0; c < kExtendedMaxCascades; c++) {
		if (c < desired)
			cascadeFade[c] = std::min(1.0f, cascadeFade[c] + step);
		else
			cascadeFade[c] = 1.0f;  // inactive lane: neutral so blend math never darkens
	}
}

ShadowCascadeExtension::AllocationSizeOverride::AllocationSizeOverride()
{
	if (!extended)
		return;
	setting = RE::GetINISetting("iNumSplits:Display");
	if (!setting)
		return;
	savedValue = setting->GetInteger();
	setting->data.i = static_cast<std::int32_t>(kExtendedMaxCascades);
}

ShadowCascadeExtension::AllocationSizeOverride::~AllocationSizeOverride()
{
	if (setting)
		setting->data.i = savedValue;
}

uint32_t ShadowCascadeExtension::GetSplitDistances(RE::BSShadowDirectionalLight* a_light, float (&a_start)[4], float (&a_end)[4])
{
	if (!a_light)
		return 0;

	const uint32_t count = std::min(a_light->shadowMapCount, MaxCascades());
	if (count == 0)
		return 0;

	const float* sourceStart = nullptr;
	const float* sourceEnd = nullptr;
	if (extended) {
		const auto* base = reinterpret_cast<const uint8_t*>(a_light);
		sourceStart = reinterpret_cast<const float*>(base + kRelocatedStartOffset);
		sourceEnd = reinterpret_cast<const float*>(base + kRelocatedEndOffset);
	} else {
		auto& dirData = a_light->GetShadowDirectionalLightRuntimeData();
		sourceStart = dirData.startSplitDistances;
		sourceEnd = dirData.endSplitDistances;
	}

	for (uint32_t i = 0; i < kExtendedMaxCascades; i++) {
		const uint32_t j = std::min(i, count - 1);
		a_start[i] = sourceStart[j];
		a_end[i] = sourceEnd[j];
	}
	return count;
}

RE::BSShadowDirectionalLight* ShadowCascadeExtension::ShadowSceneNode_ctor_CreateDirLight::thunk(void* a_memory, uint32_t a_count)
{
	// Final authority on the descriptor count: the INI clamp runs earlier, but a clamp here
	// guarantees the relocated 4-slot arrays can never overflow even if the Setting was
	// rewritten after our clamps ran.
	a_count = std::clamp(a_count, 1u, kExtendedMaxCascades);
	auto* light = func(a_memory, a_count);
	if (light) {
		// Zero the relocated split arrays in the enlarged allocation (the vanilla ctor only
		// zeroes the now-dead legacy arrays).
		std::memset(reinterpret_cast<uint8_t*>(light) + kRelocatedStartOffset, 0,
			kExtendedAllocSize - kRelocatedStartOffset);
	}
	return light;
}

void ShadowCascadeExtension::VolumetricLighting_WriteShadowConstants::thunk(void* a_context, RE::NiCamera* a_camera)
{
	func(a_context, a_camera);
	FixupVolumetricLightingConstants();
}

void ShadowCascadeExtension::FixupVolumetricLightingConstants()
{
	auto* smState = globals::game::smState;
	if (!smState)
		return;
	auto* shadowSceneNode = smState->shadowSceneNode[0];
	if (!shadowSceneNode)
		return;
	auto* light = shadowSceneNode->GetRuntimeData().sunShadowDirLight;
	if (!light || light->shadowMapCount < 3)
		return;
	auto& lightData = light->GetRuntimeData();
	if (lightData.shadowmapDescriptors.size() < 3)
		return;

	// CPU staging block for the VL raymarch CS constants (ISVolumetricLightingGenerateCS
	// PerTechnique): 4x3 cascade matrices at +0x80, split constants at +0x110. The engine
	// writer only fills matrices [0..1] and computes the furthest-split constant with an
	// out-of-bounds read whenever count >= 3.
	static REL::Relocation<float*> staging{ RELOCATION_ID(527948, 414886) };
	float* block = staging.get();

	// Cascade 2 matrix: world-to-light with the renderer's camera-relative position
	// adjustment folded into the translation row, transposed to float4x3 - the exact
	// transform the engine applies for cascades 0 and 1.
	const auto posAdjust = Util::GetEyePosition();
	DirectX::XMFLOAT4X4 lightTransform;
	static_assert(sizeof(lightTransform) == sizeof(lightData.shadowmapDescriptors[2].lightTransform));
	std::memcpy(&lightTransform, &lightData.shadowmapDescriptors[2].lightTransform, sizeof(lightTransform));
	lightTransform._41 += posAdjust.x * lightTransform._11 + posAdjust.y * lightTransform._21 + posAdjust.z * lightTransform._31;
	lightTransform._42 += posAdjust.x * lightTransform._12 + posAdjust.y * lightTransform._22 + posAdjust.z * lightTransform._32;
	lightTransform._43 += posAdjust.x * lightTransform._13 + posAdjust.y * lightTransform._23 + posAdjust.z * lightTransform._33;
	lightTransform._44 += posAdjust.x * lightTransform._14 + posAdjust.y * lightTransform._24 + posAdjust.z * lightTransform._34;

	DirectX::XMFLOAT4X4 transposed;
	DirectX::XMStoreFloat4x4(&transposed, DirectX::XMMatrixTranspose(DirectX::XMLoadFloat4x4(&lightTransform)));
	// float4x3 occupies three 16-byte registers: the first three rows of the transpose.
	std::memcpy(block + (0x80 / 4) + 2 * 12, &transposed, 12 * sizeof(float));

	float start[4];
	float end[4];
	const uint32_t count = GetSplitDistances(light, start, end);
	if (count == 0)
		return;
	// The VL shaders support 3 cascades; with 4 engine cascades the fog shadow range is
	// capped at cascade 2's far plane.
	const uint32_t vlCount = std::min(count, kVanillaMaxCascades);
	block[0x110 / 4 + 2] = WorldDistanceToShadowMapDepth(end[vlCount - 1], *globals::game::cameraNear, *globals::game::cameraFar);
	block[0x110 / 4 + 3] = static_cast<float>(vlCount);
}
