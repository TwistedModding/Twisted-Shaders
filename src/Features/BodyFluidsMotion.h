#pragma once

#include <algorithm>
#include <cmath>

namespace BodyFluidsMotion
{
	inline constexpr double FixedStep = 1.0 / 120.0;
	inline constexpr float Gravity = 686.0f;
	inline constexpr float ReleaseDose = 0.12f;

	struct Contact
	{
		float viscosity;
		float adhesion;
		float friction;
		float maxDepthRatio = 1.30f;
	};

	inline float3 Tangent(const float3& vector, const float3& normal)
	{
		return vector - normal * vector.Dot(normal);
	}

	// Approximate the short supported arc at the upper contact. Beyond it the strand is free.
	inline float3 RimOffset(const float3& upper, const float3& lower, const float3& normal, float radius)
	{
		float3 outward = upper - lower;
		const float height = outward.z;
		outward.z = 0.0f;
		const float reach = outward.Length();
		if (reach <= std::max(radius, 1e-5f) || height <= 0.0f)
			return {};
		outward /= reach;
		const float facing = normal.Dot(outward);
		if (facing <= 0.0f || normal.z <= 0.0f)
			return {};
		const float depth = std::min({ 0.25f * height, 0.35f * reach, 6.0f * radius });
		const float clearance = std::min((radius + 0.5f * normal.z * depth) / facing, 0.40f * reach);
		return outward * clearance - float3(0, 0, depth);
	}

	// One length constraint lets material slide through the bend. The gradient of
	// the sum of the two distances gives the direction of the resultant tension.
	inline void TautenBridge(float3& position, float3& velocity, const float3& rim, const float3& lower, float length, float dt)
	{
		length = std::max(length, float3::Distance(rim, lower));
		// The two legs carry mass in proportion to length. Sliding material from
		// one leg to the other changes the height of its centre of mass.
		const float3 aDir = position - rim;
		const float3 bDir = position - lower;
		const float3 transfer = aDir / std::max(aDir.Length(), 1e-5f) - bDir / std::max(bDir.Length(), 1e-5f);
		const float3 impulse = transfer * (0.5f * Gravity * dt * (lower.z - rim.z) / std::max(length, 1e-5f));
		velocity += impulse - float3(0, 0, Gravity * dt);
		position += velocity * dt;
		const float3 predicted = position;
		for (int pass = 0; pass < 3; ++pass) {
			const float3 a = position - rim;
			const float3 b = position - lower;
			const float u = a.Length(), v = b.Length();
			const float excess = u + v - length;
			if (excess <= 1e-5f || std::min(u, v) < 1e-5f)
				break;
			const float3 gradient = a / u + b / v;
			position -= gradient * (excess / std::max(gradient.LengthSquared(), 1e-5f));
		}
		velocity += (position - predicted) / dt;
	}

	inline float3 Transport(const float3& velocity, const float3& from, const float3& to)
	{
		const float denominator = 1.0f + from.Dot(to);
		return denominator > 0.05f ? velocity - (from + to) * (velocity.Dot(to) / denominator) : Tangent(velocity, to);
	}

	inline float Mobility(float height, float maxDepthRatio = 1.30f)
	{
		const float depth = std::clamp(height / 0.20f, 0.15f, maxDepthRatio);
		return depth * depth;
	}

	inline float Grip(float grip, float speed, float height, float dt)
	{
		constexpr float recovery = 5.0f;
		const float rate = recovery + speed / std::max(4.0f * height, 0.15f);
		return std::lerp(grip, recovery / rate, -std::expm1(-rate * dt));
	}

	inline float YieldAcceleration(float height, float adhesion, float grip)
	{
		return std::lerp(86.0f, 240.0f, grip) * adhesion / std::max(height / 0.20f, 0.20f);
	}

