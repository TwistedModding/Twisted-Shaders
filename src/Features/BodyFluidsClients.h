#pragma once

#include <variant>

#include "CSBodyFluidsAPI.h"

/**
 * @brief What other mods ask of Body Fluids through CSBodyFluidsAPI.h. They ask from any thread; the render
 * thread takes it up once a frame and reports back.
 */
namespace BodyFluidsClients
{
	struct Place
	{
		RE::FormID actor = 0;
		float offset = 0;
		std::string node;
		std::string aimFrom;
		float3 position;
		float3 direction;
	};

	struct Start
	{
		CSBodyFluidsEmitter emitter = 0;
		uint32_t kind = CS_BODY_FLUIDS_JET;
		uint32_t fluid = CS_BODY_FLUIDS_DEFAULT_FLUID;
		Place place;
		std::vector<CSBodyFluidsPulse> pulses;
		CSBodyFluidsPool pool{};
		CSBodyFluidsBurst burst{};
	};

	struct Move
	{
		CSBodyFluidsEmitter emitter;
		Place place;
	};

	struct Stop
	{
		CSBodyFluidsEmitter emitter;
	};

	struct Clear
	{
		RE::FormID actor;  // 0 for everything
	};

	using Request = std::variant<Start, Move, Stop, Clear>;
	using Fluids = std::vector<CSBodyFluidsFluid>;  // by id; the names are not kept here

	/** @brief Whether anyone has resolved the API. */
	bool Present();
	/** @brief Sets what clients are told of the feature, and takes what they asked for since the last call. */
	std::vector<Request> Take(bool a_ready, bool a_enabled, float a_amount);
	/** @brief Copies the fluids as they are now defined. False where they have not changed since a_revision. */
	bool TakeFluids(uint32_t& a_revision, Fluids& a_fluids);
	/** @brief Tells clients how an emitter stands. */
	void Report(CSBodyFluidsEmitter a_emitter, uint32_t a_state, float a_emitted, float a_gathered);
	/** @brief Tells clients that a character took in some of what an emitter let out. */
	void ReportAbsorbed(CSBodyFluidsEmitter a_emitter, float a_volume, RE::FormID a_actor);
	/** @brief Tells clients that a game is being loaded, and asks for everything to be removed. */
	void NewSession();
}
