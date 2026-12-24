#include <array>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <directxtk/SimpleMath.h>

using float2 = DirectX::SimpleMath::Vector2;
using float3 = DirectX::SimpleMath::Vector3;

#include "Features/BodyFluidsJet.h"
#include "BodyFluids/Contact.hlsli"
#include "Features/BodyFluidsMotion.h"
#include "Utils/Particles.h"

namespace
{
	using namespace BodyFluidsMotion;
	constexpr int seconds = 3;
	constexpr int ticks = seconds * 120;
	constexpr float step = static_cast<float>(FixedStep);
	const float3 gravity(0, 0, -Gravity);
	const float3 plateNormal(0.6f, 0, 0.8f);
	const float3 plateTangent(0.8f, 0, -0.6f);

	void Require(bool passed, const char* message)
	{
		if (!passed)
			throw std::runtime_error(message);
	}

	struct Sample
	{
		std::string_view scene;
		int tick, id;
		float3 place;
		float mass, speed;
		bool connected;
	};

	struct State
	{
		float3 plate[3]{}, plateVelocity[3]{};
		float3 curvedVelocity{ 1.8f * std::cos(0.65f), 0, -1.8f * std::sin(0.65f) };
		float3 moving{}, movingVelocity{}, carrier{}, acceleration{};
		std::array<float, 2> mass{ 0.18f * 0.18f, 0.18f * 0.18f };
		std::array<Particles::Particle, 2> rope{};
		float curveAngle = 0.65f, surfaceSlip = 0, maxNormalError = 0, maxMassError = 0, peakCorrection = 0;
		float sampleError = 0, loadedGap = 0;
		int tick = 0, detached = 0, torn = 0, merged = 0, maxSubsteps = 1;
	};

