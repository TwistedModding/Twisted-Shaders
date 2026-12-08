#pragma once

#include <algorithm>
#include <cmath>
#include <span>

/// A small position-based solver: particles, and links between them that pull once they are drawn out.
/// Nothing here knows what the particles are. The records are laid out to go into GPU buffers as they are,
/// so that a compute shader can take the same step over the same data.
namespace Particles
{
	struct Particle
	{
		float3 position;
		float freedom;  // inverse mass; zero for a fixed anchor
		float3 velocity;
		float drag;  // share of its speed lost each second
	};
	static_assert(sizeof(Particle) == 32);

	struct Link
	{
		uint32_t first;
		uint32_t second;
		float length;     // it pulls once its ends are further apart than this
		float stiffness;  // share of what it is drawn out by that one pass takes up
	};
	static_assert(sizeof(Link) == 16);

	/** @brief Moves the particles that can move on by a step, under a_gravity. */
	inline void Integrate(std::span<Particle> a_particles, const float3& a_gravity, float a_step)
	{
		for (auto& particle : a_particles) {
			if (particle.freedom <= 0.0f)
				continue;
			const float dragTime = particle.drag * a_step;
			const float lost = -std::expm1(-dragTime);
			const float travel = dragTime > 1e-4f ? lost / particle.drag : a_step;
			const float falling = dragTime > 1e-4f ? (a_step - travel) / particle.drag : 0.5f * a_step * a_step;
			particle.position += particle.velocity * travel + a_gravity * falling;
			particle.velocity = particle.velocity * (1.0f - lost) + a_gravity * travel;
		}
	}

	/** @brief Pulls stretched links together with a bounded correction speed per link. */
	inline void Tauten(std::span<Particle> a_particles, std::span<const Link> a_links, float a_step, int a_passes, float a_maxSpeed = 72.0f)
	{
		if (a_passes <= 0 || a_step <= 0.0f)
			return;
		const float correctionLimit = a_maxSpeed * a_step / static_cast<float>(a_passes);
		for (int pass = 0; pass < a_passes; ++pass) {
			for (const auto& link : a_links) {
				auto& first = a_particles[link.first];
				auto& second = a_particles[link.second];
				const float freedom = first.freedom + second.freedom;
				const float3 across = second.position - first.position;
				const float length = across.Length();
				if (freedom <= 0.0f || length <= link.length || length < 1e-4f)
					continue;
				const float contraction = std::min(link.stiffness * (length - link.length), correctionLimit);
				const float3 pull = across * (contraction / (length * freedom));
				first.position += pull * first.freedom;
				first.velocity += pull * (first.freedom / a_step);
				second.position -= pull * second.freedom;
				second.velocity -= pull * (second.freedom / a_step);
			}
		}
	}
}
