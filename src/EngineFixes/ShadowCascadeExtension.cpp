#include "ShadowCascadeExtension.h"

#include <DirectXMath.h>

#include "Globals.h"
#include "Utils/Game.h"
#include "Utils/VersionedRelocation.h"

namespace
{
	constexpr auto kSettingName = "iNumSplits:Display";

	RE::BSShadowDirectionalLight* GetSunShadowLight()
	{
		auto* smState = globals::game::smState;
		auto* shadowSceneNode = smState ? smState->shadowSceneNode[0] : nullptr;
		return shadowSceneNode ? shadowSceneNode->GetRuntimeData().sunShadowDirLight : nullptr;
	}
}

std::vector<ShadowCascadeExtension::FunctionPatch> ShadowCascadeExtension::GetPatchTable()
{
	constexpr uint32_t kStart = kRelocatedStartOffset;
	constexpr uint32_t kEnd = kRelocatedEndOffset;
	constexpr uint32_t kEnd1 = kEnd + 4;

	if (REL::Module::IsAE()) {
		// 1.6.1170 and 1.7.104 carry the same instructions; only their positions moved.
		const bool is1799 = Util::VersionedRelocation::IsAtLeastAE1799();
		const auto at = [is1799](uint32_t a_ae, uint32_t a_ae1799) { return is1799 ? a_ae1799 : a_ae; };
		return {
			// BSShadowDirectionalLight::UpdateCamera
			{ REL::RelocationID(101499, 108496),
				{
					{ at(0xFC0, 0xFF0), { 0xF3, 0x46, 0x0F, 0x11, 0x94, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, kStart },
					{ at(0x117F, 0x11A1), { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, kStart },
					{ at(0xFDE, 0x100E), { 0xF3, 0x42, 0x0F, 0x11, 0x8C, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
					{ at(0x120E, 0x1230), { 0xF3, 0x42, 0x0F, 0x10, 0x94, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
					{ at(0x12EC, 0x130E), { 0xF3, 0x46, 0x0F, 0x10, 0xA4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
					{ at(0x25D2, 0x25EE), { 0xF3, 0x44, 0x0F, 0x10, 0x94, 0x86, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
				} },
			// BSUtilityShader::SetupTechnique, shadow mask split constants
			{ REL::RelocationID(100976, 107759),
				{
					{ 0x450, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0xA4, 0x05, 0x00, 0x00 }, 5, kEnd },
					{ 0x472, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0x98, 0x05, 0x00, 0x00 }, 5, kStart },
				} },
			// Volumetric lighting shadow constant writer
			{ REL::RelocationID(100310, 107027),
				{
					{ 0x9A, { 0xF3, 0x0F, 0x10, 0x96, 0xA4, 0x05, 0x00, 0x00 }, 4, kEnd },
					{ 0xBD, { 0xF3, 0x0F, 0x10, 0x96, 0xA8, 0x05, 0x00, 0x00 }, 4, kEnd1 },
				} },
			// ShadowSceneNode::ctor, BSShadowDirectionalLight allocation size
			{ REL::RelocationID(99686, 106320),
				{
					{ at(0x318, 0x344), { 0xBA, 0xB8, 0x05, 0x00, 0x00 }, 1, kExtendedAllocSize },
				} },
		};
	}

	// SE 1.5.97
	return {
		{ REL::RelocationID(101499, 108496),
			{
				{ 0xECB, { 0xF3, 0x42, 0x0F, 0x11, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, kStart },
				{ 0x1087, { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0x98, 0x05, 0x00, 0x00 }, 6, kStart },
				{ 0xEE9, { 0xF3, 0x42, 0x0F, 0x11, 0xB4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
				{ 0x110F, { 0xF3, 0x42, 0x0F, 0x10, 0x8C, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
				{ 0x11ED, { 0xF3, 0x46, 0x0F, 0x10, 0xA4, 0xBE, 0xA4, 0x05, 0x00, 0x00 }, 6, kEnd },
				{ 0x24C6, { 0xF3, 0x0F, 0x10, 0x8C, 0x8E, 0xA4, 0x05, 0x00, 0x00 }, 5, kEnd },
			} },
		{ REL::RelocationID(100976, 107759),
			{
				{ 0x450, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0xA4, 0x05, 0x00, 0x00 }, 5, kEnd },
				{ 0x475, { 0xF3, 0x0F, 0x10, 0x8C, 0x8A, 0x98, 0x05, 0x00, 0x00 }, 5, kStart },
			} },
		{ REL::RelocationID(100310, 107027),
			{
				{ 0x7D, { 0xF3, 0x41, 0x0F, 0x10, 0x96, 0xA4, 0x05, 0x00, 0x00 }, 5, kEnd },
				{ 0xB2, { 0xF3, 0x41, 0x0F, 0x10, 0x96, 0xA8, 0x05, 0x00, 0x00 }, 5, kEnd1 },
			} },
		{ REL::RelocationID(99686, 106320),
			{
				{ 0x317, { 0xBA, 0xB8, 0x05, 0x00, 0x00 }, 1, kExtendedAllocSize },
			} },
	};
}

ShadowCascadeExtension::SceneNodeCtorSites ShadowCascadeExtension::GetSceneNodeCtorSites()
{
	return Util::VersionedRelocation::Select<SceneNodeCtorSites>({ 0x2EF, 0x337 }, { 0x2F0, 0x338 }, { 0x31C, 0x364 });
}

bool ShadowCascadeExtension::VerifyAndApplyPatches()
{
	const auto patches = GetPatchTable();

	// Verify everything before writing anything, so the engine is never left half patched.
	for (const auto& functionPatch : patches) {
		const uintptr_t base = functionPatch.function.address();
		for (const auto& site : functionPatch.sites) {
			if (std::memcmp(reinterpret_cast<const void*>(base + site.funcOffset), site.expected.data(), site.expected.size()) != 0) {
				logger::warn("[Shadow Cascade Extension] Unexpected code at {:X}+{:X}", base, site.funcOffset);
				return false;
			}
		}
	}

	const uintptr_t sceneNodeCtor = REL::RelocationID(99686, 106320).address();
	const auto ctorSites = GetSceneNodeCtorSites();

	// MOV EBP,[rip+iNumSplits]. The displacement differs per build, so check where it points instead.
	const uintptr_t numSplitsRead = sceneNodeCtor + ctorSites.numSplitsRead;
	const auto* readCode = reinterpret_cast<const uint8_t*>(numSplitsRead);
	std::int32_t readDisplacement = 0;
	std::memcpy(&readDisplacement, readCode + 2, sizeof(readDisplacement));
	if (readCode[0] != 0x8B || readCode[1] != 0x2D || numSplitsRead + 6 + readDisplacement != REL::RelocationID(513757, 391727).address()) {
		logger::warn("[Shadow Cascade Extension] Unexpected iNumSplits read in ShadowSceneNode::ctor");
		return false;
	}

	const uintptr_t dirLightCtorCall = sceneNodeCtor + ctorSites.dirLightCtor;
	if (!Util::VersionedRelocation::IsCallTo(dirLightCtorCall, REL::RelocationID(101491, 108485).address())) {
		logger::warn("[Shadow Cascade Extension] Unexpected BSShadowDirectionalLight::ctor call site");
		return false;
	}

	for (const auto& functionPatch : patches) {
		const uintptr_t base = functionPatch.function.address();
		for (const auto& site : functionPatch.sites)
			REL::safe_write(base + site.funcOffset + site.valueOffset, &site.newValue, sizeof(site.newValue));
	}

	// MOV EBP,4; NOP. The descriptor array and shadowmap queue are always sized for the maximum.
	constexpr uint8_t kBootForMaxCascades[] = { 0xBD, static_cast<uint8_t>(kExtendedMaxCascades), 0x00, 0x00, 0x00, 0x90 };
	REL::safe_write(numSplitsRead, kBootForMaxCascades, sizeof(kBootForMaxCascades));

	stl::write_thunk_call<ShadowSceneNode_ctor_CreateDirLight>(dirLightCtorCall);
	return true;
}

void ShadowCascadeExtension::InstallVolumetricLightingFix()
{
	const uintptr_t writer = REL::RelocationID(100310, 107027).address();

	const uintptr_t callSite = REL::RelocationID(100308, 107025).address() + 0x9;
	if (!Util::VersionedRelocation::IsCallTo(callSite, writer)) {
		logger::warn("[Shadow Cascade Extension] Unexpected volumetric lighting call site; its third cascade stays broken");
		return;
	}
	stl::write_thunk_call<VolumetricLighting_WriteShadowConstants>(callSite);

	// AE calls the writer from a second place that SE routes through the wrapper above.
	if (REL::Module::IsAE()) {
		const uintptr_t secondCallSite = REL::ID(107023).address() + 0x1F3;
		if (Util::VersionedRelocation::IsCallTo(secondCallSite, writer))
			stl::write_thunk_call<VolumetricLighting_WriteShadowConstants>(secondCallSite);
		else
			logger::warn("[Shadow Cascade Extension] Unexpected second volumetric lighting call site");
	}
}

void ShadowCascadeExtension::Install()
{
	extended = VerifyAndApplyPatches();
	if (extended)
		logger::info("[Shadow Cascade Extension] 4 cascades supported");
	else
		logger::warn("[Shadow Cascade Extension] This executable is not supported; keeping the vanilla limit of 3 cascades");

	// Vanilla already breaks volumetric lighting at 3 cascades, so this applies either way.
	InstallVolumetricLightingFix();

	ClampSetting();
}

RE::Setting* ShadowCascadeExtension::GetSetting()
{
	return RE::GetINISetting(kSettingName);
}

void ShadowCascadeExtension::ClampSetting()
{
	auto* setting = GetSetting();
	if (!setting)
		return;

	const auto value = setting->GetInteger();
	const auto clamped = std::clamp(value, 1, static_cast<std::int32_t>(MaxCascades()));
	if (clamped != value) {
		logger::info("[Shadow Cascade Extension] Clamping {} {} -> {}", kSettingName, value, clamped);
		setting->data.i = clamped;
	}
}

void ShadowCascadeExtension::SaveSetting()
{
	auto* setting = GetSetting();
	if (!setting)
		return;

	auto* prefs = RE::INIPrefSettingCollection::GetSingleton();
	RE::INISettingCollection* owner = prefs->GetSetting(kSettingName) == setting ? prefs : RE::INISettingCollection::GetSingleton();
	if (!owner->WriteSetting(setting))
		logger::warn("[Shadow Cascade Extension] Failed to save {}", kSettingName);
}

void ShadowCascadeExtension::EnforceCascadeCount()
{
	auto* light = GetSunShadowLight();
	auto* setting = GetSetting();
	if (!light || light->shadowMapCount == 0 || !setting)
		return;

	// The first count seen is what the engine allocated for.
	if (bootCascadeCount == 0)
		bootCascadeCount = light->shadowMapCount;

	const auto desired = static_cast<uint32_t>(std::clamp(setting->GetInteger(), 1, static_cast<std::int32_t>(RuntimeMaxCascades())));
	const uint32_t previous = light->shadowMapCount;
	if (previous != desired) {
		logger::info("[Shadow Cascade Extension] Cascade count {} -> {}", previous, desired);
		light->shadowMapCount = desired;
		for (uint32_t cascade = previous; cascade < desired; cascade++)
			cascadeFade[cascade] = 0.0f;
	}

	const float step = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f) / kCascadeFadeDuration;
	for (uint32_t cascade = 0; cascade < kExtendedMaxCascades; cascade++)
		cascadeFade[cascade] = cascade < desired ? std::min(1.0f, cascadeFade[cascade] + step) : 1.0f;
}

ShadowCascadeExtension::AllocationSizeOverride::AllocationSizeOverride()
{
	if (!extended)
		return;
	setting = GetSetting();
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
		const uint32_t source = std::min(i, count - 1);
		a_start[i] = sourceStart[source];
		a_end[i] = sourceEnd[source];
	}
	return count;
}

RE::BSShadowDirectionalLight* ShadowCascadeExtension::ShadowSceneNode_ctor_CreateDirLight::thunk(void* a_memory, uint32_t a_count)
{
	auto* light = func(a_memory, std::clamp(a_count, 1u, kExtendedMaxCascades));
	// The vanilla constructor only zeroes the arrays the engine no longer uses.
	if (light)
		std::memset(reinterpret_cast<uint8_t*>(light) + kRelocatedStartOffset, 0, kExtendedAllocSize - kRelocatedStartOffset);
	return light;
}

void ShadowCascadeExtension::VolumetricLighting_WriteShadowConstants::thunk(void* a_context, RE::NiCamera* a_camera)
{
	func(a_context, a_camera);
	FixupVolumetricLightingConstants();
}

void ShadowCascadeExtension::FixupVolumetricLightingConstants()
{
	auto* light = GetSunShadowLight();
	if (!light || light->shadowMapCount < 3)
		return;
	auto& lightData = light->GetRuntimeData();
	if (lightData.shadowmapDescriptors.size() < 3)
		return;

	float start[4];
	float end[4];
	const uint32_t count = GetSplitDistances(light, start, end);
	if (count == 0)
		return;

	// CPU staging block for ISVolumetricLightingGenerateCS PerTechnique: float4x3 cascade
	// matrices at +0x80, split constants at +0x110.
	static REL::Relocation<float*> staging{ REL::RelocationID(527948, 414886) };
	float* block = staging.get();

	// Cascade 2 gets the transform the engine applies to cascades 0 and 1: world-to-light
	// with the camera-relative position adjustment folded into the translation row, transposed.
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
	constexpr size_t kFloatsPerMatrix = 12;
	std::memcpy(block + 0x80 / sizeof(float) + 2 * kFloatsPerMatrix, &transposed, kFloatsPerMatrix * sizeof(float));

	// The shader has three cascades; with four, its shadow range ends at cascade 2's far plane.
	const uint32_t vlCount = std::min(count, kVanillaMaxCascades);
	block[0x110 / sizeof(float) + 2] = WorldDistanceToShadowMapDepth(end[vlCount - 1], *globals::game::cameraNear, *globals::game::cameraFar);
	block[0x110 / sizeof(float) + 3] = static_cast<float>(vlCount);
}