	State Run(int fps, float cohesion, std::vector<Sample>* trace)
	{
		State state;
		state.rope = { Particles::Particle{ { 0, 0, 5 }, 1.0f / state.mass[0], {}, 0 },
			Particles::Particle{ { 0.23f, 0, 5 }, 1.0f / state.mass[1], {}, 0 } };
		const std::array contact{ Contact{ 1, 1, 0.16f }, Contact{ 3, 1, 0.16f }, Contact{ 1, 4, 0.16f } };
		const float initialMass = state.mass[0] + state.mass[1];
		const auto record = [&](std::string_view scene, int id, float3 place, float mass, float3 velocity, bool connected) {
			if (trace)
				trace->push_back({ scene, state.tick, id, place, mass, velocity.Length(), connected });
		};

		double debt = 0;
		float releaseLoadTime = 0.0f;
		float plateGrip[3]{}, curvedGrip = 0.0f, movingGrip = 0.0f;
		constexpr float movingRadius = 0.30f, movingSpread = 1.25f;
		constexpr float movingHeight = movingRadius / movingSpread;
		const auto normalAt = [](float time) {
			const float angle = std::clamp(time - 0.45f, 0.0f, 1.0f) * 3.0f;
			return float3(std::sin(angle), 0, std::cos(angle));
		};
		const auto anchorAt = [&](float time, float slip) {
			const float3 normal = normalAt(time);
			return float3(time * 0.38f + 0.24f * std::sin(time * 5.0f), 0, 0) + normal * 0.72f +
				float3(normal.z, 0, -normal.x) * slip;
		};
		for (int frame = 0; frame < fps * seconds; ++frame) {
			const double delta = 1.0 / fps;
			Advance(debt, delta, [&](float dt, double remaining) {
				++state.tick;
				const float time = static_cast<float>(state.tick) * dt;
				const float sampleTime = (static_cast<float>(frame) + FrameShare(delta, remaining)) / static_cast<float>(fps);
				state.sampleError = std::max(state.sampleError, std::abs(sampleTime - time));

				for (int i = 0; i < 3; ++i) {
					auto& velocity = state.plateVelocity[i];
					plateGrip[i] = Grip(plateGrip[i], velocity.Length(), 0.12f, dt);
					velocity = SurfaceVelocity(velocity, plateNormal, gravity, 0.12f, contact[i], plateGrip[i], dt);
					state.plate[i] += velocity * dt;
					record("plate", i, state.plate[i], 0.0144f, velocity, true);
				}

				constexpr float radius = 2.5f;
				const float3 oldNormal(std::sin(state.curveAngle), 0, std::cos(state.curveAngle));
				state.curveAngle += state.curvedVelocity.Length() * dt / radius;
				const float3 normal(std::sin(state.curveAngle), 0, std::cos(state.curveAngle));
				const float3 parallel = Transport(state.curvedVelocity, oldNormal, normal);
				state.maxNormalError = std::max(state.maxNormalError, std::abs(parallel.Dot(normal)));
				const float3 load = CurvedForce(gravity, normal, parallel, parallel / radius);
				curvedGrip = Grip(curvedGrip, parallel.Length(), 0.16f, dt);
				state.curvedVelocity = SurfaceVelocity(parallel, normal, load, 0.16f, contact[0], curvedGrip, dt);
				record("curve", 0, normal * radius, 0.0121f, state.curvedVelocity, true);

				const float3 movingNormal = normalAt(time);
				const float3 anchor = anchorAt(time, 0);
				if (!state.detached) {
					const auto sample = (anchorAt(time, state.surfaceSlip) - anchorAt(time - dt, state.surfaceSlip)) / dt;
					TrackCarrier(state.carrier, state.acceleration, sample, dt, 150.0f);
					const float3 effective = gravity - state.acceleration;
					const float3 carriedTangent = Transport(state.movingVelocity, normalAt(time - dt), movingNormal);
					movingGrip = Grip(movingGrip, carriedTangent.Length(), movingHeight, dt);
					state.movingVelocity = SurfaceVelocity(carriedTangent, movingNormal, effective, movingHeight, contact[0], movingGrip, dt);
					state.surfaceSlip += state.movingVelocity.Dot(float3(movingNormal.z, 0, -movingNormal.x)) * dt;
					state.moving = anchorAt(time, state.surfaceSlip);
					releaseLoadTime = PeelDose(releaseLoadTime, effective.Dot(movingNormal), movingRadius, movingSpread, 1.0f, movingGrip, dt);
					if (releaseLoadTime >= ReleaseDose) {
						state.detached = state.tick;
						state.movingVelocity += state.carrier;
					}
				} else {
					std::array free{ Particles::Particle{ state.moving, 1, state.movingVelocity, 0.4f } };
					Particles::Integrate(free, gravity, dt);
					state.moving = free[0].position;
					state.movingVelocity = free[0].velocity;
				}
				record("anchor", 0, anchor, 0, {}, !state.detached);
				record("moving", 0, state.moving, movingRadius * movingRadius, state.movingVelocity, !state.detached);

				auto& first = state.rope[0];
				auto& second = state.rope[1];
				if (!state.torn && time > 0.30f)
					second.velocity.x += 850.0f * dt;
				if (state.tick == 37)
					second.velocity.x += 32.0f;
				if (state.tick == 61)
					second.velocity.x += 720.0f;
				const int substeps = RequiredSubsteps((second.velocity - first.velocity).Length() * dt, 0.23f, 0.05f);
				state.maxSubsteps = std::max(state.maxSubsteps, substeps);
				const float interval = dt / static_cast<float>(substeps);
				if (!state.torn) {
					const std::array links{ Particles::Link{ 0, 1, 0.93f * 0.23f, ConstraintStiffness(42.0f * cohesion, interval, 2) } };
					for (int sub = 0; sub < substeps; ++sub) {
						ExchangeViscosity(first.velocity, state.mass[0], second.velocity, state.mass[1], 26.0f, interval);
						Particles::Integrate(state.rope, {}, interval);
						const float before = second.velocity.x;
						Particles::Tauten(state.rope, links, interval, 2);
						state.peakCorrection = std::max(state.peakCorrection, std::abs(second.velocity.x - before));
					}
					const float gap = (second.position - first.position).Length();
					if (state.tick < 61)
						state.loadedGap = std::max(state.loadedGap, gap);
					if (gap > BreakLength(0.23f, 0.18f, BodyFluidsJet::FullRadius, 6.5f, 10.0f))
						state.torn = state.tick;
				} else if (!state.merged) {
					// Opposite walls turn the test pieces back toward a common patch.
					first.velocity.x = std::clamp(std::abs(first.velocity.x), 0.25f, 8.0f);
					second.velocity.x = -std::clamp(std::abs(second.velocity.x), 0.25f, 8.0f);
					Particles::Integrate(state.rope, {}, dt);
					if (ContactOverlap((second.position - first.position).Length(), std::sqrt(state.mass[0]), std::sqrt(state.mass[1]))) {
						first.position = (first.position + second.position) * 0.5f;
						first.velocity = MixedVelocity(first.velocity, state.mass[0], second.velocity, state.mass[1]);
						state.mass[0] += state.mass[1];
						state.mass[1] = 0;
						state.merged = state.tick;
					}
				} else {
					first.position += first.velocity * dt;
					first.velocity *= std::exp(-8.0f * dt);
				}
				state.maxMassError = std::max(state.maxMassError, std::abs(state.mass[0] + state.mass[1] - initialMass));
				record("rope", 0, first.position, state.mass[0], first.velocity, !state.torn);
				if (!state.merged)
					record("rope", 1, second.position, state.mass[1], second.velocity, !state.torn);
			});
		}
		return state;
	}

