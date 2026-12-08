#ifndef FOLIAGE_TRANSMISSION_HLSLI
#define FOLIAGE_TRANSMISSION_HLSLI

#include "Common/LightDisk.hlsli"
#include "Common/Math.hlsli"

namespace Foliage
{
	namespace Constants
	{
		static const float Wrap = 0.5f;
		static const float ScatterRoughness = 0.6f;
	}
}

// Cheap view-dependent foliage transmission shared by PBR, vanilla tree and grass lighting.
float GetFoliageTransmission(float NdotL, float VdotL, float2 disk = float2(0.0, 1.0))
{
	const float wrapDenominator = (1.0f + Foliage::Constants::Wrap) * (1.0f + Foliage::Constants::Wrap);
	float wrappedBacklight = LightDisk::WrappedCosine(-NdotL, Foliage::Constants::Wrap, 1.0f / wrapDenominator, disk);

	float forwardScatter = saturate(-VdotL);
	const float scatterAlpha2 = Foliage::Constants::ScatterRoughness * Foliage::Constants::ScatterRoughness;
	float scatterDenominator = forwardScatter * forwardScatter * (scatterAlpha2 - 1.0f) + 1.0f;
	float scatter = scatterAlpha2 / (Math::PI * scatterDenominator * scatterDenominator);

	return wrappedBacklight * scatter;
}

#endif  // FOLIAGE_TRANSMISSION_HLSLI
