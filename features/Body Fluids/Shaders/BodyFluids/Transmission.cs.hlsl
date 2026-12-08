#include "Common/ColorManagement.hlsli"

float3 DecodeFluidScene(float3 stored)
{
	return ColorManagement::SceneToLinear(PreExposure::Decode(stored));
}

float3 DecodeFluidRadiance(float3 stored)
{
	return PreExposure::Decode(stored);
}

float3 EncodeFluidScene(float3 linearColor)
{
	return PreExposure::Encode(ColorManagement::LinearToScene(linearColor));
}

#include "BodyFluids/TransmissionResolve.hlsli"
