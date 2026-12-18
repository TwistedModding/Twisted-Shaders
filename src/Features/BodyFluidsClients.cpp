#define CS_BODY_FLUIDS_EXPORT
#include "BodyFluidsClients.h"
#undef CS_BODY_FLUIDS_EXPORT

#include <map>
#include <mutex>

namespace
{
	using namespace BodyFluidsClients;

	constexpr size_t kMaxRequests = 1024;
	// Emitters still told of once they are done
	constexpr size_t kMaxDone = 256;
	constexpr size_t kMaxName = 63;
	constexpr size_t kMaxNode = 255;
	constexpr float kMaxSeconds = 3600.0f;
	// Shorter, and a pulse could fall between two points of the strand it lets out
	constexpr float kMinPulse = 0.02f;
	constexpr float kMaxSpeed = 1000.0f;
	constexpr float kMinRadius = 0.03f;
	constexpr float kMaxRadius = 0.5f;

	struct
	{
		std::mutex mutex;
		std::vector<std::string> names{ "" };
		Fluids fluids{ { .viscosity = 1.0f, .cohesion = 1.0f, .skin_adhesion = 1.0f, .surface_adhesion = 1.0f } };
		uint32_t revision = 1;  // of the fluids
		std::vector<Request> requests;
		std::map<CSBodyFluidsEmitter, CSBodyFluidsEmitterStatus> emitters;
		CSBodyFluidsEmitter lastEmitter = 0;
		CSBodyFluidsStatus status{ .struct_size = sizeof(CSBodyFluidsStatus) };
	} shared;
	std::atomic_bool present = false;

	bool Live(const CSBodyFluidsEmitterStatus& a_status)
	{
		return a_status.state == CS_BODY_FLUIDS_WAITING || a_status.state == CS_BODY_FLUIDS_RUNNING;
	}

	// False for a value that is not a number
	bool Within(float a_value, float a_min, float a_max)
	{
		return a_value >= a_min && a_value <= a_max;
	}

	bool Within(float a_low, float a_high, float a_min, float a_max)
	{
		return Within(a_low, a_min, a_high) && Within(a_high, a_low, a_max);
	}

	bool Finite(const float (&a_vector)[3])
	{
		return std::ranges::all_of(a_vector, [](float a_value) { return std::isfinite(a_value); });
	}

	template <class T>
	bool Sized(const T* a_struct)
	{
		return a_struct && a_struct->struct_size == sizeof(T);
	}

	// False where the text is longer than allowed
	bool Copy(const char* a_text, size_t a_longest, std::string& o_text)
	{
		if (!a_text)
			return true;
		const auto length = strnlen(a_text, a_longest + 1);
		o_text.assign(a_text, length);
		return length <= a_longest;
	}

	std::optional<Place> CopyPlace(const CSBodyFluidsPlace& a_place)
	{
		Place place{ .actor = a_place.actor, .offset = a_place.offset, .position = float3(a_place.position), .direction = float3(a_place.direction) };
		const bool aimed = a_place.actor && a_place.aim_from && *a_place.aim_from;
		if (!std::isfinite(a_place.offset) || !Finite(a_place.position) || (!aimed && (!Finite(a_place.direction) || place.direction.LengthSquared() < 1e-6f)) ||
			(a_place.actor && (!Copy(a_place.node, kMaxNode, place.node) || !Copy(a_place.aim_from, kMaxNode, place.aimFrom))))
			return std::nullopt;
		return place;
	}

	std::vector<CSBodyFluidsPulse> CopyPulses(const CSBodyFluidsJet& a_jet)
	{
		if (!a_jet.pulses || a_jet.pulse_count > CS_BODY_FLUIDS_MAX_PULSES)
			return {};
		std::vector pulses(a_jet.pulses, a_jet.pulses + a_jet.pulse_count);
		float end = 0.0f;
		for (const auto& pulse : pulses) {
			if (!Within(pulse.start, end, kMaxSeconds) || !Within(pulse.duration, kMinPulse, kMaxSeconds) || !Within(pulse.speed, 0.0f, kMaxSpeed) ||
				!Within(pulse.radius, kMinRadius, kMaxRadius) || !std::isfinite(pulse.azimuth) || !Within(pulse.deflection, 0.0f, 1.0f))
				return {};
			end = pulse.start + pulse.duration;
		}
		return pulses;
	}

	bool IsValid(const CSBodyFluidsPool& a_pool)
	{
		return Within(a_pool.volume, 1e-3f, 100.0f) && Within(a_pool.rate, 1e-3f, 100.0f) &&
		       Within(a_pool.pour_min, a_pool.pour_max, 0.01f, 2.0f) && Within(a_pool.speed, 0.1f, 10.0f);
	}

