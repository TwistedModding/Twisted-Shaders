#ifndef __BODY_FLUIDS_CONTACT_HLSLI__
#define __BODY_FLUIDS_CONTACT_HLSLI__

#ifdef __cplusplus
#include <algorithm>
#include <cmath>
#endif

namespace BodyFluidsContact
{
#ifdef __cplusplus
	using uint = unsigned;
#endif
	static const float ImpactSeconds = 0.24f;
	static const float SkinSink = 0.08f;
	static const float FilmSkirt = 1.3f;
	static const float MaxFilmDepth = 0.018f;
	static const uint ImpactFlag = 128u;
	static const uint ImpactShift = 8u;
	static const uint ImpactMask = ImpactFlag | (255u << ImpactShift);
	// Which fluid a point is, by number
	static const uint FluidShift = 16u;
	static const uint FluidMask = 15u << FluidShift;
	// A strand's thickness reaches the pixel shader with this much added for each number of its fluid. It is well
	// over twice what any strand measures.
	static const float FluidStride = 16.0f;

	inline float Unit(float x)
	{
#ifdef __cplusplus
		return std::clamp(x, 0.0f, 1.0f);
#else
		return saturate(x);
#endif
	}

	inline float Ease(float x)
	{
		x = Unit(x);
		return x * x * (3.0f - 2.0f * x);
	}

	inline float CoatWidth(float spread, float torso)
	{
		return 1.5f * spread * (1.0f - 0.16f * torso);
	}

	inline float CoatHeight(float radius, float spread, float torso)
	{
		const float thin = 0.23f + 0.39f * torso;
		const float blend = Ease((radius / spread - 0.14f) / 0.11f);
		return 0.80f / spread * (thin + (1.0f - thin) * blend) * (1.0f + 0.24f * torso);
	}

	inline float CoatDepth(float thickness)
	{
		return 0.65f * thickness / (1.0f + thickness / 0.16f);
	}

#ifdef __cplusplus
	struct Footprint
	{
		float u = 0.0f, v = 0.0f;
		float radius = 0.0f, stretch = 1.0f;
	};

	inline Footprint CircularFootprint(float uu, float vv, float uv, float worldRadius)
	{
		const float principal = 0.5f * (uu + vv + std::hypot(uu - vv, 2.0f * uv));
		const float secondary = principal > 0.0f ? (uu * vv - uv * uv) / principal : 0.0f;
		if (secondary <= std::max(1e-6f, 1e-4f * principal))
			return {};
		const float angle = 0.5f * std::atan2(2.0f * uv, uu - vv);
		return { -std::sin(angle), std::cos(angle), worldRadius / (std::sqrt(principal) * FilmSkirt), std::sqrt(principal / secondary) };
	}
#endif
}

#endif
