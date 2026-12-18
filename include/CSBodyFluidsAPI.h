/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 TwistedModding
 *
 * In-process Skyrim SE/AE body fluids API: fluids of any colour and thickness that fly, land on
 * characters and the world, run, drip and pool. Resolve CS_GetBodyFluidsAPI from the loaded renderer
 * DLL with GetProcAddress. */
#ifndef CS_BODY_FLUIDS_API_H
#define CS_BODY_FLUIDS_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef _MSC_VER
#define CS_BODY_FLUIDS_CALL __cdecl
#else
#define CS_BODY_FLUIDS_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define CS_BODY_FLUIDS_VERSION 1u
/* The fluid the player's own settings describe. It always exists. */
#define CS_BODY_FLUIDS_DEFAULT_FLUID 0u
#define CS_BODY_FLUIDS_MAX_FLUIDS 16u
#define CS_BODY_FLUIDS_MAX_EMITTERS 64u
#define CS_BODY_FLUIDS_MAX_PULSES 64u
#define CS_BODY_FLUIDS_MAX_DROPS 128u
/* A flag of CSBodyFluidsFluid: it only lightens the skin it lies on, as a pale fluid does. Without it,
 * it covers the skin with its own colour. */
#define CS_BODY_FLUIDS_FLUID_LIGHTENS 0x1u

typedef uint64_t CSBodyFluidsEmitter;
typedef uint32_t CSBodyFluidsResult;
enum {
	CS_BODY_FLUIDS_OK = 0,
	CS_BODY_FLUIDS_INVALID_ARGUMENT = 1,
	/* No such emitter, or one that ended long ago. */
	CS_BODY_FLUIDS_UNKNOWN_EMITTER = 2,
	/* The feature is not running: not installed, off at boot, stopped by a device error, or no frame of a
	 * game has been drawn yet. Fluids can be defined all the same. */
	CS_BODY_FLUIDS_NOT_READY = 3,
	/* The player does not let other mods emit fluid. */
	CS_BODY_FLUIDS_DISABLED = 4,
	/* All fluids or emitters are in use, or too much was asked for since the last frame. */
	CS_BODY_FLUIDS_LIMIT = 5,
	CS_BODY_FLUIDS_ERROR = 6
};

enum {
	CS_BODY_FLUIDS_JET = 0,
	CS_BODY_FLUIDS_POOL = 1,
	CS_BODY_FLUIDS_BURST = 2
};

enum {
	/* Accepted, and not begun yet. */
	CS_BODY_FLUIDS_WAITING = 0,
	CS_BODY_FLUIDS_RUNNING = 1,
	/* It let out all it had, or was stopped. */
	CS_BODY_FLUIDS_DONE = 2,
	/* Its character or node is not there, the player left the cell or worldspace its place in the world is in,
	 * its fluid was cleared, or the player turned emission off. */
	CS_BODY_FLUIDS_FAILED = 3
};

#pragma pack(push, 8)

/* Lengths are in game units and times in seconds. A value outside the range given for it is refused.
 * The last four are multiples of the default fluid's, 0.05 to 8, which the player's own sliders scale. */
typedef struct CSBodyFluidsFluid {
	uint32_t struct_size;
	uint32_t flags;
	/* Identifies the fluid to every mod: defining a name again changes that fluid. 1 to 63 bytes. */
	const char* name;
	/* Of the light it scatters back, linear sRGB, 0 to 1. */
	float color[3];
	/* How fast it clouds with depth, per game unit, 0 to 200. The default fluid's is 1 to 8. */
	float density;
	/* 0 for a gel that always lets some of the skin through, 1 to hide it wholly where it is deep. */
	float opacity;
	/* 0 for a dull surface, 1 for the sharpest highlight. */
	float gloss;
	float viscosity;
	float cohesion;
	float skin_adhesion;
	float surface_adhesion;
} CSBodyFluidsFluid;

/* Where fluid leaves from and which way. It is looked up every frame, so it moves with the node. It must lie clear
 * of the character's own skin: what starts under skin counts as absorbed. */
typedef struct CSBodyFluidsPlace {
	/* Form ID of a loaded character, or 0 for a place in the world. */
	uint32_t actor;
	/* Moves the place this far along its direction. */
	float offset;
	/* A node of the character's third-person 3D; null for its root. Not read for a place in the world. */
	const char* node;
	/* Optional second node: the direction is from it to the first, and the one below is not read. */
	const char* aim_from;
	/* In the node's space, or the world's. The direction need not be normalized. */
	float position[3];
	float direction[3];
} CSBodyFluidsPlace;

typedef struct CSBodyFluidsPulse {
	float start;    /* since the emitter began, up to 3600, and no sooner than the pulse before it ends */
	float duration; /* 0.02 to 3600 */
	float speed;    /* at its peak, up to 1000 per second; it builds up at the start and fades at the end */
	float radius;   /* of the strand, 0.03 to 0.5 */
	/* Leans off the place's direction by deflection, the tangent of the angle, 0 to 1, on the side that azimuth
	 * gives, radians. */
	float azimuth;
	float deflection;
} CSBodyFluidsPulse;

/* Lets fluid out as a strand for each of up to CS_BODY_FLUIDS_MAX_PULSES pulses. */
typedef struct CSBodyFluidsJet {
	const CSBodyFluidsPulse* pulses;
	uint32_t pulse_count;
	uint32_t reserved;
} CSBodyFluidsJet;