	bool IsValid(const CSBodyFluidsBurst& a_burst)
	{
		return a_burst.count > 0 && a_burst.count <= CS_BODY_FLUIDS_MAX_DROPS && Within(a_burst.duration, 0.0f, kMaxSeconds) && Within(a_burst.spread, 0.0f, 1.5f) &&
		       Within(a_burst.speed_min, a_burst.speed_max, 0.0f, kMaxSpeed) && Within(a_burst.radius_min, a_burst.radius_max, kMinRadius, kMaxRadius);
	}

	// Runs a call under the lock. Nothing may be thrown across the API.
	template <class F>
	CSBodyFluidsResult Locked(F&& a_call) noexcept
	{
		try {
			std::scoped_lock lock(shared.mutex);
			return a_call();
		} catch (...) {
			return CS_BODY_FLUIDS_ERROR;
		}
	}

	CSBodyFluidsResult Ask(Request a_request)
	{
		if (shared.requests.size() >= kMaxRequests)
			return CS_BODY_FLUIDS_LIMIT;
		shared.requests.push_back(std::move(a_request));
		return CS_BODY_FLUIDS_OK;
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL DefineFluid(const CSBodyFluidsFluid* a_fluid, uint32_t* a_id) noexcept
	{
		return Locked([&]() -> CSBodyFluidsResult {
			std::string name;
			if (!Sized(a_fluid) || !a_id || !Copy(a_fluid->name, kMaxName, name) || name.empty() ||
				!std::ranges::all_of(a_fluid->color, [](float a_value) { return Within(a_value, 0.0f, 1.0f); }) ||
				!Within(a_fluid->density, 0.0f, 200.0f) || !Within(a_fluid->opacity, 0.0f, 1.0f) || !Within(a_fluid->gloss, 0.0f, 1.0f) ||
				!std::ranges::all_of(std::array{ a_fluid->viscosity, a_fluid->cohesion, a_fluid->skin_adhesion, a_fluid->surface_adhesion },
					[](float a_value) { return Within(a_value, 0.05f, 8.0f); }))
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			const auto id = static_cast<size_t>(std::ranges::find(shared.names, name) - shared.names.begin());
			if (id == CS_BODY_FLUIDS_MAX_FLUIDS)
				return CS_BODY_FLUIDS_LIMIT;
			if (id == shared.names.size()) {
				shared.fluids.emplace_back();
				shared.names.push_back(name);
				logger::info("[Body Fluids] Fluid {} is \"{}\"", id, name);
			}
			shared.fluids[id] = *a_fluid;
			shared.fluids[id].name = nullptr;
			++shared.revision;
			*a_id = static_cast<uint32_t>(id);
			return CS_BODY_FLUIDS_OK;
		});
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL StartEmitter(const CSBodyFluidsEmitterDesc* a_desc, CSBodyFluidsEmitter* a_emitter) noexcept
	{
		return Locked([&]() -> CSBodyFluidsResult {
			if (!Sized(a_desc) || !a_emitter || a_desc->fluid >= shared.fluids.size())
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			const auto place = CopyPlace(a_desc->place);
			if (!place)
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			Start start{ .kind = a_desc->kind, .fluid = a_desc->fluid, .place = *place };
			switch (a_desc->kind) {
			case CS_BODY_FLUIDS_JET:
				start.pulses = CopyPulses(a_desc->jet);
				if (start.pulses.empty())
					return CS_BODY_FLUIDS_INVALID_ARGUMENT;
				break;
			case CS_BODY_FLUIDS_POOL:
				if (!IsValid(a_desc->pool))
					return CS_BODY_FLUIDS_INVALID_ARGUMENT;
				start.pool = a_desc->pool;
				break;
			case CS_BODY_FLUIDS_BURST:
				if (!IsValid(a_desc->burst))
					return CS_BODY_FLUIDS_INVALID_ARGUMENT;
				start.burst = a_desc->burst;
				break;
			default:
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			}
			if (!shared.status.ready)
				return CS_BODY_FLUIDS_NOT_READY;
			if (!shared.status.enabled)
				return CS_BODY_FLUIDS_DISABLED;

			auto& emitters = shared.emitters;
			const auto live = static_cast<size_t>(std::ranges::count_if(emitters, [](const auto& a_entry) { return Live(a_entry.second); }));
			if (live >= CS_BODY_FLUIDS_MAX_EMITTERS)
				return CS_BODY_FLUIDS_LIMIT;
			// The oldest of those done are forgotten first
			for (auto it = emitters.begin(); it != emitters.end() && emitters.size() - live > kMaxDone;)
				it = Live(it->second) ? std::next(it) : emitters.erase(it);

			const auto id = start.emitter = shared.lastEmitter + 1;
			if (const auto result = Ask(std::move(start)); result != CS_BODY_FLUIDS_OK)
				return result;
			emitters[id] = { .struct_size = sizeof(CSBodyFluidsEmitterStatus), .state = CS_BODY_FLUIDS_WAITING };
			*a_emitter = shared.lastEmitter = id;
			return CS_BODY_FLUIDS_OK;
		});
	}

	// Asks something of an emitter; one that is done needs nothing more
	CSBodyFluidsResult AskOf(CSBodyFluidsEmitter a_emitter, Request a_request)
	{
		const auto found = shared.emitters.find(a_emitter);
		if (found == shared.emitters.end())
			return CS_BODY_FLUIDS_UNKNOWN_EMITTER;
		return Live(found->second) ? Ask(std::move(a_request)) : CS_BODY_FLUIDS_OK;
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL MoveEmitter(CSBodyFluidsEmitter a_emitter, const CSBodyFluidsPlace* a_place) noexcept
	{
		return Locked([&]() -> CSBodyFluidsResult {
			const auto place = a_place ? CopyPlace(*a_place) : std::nullopt;
			return place ? AskOf(a_emitter, Move{ a_emitter, *place }) : CS_BODY_FLUIDS_INVALID_ARGUMENT;
		});
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL StopEmitter(CSBodyFluidsEmitter a_emitter) noexcept
	{
		return Locked([&] { return AskOf(a_emitter, Stop{ a_emitter }); });
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL GetEmitter(CSBodyFluidsEmitter a_emitter, CSBodyFluidsEmitterStatus* a_status) noexcept
	{
		return Locked([&]() -> CSBodyFluidsResult {
			if (!Sized(a_status))
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			const auto found = shared.emitters.find(a_emitter);
			if (found == shared.emitters.end())
				return CS_BODY_FLUIDS_UNKNOWN_EMITTER;
			*a_status = found->second;
			return CS_BODY_FLUIDS_OK;
		});
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL ClearFluid(uint32_t a_actor) noexcept
	{
		return Locked([&] { return Ask(Clear{ a_actor }); });
	}

	CSBodyFluidsResult CS_BODY_FLUIDS_CALL GetStatus(CSBodyFluidsStatus* a_status) noexcept
	{
		return Locked([&]() -> CSBodyFluidsResult {
			if (!Sized(a_status))
				return CS_BODY_FLUIDS_INVALID_ARGUMENT;
			*a_status = shared.status;
			a_status->emitters = static_cast<uint32_t>(std::ranges::count_if(shared.emitters, [](const auto& a_entry) { return Live(a_entry.second); }));
			return CS_BODY_FLUIDS_OK;
		});
	}

	constexpr CSBodyFluidsAPI api{
		sizeof(CSBodyFluidsAPI), CS_BODY_FLUIDS_VERSION, DefineFluid, StartEmitter, MoveEmitter, StopEmitter, GetEmitter, ClearFluid, GetStatus
	};
}

extern "C" const CSBodyFluidsAPI* CS_BODY_FLUIDS_CALL CS_GetBodyFluidsAPI(uint32_t a_requestedVersion)
{
	if (a_requestedVersion != api.version)
		return nullptr;
	present = true;
	return &api;
}

bool BodyFluidsClients::Present()
{
	return present;
}

std::vector<BodyFluidsClients::Request> BodyFluidsClients::Take(bool a_ready, bool a_enabled, float a_amount)
{
	std::scoped_lock lock(shared.mutex);
	shared.status.ready = a_ready;
	shared.status.enabled = a_enabled;
	shared.status.amount = a_amount;
	return std::exchange(shared.requests, {});
}

bool BodyFluidsClients::TakeFluids(uint32_t& a_revision, Fluids& a_fluids)
{
	std::scoped_lock lock(shared.mutex);
	if (std::exchange(a_revision, shared.revision) == shared.revision)
		return false;
	a_fluids = shared.fluids;
	return true;
}

void BodyFluidsClients::Report(CSBodyFluidsEmitter a_emitter, uint32_t a_state, float a_emitted, float a_gathered)
{
	std::scoped_lock lock(shared.mutex);
	if (const auto found = shared.emitters.find(a_emitter); found != shared.emitters.end()) {
		auto& status = found->second;
		status.state = a_state;
		status.emitted = a_emitted;
		status.gathered = a_gathered;
	}
}

void BodyFluidsClients::ReportAbsorbed(CSBodyFluidsEmitter a_emitter, float a_volume, RE::FormID a_actor)
{
	std::scoped_lock lock(shared.mutex);
	if (const auto found = shared.emitters.find(a_emitter); found != shared.emitters.end()) {
		found->second.absorbed += a_volume;
		found->second.absorbed_by = a_actor;
	}
}

void BodyFluidsClients::NewSession()
{
	std::scoped_lock lock(shared.mutex);
	++shared.status.session;
	// Over the limit if need be: nothing asked for before the load may outlive it
	shared.requests.push_back(Clear{ 0 });
}
