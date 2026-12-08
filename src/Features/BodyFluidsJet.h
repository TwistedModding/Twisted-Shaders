#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

namespace BodyFluidsJet
{
	inline constexpr float FirstRadius = 0.19f;
	inline constexpr float LastRadius = 0.13f;

	struct Pulse
	{
		float start;  // seconds since the sequence began
		float duration;
		float speed;  // game units per second
		float radius;
		float azimuth = 0.0f;
		float deflection = 0.0f;
	};

	struct Pressure
	{
		float speed, width;
	};

	inline Pressure LaunchPressure(float share)
	{
		constexpr float taperStart = 0.67f;
		const float tail = std::clamp((share - taperStart) / (1.0f - taperStart), 0.0f, 1.0f);
		const float falloff = tail * tail * (3.0f - 2.0f * tail);
		return { std::lerp(0.58f, 0.81f, std::min(share / 0.12f, 1.0f)) * (1.0f - 0.26f * falloff), std::lerp(1.0f, 0.72f, falloff) };
	}

	template <class Random>
	std::vector<Pulse> Schedule(float amount, Random&& random)
	{
		const int count = static_cast<int>(random(6.0f, 10.0f));
		const float width = std::sqrt(amount);
		float start = 0.15f;
		float speed = random(90.0f, 150.0f);
		float azimuth = random(0.0f, 2.0f * std::numbers::pi_v<float>);
		std::vector<Pulse> pulses;
		pulses.reserve(2 * count);
		const auto radiusAt = [&](int rope) { return width * std::lerp(FirstRadius, LastRadius, static_cast<float>(rope) / static_cast<float>(2 * count - 1)); };
		for (int i = 0; i < count; ++i) {
			const float duration = random(0.20f, 0.32f);
			const float first = duration * random(0.43f, 0.57f);
			const float gap = random(0.09f, 0.13f);
			pulses.push_back({ start, first, speed, radiusAt(2 * i), azimuth, random(0.075f, 0.19f) });
			azimuth += random(1.85f, 2.55f);
			pulses.push_back({ start + first + gap, duration - first, speed * random(0.90f, 0.97f), radiusAt(2 * i + 1), azimuth, random(0.075f, 0.19f) });
			azimuth += random(1.85f, 2.55f);
			start += random(0.60f, 0.90f);
			speed *= random(0.78f, 0.88f);
		}
		return pulses;
	}

	inline float3 Aim(const float3& forward, const Pulse& pulse)
	{
		const float3 reference = std::abs(forward.z) < 0.95f ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 1.0f, 0.0f);
		float3 right = reference.Cross(forward);
		right.Normalize();
		const float3 up = forward.Cross(right);
		float3 aim = forward + right * (std::cos(pulse.azimuth) * pulse.deflection) + up * (std::sin(pulse.azimuth) * pulse.deflection);
		aim.Normalize();
		return aim;
	}
}
