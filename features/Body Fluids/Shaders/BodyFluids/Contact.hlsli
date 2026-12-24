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
	static const uint SmearProfile = 1u;
	static const uint CoatProfile = 2u;
	static const uint JetProfile = 3u;
	static const uint JetFilm = 128u;
	static const float JetMean = 1.0f / 3.0f;
	static const float MaxFilmDepth = 0.018f;
	static const uint ImpactFlag = 128u;
	static const uint ImpactShift = 8u;
	static const uint ImpactMask = ImpactFlag | (255u << ImpactShift);
	// Which fluid a point is, by number
	static const uint FluidShift = 16u;
	static const uint FluidMask = 15u << FluidShift;
	static const uint JetFlag = 1u << 20u;
	static const uint WetJetFlag = 1u << 21u;
	static const uint PatchStride = 13u;  // count and up to twelve overlapping skin samples per segment
	static const uint DrawShift = 22u;
	static const uint BridgeFlag = 1u << 30u;
	static const float BendLimit = 0.25f;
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

	inline float Pinch(float draw) { return Ease(1.2f * draw); }
	inline float Retract(float draw) { return Ease(2.0f * draw - 1.0f); }

	struct Section
	{
		float area;
		float slope;
	};

	// Compact cross-section change and its derivative along the shaft.
	inline Section PendantLobe(float t, float center)
	{
		const float x = (t - center) * 5.0f;
		const float y = Unit(1.0f - x * x);
		Section result;
		result.area = y * y;
		result.slope = -20.0f * x * y;
		return result;
	}

	// Both profiles integrate to the 0.80 shaft area used by DropRadius.
	inline Section PendantSection(float t, float supply, float span)
	{
		const float q = 1.0f - t;
		const float q2 = q * q;
		const float q4 = q2 * q2;
		const float q8 = q4 * q4;
		const float q15 = q8 * q4 * q2 * q;
		const float depleted = 0.44f + 1.08f * t * t;
		const float fed = 0.46f + 0.24f * q + 3.74f * q15 * q;
		const float strength = Ease((span - 0.12f) / 1.28f);
		Section result;
		result.area = 0.80f + strength * (depleted + supply * (fed - depleted) - 0.80f);
		result.slope = strength * ((1.0f - supply) * 2.16f * t - supply * (0.24f + 59.84f * q15));
		// Equal-width lobes move volume from the loaded waist into the lower strand.
		const float stretch = Ease((span - 0.65f) / 4.6f);
		const float transfer = supply * Ease((span - 0.30f) / 1.3f) * (0.15f + 0.10f * stretch);
		const Section waist = PendantLobe(t, 0.32f + 0.085f * stretch);
		const Section swell = PendantLobe(t, 0.59f + 0.14f * stretch);
		result.area += transfer * (swell.area - waist.area);
		result.slope += transfer * (swell.slope - waist.slope);
		return result;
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
	// Skyrim can reserve a few D24 steps at the far plane. Both draws inherit the same viewport.
	constexpr bool SceneDepthRange(float minDepth, float maxDepth)
	{
		return minDepth == 0.0f && maxDepth >= 1.0f - 64.0f / 16777216.0f && maxDepth <= 1.0f;
	}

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

	// Pull the world-space ellipse back through the local UV derivatives. The two
	// projections measure how far a unit step in U or V runs along the streak.
	inline Footprint StreakFootprint(float uu, float vv, float uv, float u, float v, float width, float length)
	{
		const float k = 1.0f - (width * width) / (length * length);
		return CircularFootprint(uu - k * u * u, vv - k * v * v, uv - k * u * v, width);
	}
#endif
}

#endif