	inline float3 SurfaceVelocity(const float3& velocity, const float3& normal, const float3& force, float height, Contact material, float grip, float dt)
	{
		const float drag = std::lerp(600.0f, 1020.0f, grip) * material.viscosity / Mobility(height, material.maxDepthRatio);
		const float traction = YieldAcceleration(height, material.adhesion, grip);
		const float normalFriction = material.friction * std::max(-force.Dot(normal), 0.0f);
		const float3 drive = Tangent(force, normal);
		const float3 tangent = Tangent(velocity, normal);
		if (tangent.LengthSquared() < 1e-6f && drive.LengthSquared() <= (traction + normalFriction) * (traction + normalFriction))
			return {};
		const float response = -std::expm1(-drag * dt);
		const float resistance = 0.78f * traction + normalFriction;
		const float3 candidate = tangent * (1.0f - response) + drive * (response / drag);
		const float speed = candidate.Length();
		return speed > 1e-5f ? candidate * std::max(1.0f - resistance * response / (drag * speed), 0.0f) : float3{};
	}

	inline float PeelDose(float previous, float outward, float radius, float spread, float adhesion, float grip, float dt)
	{
		const float holding = std::lerp(56.0f, 125.0f, grip) * adhesion * std::sqrt(spread);
		const float overload = outward * radius / holding - 1.0f;
		const float gain = overload > 0.0f ? std::min(overload, 2.0f) : -2.0f;
		return std::clamp(previous + dt * gain, 0.0f, ReleaseDose);
	}

	inline float SurfaceFlow(float head, float separation, float height, float adhesion, float grip)
	{
		const float yieldHead = YieldAcceleration(height, adhesion, grip) * separation / Gravity;
		return Mobility(height) * std::clamp(head - yieldHead, 0.0f, 1.0f);
	}

	inline float DripReserve(float area, float grip)
	{
		return std::min(area, std::max(0.07f * 0.07f, area * std::lerp(0.55f, 0.72f, grip)));
	}

	// A heavier tip draws out the neck faster. Adhesion governs seeding at the surface.
	inline float NeckRate(float tipRadius, float viscosity, float cohesion)
	{
		return std::clamp(tipRadius / 0.10f, 0.25f, 2.0f) / std::sqrt(viscosity * cohesion);
	}

	inline float3 CurvedForce(const float3& force, const float3& normal, const float3& velocity, const float3& normalChange)
	{
		// Along a convex surface, the contact must supply centripetal acceleration to keep the fluid on it.
		return force + normal * std::clamp(velocity.Dot(normalChange), -Gravity, Gravity);
	}

	inline void TrackCarrier(float3& velocity, float3& acceleration, const float3& sample, float dt, float speedLimit)
	{
		if (dt <= 0.0f)
			return;
		if (!(sample.LengthSquared() <= speedLimit * speedLimit)) {
			velocity = acceleration = {};
			return;
		}
		const float3 change = sample - velocity;
		const float response = -std::expm1(-18.0f * dt);
		velocity += change * response;
		const float3 estimate = change * (response / dt);
		const float limited = std::min(1.0f, 2.0f * Gravity / std::max(estimate.Length(), 1.0f));
		acceleration += (estimate * limited - acceleration) * response;
	}

	inline int RequiredSubsteps(float travel, float restLength, float minimumRest)
	{
		return std::max(1, static_cast<int>(std::ceil(std::min(travel / std::max(0.5f * restLength, minimumRest), 3.0f))));
	}

	inline float ConstraintStiffness(float rate, float dt, int passes)
	{
		return -std::expm1(-rate * dt / static_cast<float>(passes));
	}

	inline float BreakLength(float restLength, float radius, float fullRadius, float thinStretch, float fullStretch)
	{
		return restLength * std::lerp(thinStretch, fullStretch, std::min(radius / fullRadius, 1.0f));
	}

	inline bool ContactOverlap(float distance, float firstRadius, float secondRadius)
	{
		return distance <= 0.60f * (firstRadius + secondRadius);
	}