	void RecordPulses(std::vector<Sample>& trace)
	{
		constexpr struct
		{
			float start, speed, radius, azimuth, deflection;
		} pulses[]{ { 0.1f, 110, 0.19f, 0, 0 }, { 0.4f, 100, 0.17f, 0.6f, 0.12f }, { 0.75f, 85, 0.15f, 3.4f, 0.12f }, { 1.1f, 70, 0.13f, 1.8f, 0.15f } };
		const float3 forward(1, 0, 0);
		for (int id = 0; id < 4; ++id) {
			const auto& pulse = pulses[id];
			const int launchTick = static_cast<int>(std::ceil(pulse.start / step));
			const auto heading = BodyFluidsJet::Aim(forward, pulse.azimuth, pulse.deflection);
			std::array<Particles::Particle, 1> point{ Particles::Particle{ { 0, 0, 4 }, 1, heading * pulse.speed *
				BodyFluidsJet::LaunchPressure(0.30f), 0.4f } };
			for (int tick = launchTick; tick <= ticks; ++tick) {
				auto& particle = point[0];
				if (particle.position.z > 0) {
					const auto before = particle.position;
					Particles::Integrate(point, gravity, step);
					if (particle.position.z <= 0) {
						particle.position = float3::Lerp(before, particle.position, before.z / (before.z - particle.position.z));
						particle.position.z = 0;
						particle.velocity = {};
					}
				}
				trace.push_back({ "pulse", tick, id, particle.position, pulse.radius * pulse.radius, particle.velocity.Length(), particle.position.z > 0 });
			}
		}
	}
}

