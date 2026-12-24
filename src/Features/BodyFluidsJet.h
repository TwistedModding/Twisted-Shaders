#pragma once

#include <algorithm>
#include <cmath>
#include "BodyFluids/Contact.hlsli"

namespace BodyFluidsJet
{
	// A strand this thick, game units, holds together as far as any does
	inline constexpr float FullRadius = 0.19f;
	inline constexpr float SkinSpread = 1.30f;
	inline constexpr float SkinDrag = 5.5f;
	inline constexpr float DrawLimit = 4.2f;
	inline constexpr float PendantLimit = 5.25f;
	inline constexpr float FilmTransfer = 0.40f;

	// Volume per unit travel scales with bead width. A slow contact line leaves a thinner film.
	inline float SlidingRadius(float radius, float speed, float dt)
	{
		const float entrainment = std::sqrt(std::clamp(speed / 0.20f, 0.0f, 1.0f));
		return std::max(0.0f, radius - 0.0045f * entrainment * speed * dt);
	}

	// A sloping contact supports part of the bead until it reaches the underside.
	inline float SupportedLoad(float normalZ, float gravity)
	{
		const float down = std::clamp(-normalZ, 0.0f, 1.0f);
		return gravity * down * (1.0f - std::sqrt(down));
	}

	// A barely fed seed gathers at the free end. A sustained feed draws from a wider root.
	inline float PendantLoad(float mass)
	{
		const float t = std::clamp((mass - 0.0011f) / 0.00055f, 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	// While the donor still supplies the stem, replenishment opposes thinning.
	inline float NeckResistance(float tipMass, float available, float viscosity)
	{
		const float supply = std::max(0.0f, available);
		return 0.72f + (0.16f + 0.30f * PendantLoad(tipMass)) * std::sqrt(viscosity) + 0.60f * supply / std::max(tipMass + supply, 1e-6f);
	}

	inline float PendantLength(float neck, float tipRadius)
	{
		const float reach = std::lerp(48.0f, 112.0f, PendantLoad(tipRadius * tipRadius)) * tipRadius;
		return neck * (0.60f + 0.40f * neck) * std::min(PendantLimit, reach);
	}

	// Volume per length bounds the reach of an intact strand on the same patch of skin.
	inline float SkinReach(float mass, float otherMass)
	{
		constexpr float minSection = 0.05f * 0.05f;
		return std::min(1.65f, std::min(mass, otherMass) / minSection);
	}

	inline float DrawSkinLink(float draw, float length, float width, float alignment, float viscosity, float cohesion, float dt)
	{
		if (width <= 0.0f)
			return 1.0f;
		const float reach = SkinReach(width * width, width * width);
		const float slender = std::clamp((length / width - 3.0f) / 3.0f, 0.0f, 1.0f);
		const float turn = (0.80f - alignment) / 0.25f;
		const float stretch = (length / reach - 0.78f) / 0.22f;
		const float load = slender * std::clamp(std::max(turn, stretch), 0.0f, 1.0f);
		// After pinch-off starts the waist continues to drain even if the endpoints slow.
		const float rate = draw >= FilmTransfer ? std::max(0.5f, load) : load - 0.15f * (1.0f - load);
		return std::clamp(draw + dt * rate * 1.6f / std::sqrt(viscosity * cohesion), 0.0f, 1.0f);
	}

	// Keep the nozzle bore fixed. The slower tail thins as its neighbours pull away.
	inline float LaunchPressure(float share)
	{
		const float ramp = std::clamp(std::min(share / 0.14f, (1.0f - share) / 0.29f), 0.0f, 1.0f);
		return std::lerp(0.30f, 1.0f, ramp * (1.12f - 0.12f * ramp));
	}

	inline float BreakStretch(float radius, float cohesion)
	{
		const float bore = std::min(radius / FullRadius, 1.0f);
		return 1.0f + (0.35f + 0.63f * bore) * std::sqrt(cohesion);
	}

	inline float ExitSpeedRatio(float share)
	{
		// The core decelerates before the following material catches up.
		const float t = std::clamp((share - 0.16f) / 0.53f, 0.0f, 1.0f);
		const float envelope = 4.0f * t * (1.0f - t);
		return 1.0f - 0.13f * envelope * envelope;
	}

	// Keep the emission radius for mass accounting. The drawn core narrows under extension.
	inline float FlightRadius(float bore, float strain)
	{
		return 0.76f * bore / std::sqrt(1.0f + strain);
	}

	inline float FragmentLength(float span, float strain)
	{
		return span * (1.0f + std::min(0.8f, strain));
	}

	inline float ImpactRadius(float radius, float load, float normalSpeed, float viscosity)
	{
		const float speed = std::clamp(normalSpeed / (100.0f * std::sqrt(viscosity)), 0.0f, 2.0f);
		const float rim = radius * (2.5f + 4.0f * speed);
		return std::clamp(std::sqrt(rim * rim + 14.0f * load), 0.08f, 3.5f);
	}

	inline float WetRadius(float bore, float normalSpeed, float viscosity)
	{
		return bore * (1.15f + 0.55f * std::clamp(normalSpeed / (100.0f * std::sqrt(viscosity)), 0.0f, 1.0f));
	}

	// Solve mass = r² (section + cap r), where mass is volume / pi.
	inline float ProfileRadius(float mass, float cap, float section)
	{
		float radius = std::cbrt(mass / cap);
		if (section <= 0.0f || mass <= 0.0f)
			return radius;
		radius = std::min(radius, std::sqrt(mass / section));
		for (int i = 0; i < 3; ++i)
			radius -= (radius * radius * (section + cap * radius) - mass) / (radius * (2.0f * section + 3.0f * cap * radius));
		return radius;
	}

	inline float ContactRadius(float mass, float spread, float run)
	{
		return ProfileRadius(mass, 0.72f * spread, 0.45f * run);
	}

	inline float InteriorShare(float span, float radius, float exposed)
	{
		const float relative = span / std::max(radius, 1e-5f);
		return (1.0f - exposed) * BodyFluidsContact::Ease((relative - 0.5f) / 1.5f);
	}

	struct Bead
	{
		float depth;
		float load;
		float halfWidth;
	};

	// A landed parcel stores volume / pi, not its physical cross section. Scale
	// mobility by dome height and peeling by weight per unit contact line.
	inline Bead SkinBead(float mass, float spread)
	{
		const float cap = ContactRadius(mass, spread, 0.0f);
		const float height = 0.80f * cap / spread;
		const float width = 1.5f * spread * cap;
		return { 2.0f * height, 16.0f * mass / std::max(width, 1e-5f), width };
	}

	inline float ContactTransfer(float gap, float reach, float mobile, float capacity, float step)
	{
		if (gap >= reach || mobile <= 0.0f || capacity <= 0.0f)
			return 0.0f;
		return std::min(mobile * -std::expm1(-(1.0f - gap / reach) * step), capacity);
	}

	inline float DropRadius(float mass, bool hanging, float length = 0.0f)
	{
		// Most of the volume of an extended thread lies along the shaft.
		return ProfileRadius(mass, (hanging ? 1.9f : 1.25f) / 0.75f, 0.80f * length);
	}

	struct PendantSplit
	{
		float fraction;
		float retained;
		float draw;
	};

	// At rupture, find the section carrying the most weight per unit area.
	inline PendantSplit SplitPendant(float mass, float span, float nub, float minMass)
	{
		if (mass < 2.0f * minMass || span <= nub)
			return {};
		const float supply = PendantLoad(mass);
		const float radius = DropRadius(mass, true, span);
		constexpr int slices = 32;
		const float scale = radius * radius * span / slices;
		float above = 0.0f, peak = 0.0f;
		PendantSplit split{};
		for (int i = 0; i < slices; ++i) {
			const float t = static_cast<float>(i) / slices;
			const float stress = (mass - above) / BodyFluidsContact::PendantSection(t, supply, span).area;
			if (stress > peak) {
				peak = stress;
				split = { t, above, 0.0f };
			}
			above += scale * BodyFluidsContact::PendantSection(t + 0.5f / slices, supply, span).area;
		}
		if (split.retained < minMass || mass - split.retained < minMass)
			return {};
		// Invert PendantLength so the shorter stem resumes at its current extension.
		const float reach = PendantLength(1.0f, std::sqrt(split.retained));
		const float extension = (span * split.fraction - nub) / reach;
		if (extension <= 0.0f || extension >= 1.0f)
			return {};
		split.draw = (std::sqrt(0.36f + 1.6f * extension) - 0.6f) / 0.8f;
		return split;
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