	inline bool SegmentNear(const float3& from, const float3& to, const float3& contact, float radius)
	{
		const float3 path = to - from;
		const float3 offset = contact - from;
		const float t = std::clamp(offset.Dot(path) / std::max(path.LengthSquared(), 1e-8f), 0.0f, 1.0f);
		return (offset - path * t).LengthSquared() <= radius * radius;
	}

	// The midpoint may swing across the chord, but should never fold the curve back on itself.
	inline float3 PendantBend(const float3& chord, const float3& fromTip)
	{
		const float span = chord.LengthSquared();
		if (span < 1e-8f)
			return {};
		const float3 offset = fromTip - chord * (fromTip.Dot(chord) / span);
		return offset * std::sqrt(std::min(1.0f, 0.09f * span / std::max(offset.LengthSquared(), 1e-8f)));
	}

	inline bool TouchesBelow(const float3& root, const float3& previous, const float3& tip, const float3& contact, const float3& normal, float radius, bool swept = false)
	{
		if (contact.z >= root.z - radius || normal.z < -0.25f)
			return false;
		const bool approaching = normal.z > 0.0f || (tip - previous).Dot(normal) < 0.0f;
		return swept || (approaching && (previous - contact).Dot(normal) >= -0.5f * radius &&
		                  SegmentNear(previous, tip, contact, radius));
	}

	inline float2 RunAxis(float2 axis, const float2& slide, const float3& u, const float3& v, float speed, float dt)
	{
		// Keep the contact line oriented through brief stops and bends on a moving chart.
		if (speed > 1e-4f) {
			const float weight = -std::expm1(-dt / 0.08f);
			axis += (slide / speed - axis) * weight;
		}
		const float extent = (u * axis.x + v * axis.y).Length();
		return axis / std::max(extent, 1.0f);
	}

	inline float2 TextureVelocity(const float3& velocity, const float3& alongU, const float3& alongV)
	{
		const float uu = alongU.Dot(alongU), uv = alongU.Dot(alongV), vv = alongV.Dot(alongV);
		const float determinant = uu * vv - uv * uv;
		if (determinant <= std::max(1e-6f, 1e-4f * uu * vv))
			return {};
		const float u = velocity.Dot(alongU), v = velocity.Dot(alongV);
		return { (vv * u - uv * v) / determinant, (uu * v - uv * u) / determinant };
	}

	inline float3 MixedVelocity(const float3& first, float firstMass, const float3& second, float secondMass)
	{
		const float total = firstMass + secondMass;
		return total > 0.0f ? (first * firstMass + second * secondMass) / total : float3{};
	}

	inline void ExchangeViscosity(float3& first, float firstMass, float3& second, float secondMass, float rate, float dt)
	{
		const float total = firstMass + secondMass;
		if (total <= 1e-8f)
			return;
		const float3 exchange = (second - first) * (-std::expm1(-rate * dt) / total);
		first += exchange * secondMass;
		second -= exchange * firstMass;
	}

	inline float Redistribute(float& first, float& second, float requested)
	{
		const float total = first + second;
		const float taken = std::min(requested, 0.45f * total);
		if (total > 0.0f) {
			const float fraction = taken / total;
			first *= 1.0f - fraction;
			second *= 1.0f - fraction;
		}
		return taken;
	}

	template <class Step>
	void Advance(double& debt, double elapsed, Step&& step)
	{
		debt += elapsed;
		while (debt + 1e-9 >= FixedStep) {
			debt -= FixedStep;
			step(static_cast<float>(FixedStep), debt);
		}
		debt = std::max(debt, 0.0);
	}

	inline float FrameShare(double elapsed, double remaining)
	{
		return elapsed > 0.0 ? static_cast<float>(std::clamp(1.0 - remaining / elapsed, 0.0, 1.0)) : 1.0f;
	}
}