int main(int argc, char** argv)
{
	try {
		Require(argc == 2, "usage: Motion <motion.csv>");
		std::vector<Sample> trace;
		const State baseline = Run(60, 0.25f, &trace);
		const State high = Run(60, 4.0f, nullptr);
		std::cout << "Rope separation/merge ticks at low and high cohesion: " << baseline.torn << '/' << baseline.merged
			<< " and " << high.torn << '/' << high.merged << '\n';
		Require(baseline.tick == ticks && baseline.sampleError < 1e-6f, "fixed step or interpolated emitter clock");
		Require(baseline.plate[0].Length() < 0.901649f * 0.30f && baseline.plate[0].Length() > baseline.plate[1].Length() * 2 &&
			baseline.plate[1].Length() > baseline.plate[2].Length(), "plate creep or viscosity and adhesion ordering");
		Require(baseline.maxNormalError < 1e-5f && baseline.curveAngle > 0.70f, "curved tangent motion");
		Require(baseline.detached > 100 && baseline.detached < 220, "moving and rotating surface release");
		Require(baseline.torn && baseline.merged > baseline.torn && high.loadedGap < baseline.loadedGap, "separation, merging, or cohesion");
		Require(baseline.maxSubsteps > 1 && baseline.peakCorrection <= 72.0001f, "adaptive solve or velocity correction");
		Require(baseline.maxMassError < 1e-7f, "mass changed during separation or merge");
		for (int fps : { 30, 144, 240 }) {
			std::vector<Sample> comparison;
			const State result = Run(fps, 0.25f, &comparison);
			Require(result.sampleError < 1e-6f && comparison.size() == trace.size(), "frame-rate sample count or interpolation");
			for (size_t i = 0; i < trace.size(); ++i)
				Require(trace[i].place == comparison[i].place && trace[i].mass == comparison[i].mass &&
					trace[i].speed == comparison[i].speed && trace[i].connected == comparison[i].connected, "frame-rate dependent trajectory");
		}
		float m1 = .03f, m2 = .08f;
		float3 v1(12, 0, 0), v2(-3, 0, 0);
		const float3 momentum = v1 * m1 + v2 * m2;
		ExchangeViscosity(v1, m1, v2, m2, 26, step);
		Require((v1 * m1 + v2 * m2 - momentum).Length() < 1e-6f && v1.x - v2.x < 15, "viscous momentum");
		const float mass = m1 + m2;
		const float split = Redistribute(m1, m2, 1.0f);
		Require(std::abs(m1 + m2 + split - mass) < 1e-7f, "remeshing mass");
		std::array stretched{ Particles::Particle{ {}, 0, {}, 0.4f }, Particles::Particle{ { 25, 0, 0 }, 1, {}, 0.4f } };
		const std::array taut{ Particles::Link{ 0, 1, 1, 1 } };
		Particles::Tauten(stretched, taut, step, 2);
		Require(std::abs(stretched[1].velocity.Length() - 72.0f) < 1e-4f && stretched[0].position.LengthSquared() == 0,
			"correction limit or fixed anchor");
		auto subdivided = stretched;
		Particles::Integrate(stretched, gravity, step);
		for (int substep = 0; substep < 3; ++substep)
			Particles::Integrate(subdivided, gravity, step / 3.0f);
		Require((stretched[1].position - subdivided[1].position).Length() < 5e-5f &&
			(stretched[1].velocity - subdivided[1].velocity).Length() < 5e-5f, "adaptive steps changed unconstrained gravity or drag");
		const auto uv = TextureVelocity({ 3, 2, 0 }, { 4, 0, 0 }, { 2, 4, 0 });
		Require((float3(4, 0, 0) * uv.x + float3(2, 4, 0) * uv.y - float3(3, 2, 0)).Length() < 1e-6f, "UV Jacobian");
		const float3 normal(1, 0, 0);
		const float3 curvedForce = CurvedForce({}, normal, { 0, 10, 0 }, { 0, 20, 0 });
		const auto overload = [&](float adhesion) { return PeelDose(0, curvedForce.Dot(normal), .38f, 1, adhesion, 0, step); };
		Require(std::abs(curvedForce.x - 200.0f) < 1e-5f && overload(1) > 0 && overload(4) == 0,
			"curvature or adhesion does not affect release");
		const Contact defaultContact{ 1, 1, .08f };
		const float weakened = Grip(1, 20, .06f, .25f);
		Require(weakened < .25f && Grip(weakened, 0, .06f, .5f) > .9f, "sliding did not weaken grip or rest did not restore it");
		Require(SurfaceVelocity({}, normal, gravity, .06f, defaultContact, 1, step).LengthSquared() == 0 &&
			SurfaceVelocity({}, normal, gravity, .22f, defaultContact, 1, step).LengthSquared() > 0,
			"a thin vertical deposit slipped, or a thick deposit failed to creep");
		Require(SurfaceFlow(.35f, 1, .10f, 1, 1) == 0 && SurfaceFlow(.85f, 1, .10f, 1, 1) > 0,
			"pressure bypassed contact yield, or failed to overcome it");
		const float shortImpulse = PeelDose(0, 2 * Gravity, .22f, 1, 1, 1, .025f);
		Require(shortImpulse > 0 && shortImpulse < ReleaseDose &&
			PeelDose(shortImpulse, 0, .22f, 1, 1, 1, .03f) == 0 &&
			PeelDose(0, Gravity, .10f, 1, 1, 1, 1) == 0, "brief impulse or a small settled deposit caused release");
		Require(std::abs(DripReserve(0.04f, 1) / 0.04f - 0.72f) < 1e-5f, "drip retained the wrong fraction of the donor");
		const float neck = NeckRate(.1f, 1, 1);
		Require(NeckRate(.16f, 1, 1) > neck && NeckRate(.1f, 2, 1) < neck && NeckRate(.1f, 1, 2) < neck,
			"drip lifetime did not respond to loading, viscosity and cohesion");
		const float resistance = BodyFluidsJet::NeckResistance(.002f, 0, 1.4f);
		const float hangTime = resistance / NeckRate(.044f, 1.4f, 1.2f);
		Require(hangTime > 3.5f && hangTime < 4 && BodyFluidsJet::NeckResistance(.002f, .001f, 1.4f) > resistance &&
			BodyFluidsJet::NeckResistance(.002f, -.001f, 1.4f) == resistance, "fed or depleted jet stem lifetime");
		const float extended = BodyFluidsJet::PendantLength(1, .044f);
		constexpr float nub = .05f, seed = .0009f;
		using BodyFluidsJet::SplitPendant;
		constexpr float fullSpan = BodyFluidsJet::PendantLimit + nub;
		Require(SplitPendant(.0017f, fullSpan, nub, seed).retained == 0 &&
			SplitPendant(.003f, .2f, nub, seed).retained == 0, "small or compact pendant split");
		const auto partial = SplitPendant(.003f, fullSpan, nub, seed);
		const float remnant = BodyFluidsJet::PendantLength(1, std::sqrt(partial.retained));
		Require(partial.fraction > .1f && partial.fraction < .5f && partial.retained > .0015f && .003f - partial.retained > seed &&
			partial.draw > 0 && partial.draw < 1 &&
			std::abs(nub + BodyFluidsJet::PendantLength(partial.draw, std::sqrt(partial.retained)) - fullSpan * partial.fraction) < 1e-5f &&
			SplitPendant(partial.retained, nub + remnant, nub, seed).retained == 0, "partial release or continued draw of the attached stem");
		Require(extended > 4 && extended < 5 && extended > BodyFluidsJet::PendantLength(.9f, .044f) &&
			BodyFluidsJet::PendantLength(1, .03f) < 1.5f &&
			BodyFluidsJet::PendantLength(1, .16f) == BodyFluidsJet::PendantLimit, "wet stem extension or length limit");
		for (const float tipMass : { .0009f, .001375f, .002f }) {
			const float supply = BodyFluidsJet::PendantLoad(tipMass);
			float mean = 0;
			for (int i = 0; i < 512; ++i) {
				const auto section = BodyFluidsContact::PendantSection((i + .5f) / 512, supply, extended);
				Require(section.area > 0 && (tipMass != .0009f || section.slope > 0), "invalid pendant section or depleted taper");
				mean += section.area / 512;
			}
			Require(std::abs(mean - .80f) < 2e-5f, "pendant taper changed shaft volume");
			auto profile = [&](float t) { return BodyFluidsContact::PendantSection(t, supply, extended); };
			for (float t : { .32f, .57f, .75f }) {
				const float slope = (profile(t + .0005f).area - profile(t - .0005f).area) / .001f;
				Require(std::abs(slope - profile(t).slope) < .003f, "pendant normal disagrees with profile");
			}
			if (tipMass == .002f) {
				const float swell = profile(.71f).area;
				Require(profile(.40f).area > .33f && swell > 2 * profile(.40f).area && swell > profile(1).area && swell < profile(0).area,
					"extended strand lost its waist, swell or thick root");
			}
		}
		const float impact = BodyFluidsJet::ImpactRadius(.12f, .02f, 100, 1);
		const float wet = BodyFluidsJet::WetRadius(.12f, 100, 1);
		Require(wet > .12f && wet < .21f && wet == BodyFluidsJet::WetRadius(.12f, 600, 1) &&
			wet > BodyFluidsJet::WetRadius(.12f, 100, 4), "skin impact escaped the bore limit");
		const float bead = BodyFluidsJet::ContactRadius(.04f, 1.5f, 0);
		const auto jetBead = BodyFluidsJet::SkinBead(.09f * .09f, BodyFluidsJet::SkinSpread);
		const auto residue = BodyFluidsJet::SkinBead(.04f * .04f, BodyFluidsJet::SkinSpread);
		const float intact = BodyFluidsJet::SkinReach(.0081f, .0064f);
		Require(BodyFluidsJet::InteriorShare(.45f, .08f, 0) == 1.0f &&
			BodyFluidsJet::InteriorShare(.45f, .08f, .5f) == .5f &&
			BodyFluidsJet::InteriorShare(.45f, .08f, 1) == 0.0f &&
			BodyFluidsJet::InteriorShare(.02f, .08f, 0) == 0.0f, "skin link width through pinch-off");
		{
			const float3 u(100, 0, 0), v(25, 50, 0);
			float2 axis{};
			for (int i = 0; i < 120; ++i)
				axis = RunAxis(axis, TextureVelocity({ 0, 1, 0 }, u, v), u, v, 1, step);
			auto path = [&](float2 direction) { return u * direction.x + v * direction.y; };
			Require((path(axis) - float3(0, 1, 0)).Length() < .001f && RunAxis(axis, {}, u, v, 0, step) == axis,
				"skewed chart changed run length or lost orientation at rest");
			const auto bend = path(RunAxis(axis, TextureVelocity({ 1, 0, 0 }, u, v), u, v, 1, step));
			Require(bend.x > 0 && bend.y > .8f && bend.Length() <= 1, "sliding footprint snapped at a bend");
		}
		Require(intact > 2.0f * jetBead.halfWidth && intact <= 1.65f &&
			BodyFluidsJet::SkinReach(.0081f, .0016f) < intact &&
			BodyFluidsJet::SkinReach(0, .0081f) == 0, "surface strand thinning");
		auto drawLink = [](float draw, float alignment, float viscosity = 1.0f) {
			return BodyFluidsJet::DrawSkinLink(draw, .985f, .08f, alignment, viscosity, 1.0f, step);
		};
		const float impulse = drawLink(drawLink(0, .655f), .540f);
		Require(impulse > 0 && impulse < .05f && drawLink(impulse, 1) < impulse &&
			drawLink(0, .54f, 4) < drawLink(0, .54f), "skin bend snapped or failed to recover");
		Require(BodyFluidsJet::DrawSkinLink(0, .15f, .08f, .4f, 1, 1, step) == 0 &&
			BodyFluidsJet::DrawSkinLink(0, 1.6f, .08f, 1, 1, 1, step) > 0, "skin link aspect or tension");
		float draw = 0;
		int transfers = 0;
		for (int i = 0; i < 150; ++i) {
			const float prior = draw;
			draw = drawLink(draw, draw < BodyFluidsJet::FilmTransfer ? .54f : 1.0f);
			transfers += prior < BodyFluidsJet::FilmTransfer && draw >= BodyFluidsJet::FilmTransfer;
			Require(draw >= prior && draw - prior < .02f, "discontinuous wet neck");
		}
		Require(draw == 1 && transfers == 1, "skin pinch-off did not finish once");
		const float3 slope(0.8660254f, 0, 0.5f);
		const auto slide = SurfaceVelocity({}, slope, gravity, jetBead.depth, { 1.4f * BodyFluidsJet::SkinDrag, 1.3f, .08f, 2.5f }, 1, step);
		Require(slide.z < -.055f && slide.z > -.08f && std::abs(slide.Dot(slope)) < 1e-5f, "jet bead runoff on a 60 degree slope");
		using BodyFluidsJet::SlidingRadius;
		const float slow = SlidingRadius(.09f, .1f, 2);
		const float fast = SlidingRadius(.09f, .2f, 1);
		Require(slow > fast && slow < .09f && fast > .089f && SlidingRadius(.09f, 0, 1) == .09f &&
			SlidingRadius(.001f, 1, 1) == 0 && std::abs(SlidingRadius(SlidingRadius(.09f, .1f, 1), .1f, 1) - slow) < 1e-7f,
			"sliding film loss must depend on speed at equal distance and stay within the bead budget");
		using BodyFluidsJet::SupportedLoad;
		Require(SupportedLoad(-.75f, Gravity) > 0 && SupportedLoad(-1, Gravity) == 0 && SupportedLoad(.5f, Gravity) == 0,
			"partial support should delay peeling only on inclined undersides");
		Require(PeelDose(0, Gravity, jetBead.load, BodyFluidsJet::SkinSpread, 1.3f, 1, 1) == ReleaseDose &&
			PeelDose(0, Gravity, residue.load, BodyFluidsJet::SkinSpread, 1.3f, 1, 1) == 0 &&
			PeelDose(0, Gravity, jetBead.load, BodyFluidsJet::SkinSpread, 2.6f, 1, 1) == 0, "jet peel threshold");
		for (bool hanging : { false, true }) {
			const float r = BodyFluidsJet::DropRadius(.0081f, hanging);
			const float cap = (hanging ? 1.9f : 1.25f) / .75f;
			Require(std::abs(r * r * r * cap - .0081f) < 1e-6f, "released drop volume");
			float previous = r;
			for (float length : { .05f, .6f, 1.5f, 2.5f, BodyFluidsJet::DrawLimit }) {
				const float tip = BodyFluidsJet::DropRadius(.0081f, hanging, length);
				Require(tip < previous && std::abs(tip * tip * (cap * tip + .80f * length) - .0081f) < 1e-6f, "drawn filament volume");
				previous = tip;
			}
		}
		const float run = BodyFluidsJet::ContactRadius(.04f, 1.5f, .8f);
		Require(run < bead && std::abs(bead * bead * bead * 1.08f - .04f) < 1e-5f &&
			std::abs(run * run * (.36f + 1.08f * run) - .04f) < .001f, "skin lens volume");
		Require(impact > BodyFluidsJet::ImpactRadius(.12f, .02f, 20, 1) &&
			impact > BodyFluidsJet::ImpactRadius(.12f, .02f, 100, 4) &&
			impact < BodyFluidsJet::ImpactRadius(.12f, .12f, 100, 1), "jet spread response");
		const float tear = BodyFluidsJet::BreakStretch(.12f, 1);
		Require(tear > 1 && tear < 2.2f && tear < BodyFluidsJet::BreakStretch(.12f, 2) &&
			tear < BodyFluidsJet::BreakStretch(.18f, 1), "jet rupture response");
		Require(SegmentNear({}, { 3, 0, 0 }, { 1.5f, 0.2f, 0 }, .5f) &&
			!SegmentNear({}, { 0, 3, 0 }, { 1.5f, 0.2f, 0 }, .5f), "flight correction kept an invalid predicted landing");
		const auto catches = [](float x, float z, float facing) {
			return TouchesBelow({}, { 0, 0, -.20f }, { 0, 0, -.24f }, { x, 0, z }, { 0, 0, facing }, .06f);
		};
		Require(catches(.04f, -.27f, 1) && !catches(.08f, -.27f, 1) && !catches(0, -.27f, -1) &&
			!TouchesBelow({}, {}, { 0, 0, -.05f }, { 0, 0, -.02f }, { 0, 0, 1 }, .06f),
			"hanging tip missed a lower surface or caught its own support");
		const float3 wall{ 1, 0, 0 }, contact{ 0, 0, -1 }, outside{ .1f, 0, -1 };
		Require(TouchesBelow({}, outside, contact, contact, wall, .03f) &&
			!TouchesBelow({}, contact, outside, contact, wall, .03f) &&
			TouchesBelow({}, contact, outside, contact, wall, .03f, true), "side contact or swept contact");
		const float3 bent = PendantBend(contact, { .2f, 0, .5f });
		Require(std::abs(bent.x - .2f) < 1e-6f && bent.z == 0 && PendantBend({}, wall).LengthSquared() == 0 &&
			PendantBend(contact, wall).Length() <= .301f, "pendant bend is unbounded or lost");
		using BodyFluidsJet::ContactTransfer;
		Require(ContactTransfer(.4f, .3f, .01f, .02f, 1) == 0 && ContactTransfer(.1f, .3f, 0, .02f, 1) == 0 &&
			ContactTransfer(.1f, .3f, .01f, .001f, 1) == .001f && ContactTransfer(.1f, .3f, .01f, .02f, 1) < .01f,
			"contact transfer crossed a gap or exceeded its budget");

		const float3 upper(0, -0.84f, 1.27f);
		const auto rim = upper + RimOffset(upper, {}, { -0.65f, -0.61f, 0.45f }, .047f);
		Require(rim.x == 0 && rim.y < upper.y && rim.z < upper.z &&
			RimOffset(upper, { 0, upper.y, 0 }, { 0, -1, 0 }, .047f) == float3{}, "rim contact direction");
		float3 bend = rim * .5f, speed{};
		float freeLength = rim.Length();
		for (int tick = 0; tick < 84; ++tick) {
			freeLength += .005f;
			speed *= std::exp(-32.0f * step);
			TautenBridge(bend, speed, rim, {}, freeLength, step);
			Require(bend.x == 0 && float3::Distance(rim, bend) + bend.Length() <= freeLength + .001f, "bridge length or sideways drift");
		}
		Require(bend.z < -.1f && bend.y > upper.y && bend.y < -.15f, "slack did not sag below the lower contact");
		float3 level{}, still{};
		TautenBridge(level, still, { -1, 0, 0 }, { 1, 0, 0 }, 2.5f, step);
		Require(std::abs(level.z + Gravity * step * step) < 1e-6f, "slack span should fall under gravity");

		RecordPulses(trace);
		std::ofstream csv(argv[1]);
		Require(static_cast<bool>(csv), "cannot write trace");
		csv << "scene,tick,id,x,y,z,mass,speed,connected\n" << std::setprecision(9);
		for (const auto& row : trace)
			csv << row.scene << ',' << row.tick << ',' << row.id << ',' << row.place.x << ',' << row.place.y << ',' << row.place.z
				<< ',' << row.mass << ',' << row.speed << ',' << row.connected << '\n';
		Require(static_cast<bool>(csv), "cannot finish writing trace");
		std::cout << "Identical fixed-step states at 30, 60, 144 and 240 FPS (" << ticks << " ticks per run).\n"
			<< "Plate travel normal / viscous / adhesive: " << baseline.plate[0].Length() << " / " << baseline.plate[1].Length()
			<< " / " << baseline.plate[2].Length() << " units. Max curve tangent error: " << baseline.maxNormalError << ".\n"
			<< "Moving release / rope separation / merge: " << baseline.detached << " / " << baseline.torn << " / " << baseline.merged
			<< " ticks. Peak correction: " << baseline.peakCorrection << " units/s. Substeps: " << baseline.maxSubsteps
			<< ". Mass error: " << baseline.maxMassError << ".\n";
		const auto begin = std::chrono::steady_clock::now();
		int accumulated = 0;
		for (int i = 0; i < 200; ++i)
			accumulated += Run(60, i % 2 ? .25f : 4.0f, nullptr).tick;
		const auto elapsed = std::chrono::steady_clock::now() - begin;
		std::cout << "Fixture CPU solve mean: " << std::chrono::duration<double, std::micro>(elapsed).count() / accumulated
			<< " us/tick (" << accumulated << " ticks, without capture).\n";
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