/* Fluid that gathers as a bead and pours from it, a little at a time, as a thread that hangs and lets go.
 * Volumes are radius squared times length, in game units: the volume of a round strand over pi. */
typedef struct CSBodyFluidsPool {
	float volume; /* all it has to give, 0.001 to 100 */
	float rate;   /* share of what is left that gathers each second, 0.001 to 100 */
	/* It pours each time an amount between these two has gathered, 0.01 to 2. */
	float pour_min;
	float pour_max;
	float speed; /* of what pours, 0.1 to 10 per second */
	uint32_t reserved;
} CSBodyFluidsPool;

/* Loose drops thrown within a cone, at once or over a time. */
typedef struct CSBodyFluidsBurst {
	uint32_t count; /* up to CS_BODY_FLUIDS_MAX_DROPS */
	float duration; /* up to 3600; 0 for all at once */
	float spread;   /* half the cone's angle, radians, 0 to 1.5 */
	float speed_min; /* as a pulse's */
	float speed_max;
	float radius_min; /* as a pulse's */
	float radius_max;
	uint32_t reserved;
} CSBodyFluidsBurst;

/* Only the part that kind names is read. */
typedef struct CSBodyFluidsEmitterDesc {
	uint32_t struct_size;
	uint32_t kind;
	uint32_t fluid;
	uint32_t reserved;
	CSBodyFluidsPlace place;
	CSBodyFluidsJet jet;
	CSBodyFluidsPool pool;
	CSBodyFluidsBurst burst;
} CSBodyFluidsEmitterDesc;

typedef struct CSBodyFluidsEmitterStatus {
	uint32_t struct_size;
	uint32_t state;
	/* Volumes, as a pool's. */
	float emitted;
	float gathered; /* of a pool: in the bead now */
	/* What left from inside a character and met its skin only from within. It is not drawn any further. This can
	 * still rise for a moment after the emitter is done. */
	float absorbed;
	uint32_t absorbed_by; /* form ID of the last such character; 0 for none */
} CSBodyFluidsEmitterStatus;

typedef struct CSBodyFluidsStatus {
	uint32_t struct_size;
	uint32_t ready;
	uint32_t enabled; /* the player lets other mods emit fluid */
	/* Rises each time a game is loaded, which removes all fluid and ends every emitter. Fluids stay defined. */
	uint32_t session;
	uint32_t emitters; /* waiting or running */
	float amount;      /* the player's scale on everything emitted; 0 for none */
} CSBodyFluidsStatus;

/* Resolve the table after the game has loaded its plugins, and only to use it: the renderer readies the shaders
 * fluid needs once someone has.
 * Set struct_size to the size of the type on every input and on every status, and reserved fields to zero.
 * Any thread can call any function, at any time, and none waits for a frame: what was asked takes effect at
 * the next one, in the order it was asked. Everything pointed to is copied before the call returns.
 * Emitters run on game time, and stand still while the game is paused. */
typedef struct CSBodyFluidsAPI {
	uint32_t struct_size;
	uint32_t version;
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* define_fluid)(const CSBodyFluidsFluid* fluid, uint32_t* id);
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* start_emitter)(const CSBodyFluidsEmitterDesc* desc, CSBodyFluidsEmitter* emitter);
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* move_emitter)(CSBodyFluidsEmitter emitter, const CSBodyFluidsPlace* place);
	/* Lets no more out. A pool first pours what has gathered. Fluid already out stays. */
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* stop_emitter)(CSBodyFluidsEmitter emitter);
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* get_emitter)(CSBodyFluidsEmitter emitter, CSBodyFluidsEmitterStatus* status);
	/* Removes the fluid on a character and ends the emitters on it; 0 for all there is. */
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* clear)(uint32_t actor);
	CSBodyFluidsResult(CS_BODY_FLUIDS_CALL* get_status)(CSBodyFluidsStatus* status);
} CSBodyFluidsAPI;

#pragma pack(pop)

typedef const CSBodyFluidsAPI*(CS_BODY_FLUIDS_CALL* CSGetBodyFluidsAPI)(uint32_t requested_version);
#if defined(CS_BODY_FLUIDS_EXPORT) && defined(_WIN32)
__declspec(dllexport)
#endif
/* The table lives as long as the DLL. Null for a version it does not have. */
const CSBodyFluidsAPI* CS_BODY_FLUIDS_CALL CS_GetBodyFluidsAPI(uint32_t requested_version);

#ifdef __cplusplus
}
static_assert(sizeof(CSBodyFluidsFluid) == 56);
static_assert(sizeof(CSBodyFluidsPlace) == 48);
static_assert(sizeof(CSBodyFluidsPulse) == 24);
static_assert(sizeof(CSBodyFluidsJet) == 16);
static_assert(sizeof(CSBodyFluidsPool) == 24);
static_assert(sizeof(CSBodyFluidsBurst) == 32);
static_assert(sizeof(CSBodyFluidsEmitterDesc) == 136);
static_assert(sizeof(CSBodyFluidsEmitterStatus) == 24);
static_assert(sizeof(CSBodyFluidsStatus) == 24);
static_assert(sizeof(CSBodyFluidsAPI) == 64);
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(CSBodyFluidsEmitterDesc) == 136, "CSBodyFluidsEmitterDesc");
_Static_assert(sizeof(CSBodyFluidsAPI) == 64, "CSBodyFluidsAPI");
#endif

#endif
