#pragma once

#include <algorithm>
#include <cmath>

namespace BodyFluidsJet
{
	// A strand this thick, game units, holds together as far as any does
	inline constexpr float FullRadius = 0.19f;

	struct Pressure
	{
		float speed, width;
	};

	// Speed and width of a pulse a share of the way through it, as shares of its peak: it builds up, and tapers at the end
	inline Pressure LaunchPressure(float share)
	{
		constexpr float taperStart = 0.67f;
		const float tail = std::clamp((share - taperStart) / (1.0f - taperStart), 0.0f, 1.0f);
		const float falloff = tail * tail * (3.0f - 2.0f * tail);
		return { std::lerp(0.716f, 1.0f, std::min(share / 0.12f, 1.0f)) * (1.0f - 0.26f * falloff), std::lerp(1.0f, 0.72f, falloff) };
	}

	// Leans off a unit direction by the tangent of an angle, on the side the azimuth gives, radians
	inline float3 Aim(const float3& forward, float azimuth, float deflection)
	{
		const float3 reference = std::abs(forward.z) < 0.95f ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 1.0f, 0.0f);
		float3 right = reference.Cross(forward);
		right.Normalize();
		const float3 up = forward.Cross(right);
		float3 aim = forward + right * (std::cos(azimuth) * deflection) + up * (std::sin(azimuth) * deflection);
		aim.Normalize();
		return aim;
	}
}
