#include "BodyFluids.h"
#include "BodyFluidsMotion.h"
#include "BodyFluids/Contact.hlsli"

#include <DDSTextureLoader.h>
#include <fstream>
#include <imgui.h>

#include "../I18n/I18n.h"
#include "Deferred.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "Skin/Runtime/Surfaces.h"
#include "Profiler.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.body_fluids."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	BodyFluids::Settings,
	Enabled,
	Emit,
	Amount,
	Milkiness,
	Gloss,
	Relief,
	HideOtherFluids,
	Outflow,
	LandAnywhere,
	Viscosity,
	Cohesion,
	SkinAdhesion,
	SurfaceAdhesion)

namespace
{
	// Mirrors BodyFluids::Height in BodyFluids.hlsli
	constexpr UINT kFilmSlot = 104;
	constexpr UINT kMaterialSlot = 108;
	// Texels along a side of a film: a body texture spans about a metre and a quarter, so one is under a millimetre
	constexpr uint32_t kFilmSize = 2048;
	// Texels along a side of an atlas: position changes smoothly over the skin, so it needs fewer than the film
	constexpr uint32_t kAtlasSize = 1024;
	// Strand.hlsli has an atlas slot for each, and Land.cs.hlsl four bits to number them with
	constexpr size_t kMaxFilms = 16;
	// The parts of a character that carry fluid: each has a texture of its own
	constexpr auto kBody = static_cast<uint32_t>(SkinSurfaces::Part::Body);
	constexpr auto kHands = static_cast<uint32_t>(SkinSurfaces::Part::Hands);
	constexpr uint32_t kParts[]{ kBody, static_cast<uint32_t>(SkinSurfaces::Part::Head), kHands };
	constexpr auto kFilmFlag = static_cast<uint32_t>(State::ExtraFeatureDescriptors::BFFilm);
	constexpr auto kTorsoFlag = static_cast<uint32_t>(State::ExtraFeatureDescriptors::BFTorso);

	// Optical density per game unit at the ends of the cloudiness slider
	constexpr float kClearDensity = 1.0f;
	constexpr float kCloudyDensity = 8.0f;
	// Roughness of the fluid's surface at no gloss and at full gloss
	constexpr float kDullRoughness = 0.35f;
	constexpr float kGlossyRoughness = 0.04f;
	constexpr float kMaxRelief = 2.0f;
	constexpr float kMaxAmount = 3.0f;
	// Game units across the body texture, roughly, where the atlas cannot say
	constexpr float kUnitsPerTexture = 85.0f;
	// A strand is laid as splats this far apart, as a share of their radius; overlapping, they add up to
	// about this many times one splat's height
	constexpr float kStrandSpacing = 0.5f;
	constexpr float kStrandOverlap = 3.0f;
	// The thin watery film a strand spreads round itself: how much wider than the strand, and how thick, game units
	constexpr float kHaloWidth = 2.5f;
	constexpr float kHaloHeight = 0.012f;
	// How many times its radius a splat can reach, with its skirt and where its outline bulges most; mirrors
	// Splat.cs.hlsl
	constexpr float kSplatReach = 1.62f;
	// The local shape noise of a smear can extend its skirt slightly further.
	constexpr float kSmearReach = 1.72f;

	// The last bone of the shaft, the one before it, and how far short of the opening the last one sits, game units
	constexpr const char* kTipBone = "NPC Genitals06 [Gen06]";
	constexpr const char* kShaftBone = "NPC Genitals05 [Gen05]";
	constexpr float kTipLength = 1.5f;
	// Bodies within this distance of an emitting character can be landed on, game units
	constexpr float kEmitterReach = 250.0f;
	// The fastest a tip is taken to move, game units per second: beyond it the character was moved, not animated
	constexpr float kMaxTipSpeed = 300.0f;
	// The fastest skin under fluid is taken to move, game units per second; faster, the body was put elsewhere
	constexpr float kMaxCarry = 150.0f;
	// A body whose pelvis moves faster than this, game units per second, and more than kSnapSlack in a frame,
	// was put somewhere, as at the end of a scene: what lies on it and hangs from it goes along, not flung off
	constexpr float kSnapSpeed = 250.0f;
	constexpr float kSnapSlack = 1.0f;
	constexpr const char* kPelvisBone = "NPC Pelvis [Pelv]";
	// The fastest a thread is pulled about, game units per second: it is a sticky gel, and does not whip
	constexpr float kMaxThreadSpeed = 120.0f;

	// Fluid let out inside a body comes back out where the shaft went in. That is the skin of the receiver's body
	// or head nearest the shaft's line, from this far behind its tip to the tip, no further from it than
	// kOpeningRadius, game units, that faces back along the shaft by at least kOpeningFacing: the rim round the
	// shaft, not the buttocks or thighs it passes first. After kOpeningSearches casts without, it is given up on.
	// The opening is kept in the space of whichever of kOpeningBones is nearest it.
	constexpr float kShaftReach = 24.0f;
	constexpr float kOpeningRadius = 3.0f;
	constexpr float kOpeningFacing = 0.4f;
	constexpr uint32_t kOpeningSearches = 60;
	constexpr const char* kOpeningBones[]{ kPelvisBone, "NPC Head [Head]" };
	// The shaft is in while its tip is past the opening, the way in, by no more than this, game units, and its
	// line passes no further than kRimReach from the opening's middle
	constexpr float kPlugReach = 30.0f;
	constexpr float kRimReach = 3.0f;
	// It all stays in while the shaft is. Once that is out, no more than kMaxOutflow of it (as a squared radius)
	// comes back out; the rest stays in. That seeps out from kOutflowWaitMin to kOutflowWaitMax seconds later, at
	// this share of what is left each second, and what is still in kOutflowTime after the shaft came out stays.
	constexpr float kMaxOutflow = 0.6f;
	constexpr float kOutflowWaitMin = 1.0f;
	constexpr float kOutflowWaitMax = 3.0f;
	constexpr float kOutflowRate = 0.1f;
	constexpr float kOutflowTime = 60.0f;
	// It pools in the middle of the opening, kPoolLift out of it, game units, drawn as a ball of what has pooled.
	// Once kPourMin to kPourMax of it has (as a squared radius) it oozes out, down to kPourLeft of it: a thread
	// kPourWidth as wide as the pool, out of the pool's edge at kPourSpeed, game units per second, a point every
	// kPourInterval, seconds, that hangs from the pool and sags as a thread does. Once out it lets go of the pool,
	// which fills again.
	constexpr float kPoolLift = 0.3f;
	constexpr float kPourMin = 0.1f;
	constexpr float kPourMax = 0.2f;
	constexpr float kPourLeft = 0.25f;
	constexpr float kPourWidth = 0.65f;
	constexpr float kPourSpeed = 0.85f;
	constexpr float kPourInterval = 0.1f;

	// Radius of a ball of what has pooled: a stretch of strand as long as it is wide
	float PoolRadius(float a_pool)
	{
		return std::cbrt(0.5f * a_pool);
	}

	// Orifices, in the space of the pelvis bone, which the skin round them is weighted to: the middle of the opening
	// and the way out along its canal. Measured on the 3BA body: the vagina's canal meets the vulva behind the
	// urethra and leans back on its way up to VaginaDeep1; the anus's runs straight up. With them, the OStim action
	// that has a shaft in each; and a skin a shaft went in by, no further than kOrificeReach from one, game units,
	// is taken to be it.
	struct Orifice
	{
		const char* name;
		const char* act;
		float3 at;
		float3 outward;
	};
	const Orifice kOrifices[]{
		{ "vagina", "vaginalsex", { 0.0f, -0.9f, -3.76f }, { 0.0f, 0.244f, -0.97f } },
		{ "anus", "analsex", { 0.0f, -4.9f, -1.61f }, { 0.0f, 0.0f, -1.0f } },
	};
	constexpr float kOrificeReach = 4.0f;

	// Strands move in steps of this length, seconds, and a spurt lets a point out this often
	constexpr float kStep = static_cast<float>(BodyFluidsMotion::FixedStep);
	constexpr float kEmitInterval = 1.0f / 100.0f;
	// 9.8 metres per second squared, in game units
	constexpr float kGravity = BodyFluidsMotion::Gravity;
	// Share of its speed fluid in flight loses to the air each second
	constexpr float kDrag = 0.4f;
	constexpr float kViscousRate = 26.0f;
	constexpr float kCohesiveRate = 42.0f;
	constexpr float kCapillaryLength = 0.93f;
	// A strand parts where it has drawn out to this many times its length: it is sticky, and strings out a
	// long way first
	constexpr float kTearStretch = 10.0f;
	constexpr float kThinTearStretch = 6.5f;
	// Drawn out, a strand is thinner, and bunched up thicker, within these shares of its radius
	constexpr float kThinnest = 0.25f;
	constexpr float kThickest = 1.2f;
	constexpr float kMinRest = 0.05f;
	// Fluid in flight this long, seconds, has missed every body
	constexpr float kFlightTime = 2.0f;
	// These are UINT so that StructuredBufferDesc gives a buffer the CPU can write: with a 64-bit count it gives one it cannot
	constexpr UINT kMaxPoints = 1536;
	// A strand still fed ends at its emitter's tip, one point more than it has
	constexpr UINT kMaxPointsDrawn = kMaxPoints + 64;

	// Flights cast against the atlases at once, how far ahead each is followed, seconds, and how near a point
	// of the skin its path must come to land there, game units
	constexpr UINT kMaxFlights = 256;
	constexpr float kLandHorizon = 0.2f;
	constexpr float kLandRadius = 0.5f;
	constexpr float kLandTimeSteps = 255.0f;
	constexpr uint32_t kNowhere = UINT32_MAX;
	// A point that runs off the edge of its skin waits there this long, seconds, for the skin beyond to be
	// found; with none, it falls. That skin is looked for kEdgeAhead on along the way the point ran, game
	// units, from kEdgeLift above the skin to kEdgeDepth under it, no further from that line than kEdgeRadius.
	// Skin of the film it left is not taken within kEdgeAvoid of where it left it.
	constexpr float kEdgeWait = 0.3f;
	constexpr float kEdgeAhead = 0.25f;
	constexpr float kEdgeLift = 0.5f;
	constexpr float kEdgeDepth = 0.7f;
	constexpr float kEdgeRadius = 0.2f;
	constexpr float kEdgeAvoid = 1.0f;
	// Fluid lying on skin is joined to its neighbour along the strand when no further from it than this, game
	// units; further, and a seam of the texture may lie between them. Over a seam, or from one part of a body
	// to another, two points hold together no further apart than this either.
	constexpr float kJoinDistance = 4.0f;
	// Shallow deposits flatten into the skin film once the impact settles.
	constexpr float kFilmSettleTime = 0.65f;

	// Fluid lying on skin spreads to this many times its width, most of the way in this long, seconds
	constexpr float kMaxSpread = 1.5f;
	constexpr float kSpreadTime = 25.0f;
	// What runs draws out behind it: a tail up the skin from its upper end, as long as it runs in this time,
	// seconds, no longer than kMaxTail, game units, and this share of its width at the end. The tail grows
	// and draws in again over about kTailLag, seconds, and one shorter than kMinTail is not drawn.
	constexpr float kTailTime = 5.0f;
	constexpr float kMaxTail = 3.0f;
	constexpr float kTailRadius = 0.3f;
	constexpr float kTailLag = 0.4f;
	constexpr float kMinTail = 0.05f;
	// A run leaves fluid behind: over this distance, game units, it is down to about a third of its width
	constexpr float kRunLength = 14.0f;
	// What it leaves is a trail of splats this wide, as a share of the strand's radius, and this high
	constexpr float kTrailWidth = 0.65f;
	// and drawn out this much along the way it ran, so that one runs into the next
	constexpr float kTrailStretch = 1.5f;
	// Lying on skin a strand parts sooner than in flight
	constexpr float kSkinTearStretch = 3.0f;

	// A stretch of strand in the air with skin at an end of it is a thread: a row of points about this far
	// apart, game units, and no more of them at first than kMaxThreadPoints, that hang from the skin. A stretch
	// shorter than kMinThread or longer than kMaxThread is not one, and only parts.
	constexpr float kThreadSpacing = 2.0f;
	constexpr int kMaxThreadPoints = 8;
	constexpr float kMinThread = 2.0f;
	constexpr float kMaxThread = 45.0f;
	// It is thinner than the strand it was drawn from, by this share of its radius
	constexpr float kThreadRadius = 0.6f;
	// Each pass of the solver takes up this share of what a thread is drawn out past its length by
	constexpr float kThreadStiff = 0.5f;
	constexpr int kThreadPasses = 2;
	// Share of its speed a thread loses each second: it does not swing for long
	constexpr float kThreadDrag = 2.2f;
	// Pulled out past this many times its length it gives, and is longer for good
	constexpr float kThreadYield = 1.25f;
	// It draws out under its own weight, by this share of its length each second: held at both ends, and
	// hanging from one
	constexpr float kBridgeCreep = 0.32f;
	constexpr float kDangleCreep = 0.48f;
	// Newly hung it counts as drawn out no more than this, so that it hangs a while before it parts
	constexpr float kHangStretch = 5.0f;
	// Where it parts, what is left springs back for this long, seconds, shorter by this share each second
	constexpr float kSnapTime = 0.12f;
	constexpr float kSnapRate = 5.0f;
	// A point of a thread lies down on skin it has come this near, game units, once it has hung this long,
	// seconds: until then it is still coming away from the skin it hangs from
	constexpr float kThreadLand = 0.5f;
	constexpr float kHangSettle = 0.75f;
	// What hangs would go down if it went anywhere: it is cast as going down this fast, game units per
	// second, so that the skin above it is not where it lands
	constexpr float kHangFall = 8.0f;
	// A drop lets go slowly. It starts this far under the skin, game units, on a stem this thick at its root,
	// and fills from the fluid it hangs under by this share of what that can spare each second.
	// As it fills it hangs kDripSag of its own radius down. The stem parts
	// once it has drawn out to kTearStretch times kDripStem.
	constexpr float kDripNub = 0.05f;
	constexpr float kStemRadius = 0.06f;
	constexpr float kDripFeed = 0.44f;
	constexpr float kMaxDripRadius = 0.16f;
	constexpr float kDripSag = 1.0f;
	constexpr float kDripStem = 0.6f;
	// Skin is taken to go on as it was moving for no longer than this, seconds, since it was last found
	constexpr float kCarryTime = 0.1f;
	// Along a strand lying on skin, fluid runs to wherever it has got lower: this share of what a point holds
	// each second, for each game unit its neighbour lies lower, up to one. So one run gathers what lay beside
	// it, and a line of fluid comes down in a few drops, not as a row of them.
	constexpr float kDrainRate = 0.8f;
	constexpr float kJetDrainRate = 0.23f;
	// A point drained to less than this radius is spent, and a drop gathers to no more than this
	constexpr float kSpentRadius = 0.03f;
	constexpr float kMaxRadius = 0.5f;
	// Points on skin asked about at once; the rest wait their turn
	constexpr UINT kMaxSurveys = 256;

	// Anything but skin is met in the frame's depth. A path that comes out further than this behind a surface in
	// one step, game units, went behind it, not into it.
	constexpr float kGroundThickness = 2.0f;
	// Skin met at about the time the frame's surface is, within the time it takes to go this far, game units, is
	// that surface: the skin is taken
	constexpr float kSameSurface = 1.5f;
	// Points lying on anything but skin are looked at, this many at once, straight in from kProbeLift above
	// where they lie to kProbeDepth under it, game units. Found further off than kProbeGone, what one lay on has
	// moved away from it, and it falls.
	constexpr UINT kMaxProbes = 32;
	constexpr float kProbeLift = 0.5f;
	constexpr float kProbeDepth = 1.0f;
	constexpr float kProbeGone = 0.35f;
	// Bits of Landing::ground; mirror Land.cs.hlsl
	constexpr uint32_t kGroundMet = 1;
	constexpr uint32_t kGroundClear = 2;

	// A body near an emitting character keeps its film and atlas this long, seconds, after they were last of
	// use: the next spurts are likely to need them again
	constexpr float kFilmLinger = 60.0f;
	// Shaders compiled at once: each keeps a processor busy, some for seconds
	constexpr int kMaxCompiles = 3;

	// Mirror Strand.hlsli
	constexpr UINT kStrandSlot = 94;
	constexpr UINT kStrandSlots = 2 + 2 * kMaxFilms;
	constexpr UINT kStrandBufferSlot = 3;
	constexpr UINT kStrandSides = 24;
	constexpr UINT kStrandStrips = 16;
	constexpr UINT kStrandIndices = kStrandSides * kStrandStrips * 6;
	constexpr uint32_t kPointOnSkin = 1;
	constexpr uint32_t kPointFirst = 2;
	constexpr uint32_t kPointLast = 4;
	constexpr uint32_t kPointTail = 8;
	constexpr uint32_t kPointOnSurface = 16;
	constexpr uint32_t kPointHanging = 32;
	constexpr uint32_t kPointOnTorso = 64;
	constexpr uint32_t kSegmentDrop = 0x80000000;

	// Lower-case fragments of the diffuse texture paths of OCum Ascended's overlays, decal and fluid meshes
	constexpr std::string_view kOtherFluids[] = { "cumoverlays", "decalcumsplash", "\\cum_a", "kziitd\\bai" };

	bool IsOtherFluid(const char* a_path)
	{
		const std::string_view path = a_path ? a_path : "";
		return std::ranges::any_of(kOtherFluids, [&](std::string_view a_fragment) {
			return !std::ranges::search(path, a_fragment, [](char a_char, char a_expected) {
				return (a_char == '/' ? '\\' : static_cast<char>(std::tolower(static_cast<unsigned char>(a_char)))) == a_expected;
			}).empty();
		});
	}

	float3 ToFloat3(const RE::NiPoint3& a_point)
	{
		return { a_point.x, a_point.y, a_point.z };
	}

	/** @brief Calls a function with the player and then each character near enough to be fully simulated. */
	template <typename F>
	void ForEachActor(F&& a_function)
	{
		if (auto* player = RE::PlayerCharacter::GetSingleton())
			a_function(player);
		if (auto* lists = RE::ProcessLists::GetSingleton())
			for (const auto& handle : lists->highActorHandles)
				if (const auto actor = handle.get())
					a_function(actor.get());
	}

	// The loaded character closest to the player
	RE::Actor* FindNearestActor()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player)
			return nullptr;
		RE::Actor* nearest = nullptr;
		float nearestDistance = FLT_MAX;
		ForEachActor([&](RE::Actor* a_actor) {
			if (a_actor == player || !a_actor->Get3D())
				return;
			if (const float distance = a_actor->GetPosition().GetSquaredDistance(player->GetPosition()); distance < nearestDistance) {
				nearestDistance = distance;
				nearest = a_actor;
			}
		});
		return nearest;
	}

	RE::NiAVObject* FindBone(RE::Actor* a_actor, const char* a_name)
	{
		auto* root = a_actor ? a_actor->Get3D(false) : nullptr;
		return root ? root->GetObjectByName(RE::BSFixedString(a_name)) : nullptr;
	}

	float SegmentDistance(const float3& a_point, const float3& a_start, const float3& a_end)
	{
		const float3 along = a_end - a_start;
		const float length = along.LengthSquared();
		const float share = length > 1e-6f ? std::clamp((a_point - a_start).Dot(along) / length, 0.0f, 1.0f) : 0.0f;
		return float3::Distance(a_point, a_start + along * share);
	}

	bool IsBone(RE::NiAVObject* a_object)
	{
		return a_object && a_object->AsNode() && std::string_view(a_object->name.c_str()).starts_with("NPC ");
	}

	// The bone of a character's skeleton that what lies at a place on it moves with: the one whose stretch to a
	// bone it holds passes nearest that place
	RE::NiAVObject* NearestBone(RE::Actor* a_actor, const float3& a_at)
	{
		RE::NiAVObject* nearest = nullptr;
		float best = FLT_MAX;
		auto visit = [&](auto& a_self, RE::NiAVObject* a_object) -> void {
			auto* node = a_object ? a_object->AsNode() : nullptr;
			if (!node)
				return;
			const bool bone = IsBone(node);
			const float3 from = ToFloat3(node->world.translate);
			auto consider = [&](float a_distance) {
				if (bone && a_distance < best) {
					best = a_distance;
					nearest = node;
				}
			};
			consider(float3::Distance(a_at, from));
			for (const auto& child : node->GetChildren()) {
				if (IsBone(child.get()))
					consider(SegmentDistance(a_at, from, ToFloat3(child->world.translate)));
				a_self(a_self, child.get());
			}
		};
		visit(visit, a_actor ? a_actor->Get3D(false) : nullptr);
		return nearest;
	}

	// The interior cell or the worldspace the player is in; 0 while that is not known
	uint32_t CurrentPlace()
	{
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (!player)
			return 0;
		if (auto* cell = player->GetParentCell(); cell && cell->IsInteriorCell())
			return cell->GetFormID();
		auto* world = player->GetWorldspace();
		return world ? world->GetFormID() : 0;
	}

	// Something is worn over the body
	bool Dressed(RE::Actor* a_actor)
	{
		return a_actor && a_actor->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kBody);
	}

	// The middle of an orifice's opening and the way out of it; none where the skeleton has no pelvis
	std::optional<std::pair<float3, float3>> FindOrifice(RE::Actor* a_actor, int a_orifice)
	{
		const auto& orifice = kOrifices[a_orifice];
		auto* pelvis = FindBone(a_actor, kPelvisBone);
		if (!pelvis)
			return std::nullopt;
		float3 outward = ToFloat3(pelvis->world.rotate * RE::NiPoint3(orifice.outward.x, orifice.outward.y, orifice.outward.z));
		outward.Normalize();
		return std::pair{ ToFloat3(pelvis->world * RE::NiPoint3(orifice.at.x, orifice.at.y, orifice.at.z)), outward };
	}

	struct Tip
	{
		float3 position;  // world
		float3 direction;
	};

	// Where a character's fluid leaves it and which way, from the last two bones of the shaft
	std::optional<Tip> FindTip(RE::Actor* a_actor)
	{
		static const RE::BSFixedString tipName(kTipBone);
		static const RE::BSFixedString shaftName(kShaftBone);
		auto* root = a_actor ? a_actor->Get3D(false) : nullptr;
		auto* tip = root ? root->GetObjectByName(tipName) : nullptr;
		auto* shaft = root ? root->GetObjectByName(shaftName) : nullptr;
		if (!tip || !shaft)
			return std::nullopt;
		const float3 end = ToFloat3(tip->world.translate);
		float3 direction = end - ToFloat3(shaft->world.translate);
		if (direction.Length() < 1e-3f)
			return std::nullopt;
		direction.Normalize();
		return Tip{ end + direction * kTipLength, direction };
	}

	// The shaft is in an opening: its tip is past it, the way in, and its line passes through it
	bool Into(const Tip& a_tip, const std::pair<float3, float3>& a_opening)
	{
		const auto& [middle, outward] = a_opening;
		const float3 back = middle - a_tip.position;
		const float along = back.Dot(a_tip.direction);
		const float depth = back.Dot(outward);
		return depth > 0.0f && depth < kPlugReach && along < 0.0f && along > -kPlugReach && a_tip.direction.Dot(outward) < 0.0f &&
		       (back - a_tip.direction * along).Length() < kRimReach;
	}

	// Everything a redraw changes on the device context, put back when this goes out of scope
	struct SavedState
	{
		explicit SavedState(ID3D11DeviceContext* a_context, bool a_saveIndexBuffer = false) :
			context(a_context),
			restoreIndex(a_saveIndexBuffer)
		{
			context->VSGetShader(vertexShader.put(), nullptr, nullptr);
			context->PSGetShader(pixelShader.put(), nullptr, nullptr);
			context->HSGetShader(hullShader.put(), nullptr, nullptr);
			context->DSGetShader(domainShader.put(), nullptr, nullptr);
			context->IAGetInputLayout(layout.put());
			context->IAGetPrimitiveTopology(&topology);
			if (restoreIndex)
				context->IAGetIndexBuffer(indexBuffer.put(), &indexFormat, &indexOffset);
			context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &depth);
			context->RSGetViewports(&viewportCount, viewports.data());
			context->RSGetState(rasterizer.put());
			context->OMGetBlendState(blend.put(), blendFactor, &sampleMask);
			context->OMGetDepthStencilState(depthState.put(), &stencilRef);
			context->VSGetShaderResources(kStrandSlot, kStrandSlots, resources.data());
			context->VSGetConstantBuffers(kStrandBufferSlot, 1, &buffer);
		}

		~SavedState()
		{
			context->VSSetShader(vertexShader.get(), nullptr, 0);
			context->PSSetShader(pixelShader.get(), nullptr, 0);
			context->HSSetShader(hullShader.get(), nullptr, 0);
			context->DSSetShader(domainShader.get(), nullptr, 0);
			context->IASetInputLayout(layout.get());
			context->IASetPrimitiveTopology(topology);
			if (restoreIndex)
				context->IASetIndexBuffer(indexBuffer.get(), indexFormat, indexOffset);
			context->OMSetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), depth);
			context->RSSetViewports(viewportCount, viewports.data());
			context->RSSetState(rasterizer.get());
			context->OMSetBlendState(blend.get(), blendFactor, sampleMask);
			context->OMSetDepthStencilState(depthState.get(), stencilRef);
			context->VSSetShaderResources(kStrandSlot, kStrandSlots, resources.data());
			context->VSSetConstantBuffers(kStrandBufferSlot, 1, &buffer);
			for (auto* target : targets)
				if (target)
					target->Release();
			for (auto* resource : resources)
				if (resource)
					resource->Release();
			if (depth)
				depth->Release();
			if (buffer)
				buffer->Release();
		}

		SavedState(const SavedState&) = delete;
		SavedState& operator=(const SavedState&) = delete;

		ID3D11DeviceContext* context;
		winrt::com_ptr<ID3D11VertexShader> vertexShader;
		winrt::com_ptr<ID3D11PixelShader> pixelShader;
		winrt::com_ptr<ID3D11HullShader> hullShader;
		winrt::com_ptr<ID3D11DomainShader> domainShader;
		winrt::com_ptr<ID3D11InputLayout> layout;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		bool restoreIndex;
		winrt::com_ptr<ID3D11Buffer> indexBuffer;
		DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
		UINT indexOffset = 0;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
		ID3D11DepthStencilView* depth = nullptr;
		std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
		UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		winrt::com_ptr<ID3D11RasterizerState> rasterizer;
		winrt::com_ptr<ID3D11BlendState> blend;
		float blendFactor[4]{};
		UINT sampleMask = 0;
		winrt::com_ptr<ID3D11DepthStencilState> depthState;
		UINT stencilRef = 0;
		std::array<ID3D11ShaderResourceView*, kStrandSlots> resources{};
		ID3D11Buffer* buffer = nullptr;
	};

	struct FluidGpuPass
	{
		explicit FluidGpuPass(std::string_view a_name) { globals::profiler->BeginPass(a_name); }
		~FluidGpuPass() { globals::profiler->EndPass(); }
		FluidGpuPass(const FluidGpuPass&) = delete;
		FluidGpuPass& operator=(const FluidGpuPass&) = delete;
	};
}

struct BodyFluids::Hooks
{
	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			globals::features::bodyFluids.BSLightingShader_SetupGeometry(a_pass);
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_RestoreGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			globals::features::bodyFluids.BSLightingShader_RestoreGeometry();
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, uint32_t a_renderMode, RE::BSShaderAccumulator* a_accumulator)
		{
			if (a_geometry && globals::features::bodyFluids.IsHidden(a_property, a_geometry)) {
				// Clear returns each pass to the engine's pool
				a_property->renderPassList.Clear();
				return &a_property->renderPassList;
			}
			return func(a_property, a_geometry, a_renderMode, a_accumulator);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ID3D11DeviceContext_DrawIndexed
	{
		static void WINAPI thunk(ID3D11DeviceContext* This, UINT a_indexCount, UINT a_startIndex, INT a_baseVertex)
		{
			func(This, a_indexCount, a_startIndex, a_baseVertex);
			auto& fluids = globals::features::bodyFluids;
			fluids.TakeHost();
			fluids.ReplayIntoAtlas(a_indexCount, a_startIndex, a_baseVertex);
			fluids.ReplayOwner(a_indexCount, a_startIndex, a_baseVertex);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
};

void BodyFluids::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Draw Fluid"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Off leaves the fluid where it is on the body and only stops drawing it."));
	}
	ImGui::Checkbox(T(TKEY("emit"), "Emit at Climax"), &settings.Emit);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("emit_tooltip"), "A male character emits fluid when OStim reports his climax. It flies from the tip the way it points, and stays where it lands."));
	}

	{
		auto _ = Util::DisableGuard(!settings.Enabled);
		ImGui::SliderFloat(T(TKEY("milkiness"), "Cloudiness"), &settings.Milkiness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("milkiness_tooltip"), "How much thicker parts of the fluid scatter light. Thin edges and trails stay clearer."));
		}
		ImGui::SliderFloat(T(TKEY("gloss"), "Gloss"), &settings.Gloss, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("gloss_tooltip"), "How sharp the wet highlight is. The highlight needs Wetness Effects to be installed."));
		}
		ImGui::SliderFloat(T(TKEY("relief"), "Relief"), &settings.Relief, 0.0f, kMaxRelief, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("relief_tooltip"), "How strongly the fluid's thickness bends the light. 1 is its real shape, higher exaggerates it."));
		}
	}

	ImGui::SliderFloat(T(TKEY("amount"), "Fluid Amount"), &settings.Amount, 0.0f, kMaxAmount, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("amount_tooltip"), "Scales the amount of fluid in new emissions. Zero prevents new emissions."));
	ImGui::SliderFloat(T(TKEY("viscosity"), "Viscosity"), &settings.Viscosity, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("cohesion"), "Cohesion"), &settings.Cohesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("skin_adhesion"), "Skin Adhesion"), &settings.SkinAdhesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("surface_adhesion"), "Surface Adhesion"), &settings.SurfaceAdhesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);

	ImGui::Checkbox(T(TKEY("land_anywhere"), "Lands on Anything"), &settings.LandAnywhere);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("land_anywhere_tooltip"), "Fluid that misses bare skin lands on whatever it meets: the floor, a bed, furniture, clothing. On clothing it moves with the character. Off, what misses skin falls out of sight."));
	}

	ImGui::Checkbox(T(TKEY("outflow"), "Runs Out From Inside"), &settings.Outflow);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("outflow_tooltip"), "Fluid let out inside a character, in a vaginal, anal or oral scene, stays in while he is in. Once he pulls out, some of it pools in the opening and pours back out of it, a little at a time, then runs down the skin."));
	}

	ImGui::Checkbox(T(TKEY("hide_other"), "Hide OCum Ascended's Fluids"), &settings.HideOtherFluids);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("hide_other_tooltip"), "Stops that mod's skin overlays, impact decals and fluid meshes from being drawn. Its spray particles are not hidden yet."));
	}
}

void BodyFluids::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Fire Test Spurts emits from the character nearest you, or from you when nobody is near. In play, a climax in an OStim scene does it."));
	{
		auto _ = Util::DisableGuard(settings.Amount <= 0.0f);
		if (Util::Button(T(TKEY("debug_fire"), "Fire Test Spurts"))) {
			auto* nearest = FindNearestActor();
			const bool firing = (nearest && StartEmitter(nearest)) || StartEmitter(RE::PlayerCharacter::GetSingleton());
			status = firing ? T(TKEY("debug_firing"), "Firing.") : broken ? T(TKEY("debug_broken"), "Strands are off after a device error; see the log.") :
			                                                                 T(TKEY("debug_no_tip"), "No character near has the bones fluid is fired from.");
		}
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("debug_clear"), "Remove All Fluid")))
		resetPending = true;

	ImGui::Checkbox(T(TKEY("debug_film_only"), "Show Skin Film Only"), &debugFilmOnly);
	const std::array views{
		T(TKEY("debug_view_final"), "Final compositing"),
		T(TKEY("debug_view_particles"), "Simulation particles"),
		T(TKEY("debug_view_geometry"), "Generated geometry"),
		T(TKEY("debug_view_raw_depth"), "Raw raster depth"),
		T(TKEY("debug_view_surface_depth"), "Reconstructed surface depth"),
		T(TKEY("debug_view_thickness"), "Fluid thickness"),
		T(TKEY("debug_view_normal"), "Fluid normals"),
		T(TKEY("debug_view_roughness"), "Fluid roughness"),
		T(TKEY("debug_view_specular"), "Specular contribution"),
		T(TKEY("debug_view_transmission"), "Transmission estimate"),
		T(TKEY("debug_view_intersection"), "Opaque depth intersections")
	};
	static_assert(std::tuple_size_v<decltype(views)> == static_cast<size_t>(DebugView::Count));
	if (ImGui::BeginCombo(T(TKEY("debug_view"), "Render diagnostic"), views[static_cast<size_t>(debugView)])) {
		for (size_t i = 0; i < views.size(); ++i) {
			const auto mode = static_cast<DebugView>(i);
			if (ImGui::Selectable(views[i], mode == debugView))
				debugView = mode;
		}
		ImGui::EndCombo();
	}
	auto fixedTooltip = [] {
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("debug_fixed_tooltip"), "Lays fluid at a fixed place on the body texture, without firing: the chest of a CBBE-layout female body."));
		}
	};
	if (Util::Button(T(TKEY("debug_self"), "Place on Myself")))
		PlaceTest(RE::PlayerCharacter::GetSingleton());
	fixedTooltip();
	ImGui::SameLine();
	if (Util::Button(T(TKEY("debug_nearest"), "Place on Nearest Character")))
		PlaceTest(FindNearestActor());
	fixedTooltip();

	if (!status.empty())
		ImGui::Text("%s", status.c_str());
	size_t flying = 0, lying = 0, elsewhere = 0;
	for (const auto& strand : strands)
		for (const auto& point : strand.points)
			++(point.film ? lying : point.grounded ? elsewhere : flying);
	const auto parts = SkinSurfaces::PartNames();
	ImGui::Text(T(TKEY("debug_state"), "Characters with fluid: %zu. Draws showing it last frame: %u."), films.size(), drawnLastFrame);
	ImGui::Text(T(TKEY("debug_strands"), "Characters emitting: %zu. Points in the air: %zu, on skin: %zu, on anything else: %zu. Strand draws last frame: %u."), emitters.size(), flying, lying, elsewhere, strandDrawsLastFrame);
	for (const auto& load : loads) {
		auto* receiver = RE::TESForm::LookupByID<RE::Actor>(load.receiver);
		ImGui::BulletText(T(TKEY("debug_load"), "%s holds %.2f inside: %s"), receiver ? receiver->GetDisplayFullName() : "", load.volume,
			!load.Found() ? T(TKEY("debug_load_searching"), "looking for where it went in") :
			load.plugged  ? T(TKEY("debug_load_plugged"), "still in") :
			                T(TKEY("debug_load_out"), "coming out"));
	}
	for (const auto& film : films) {
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(film.actor);
		ImGui::BulletText(T(TKEY("debug_film"), "%s (%08X), %s: %s"), actor ? actor->GetDisplayFullName() : "", film.actor, parts[film.part],
			film.skin ? T(TKEY("debug_film_found"), "found") : T(TKEY("debug_film_missing"), "not drawn yet"));
	}
}

void BodyFluids::LoadSettings(json& o_json)
{
	settings = o_json;
}

void BodyFluids::SaveSettings(json& o_json)
{
	o_json = settings;
}

void BodyFluids::RestoreDefaultSettings()
{
	settings = {};
}

void BodyFluids::ClearShaderCache()
{
	// The future of a compile still running would wait for it when destroyed, and this runs on the render thread
	// in the middle of a frame: it is set aside instead
	auto retire = [this](Shader& a_shader) {
		if (a_shader.compiling.valid())
			retired.push_back(std::move(a_shader.compiling));
		a_shader = {};
	};
	for (auto* shader : { &splatShader, &landShader, &probeShader, &groundShader, &atlasPixelShader, &ownerPixelShader, &transmissionResolve })
		retire(*shader);
	for (auto* shaders : { &atlasShaders, &strandShaders, &strandPixelShaders, &strandOpticalShaders }) {
		for (auto& [descriptor, shader] : *shaders)
			retire(shader);
		shaders->clear();
	}
}

BodyFluids::CommonBufferData BodyFluids::GetCommonBufferData() const
{
	return {
		std::lerp(kClearDensity, kCloudyDensity, std::clamp(settings.Milkiness, 0.0f, 1.0f)),
		std::lerp(kDullRoughness, kGlossyRoughness, std::clamp(settings.Gloss, 0.0f, 1.0f)),
		std::clamp(settings.Relief, 0.0f, kMaxRelief),
		1.0f / kFilmSize
	};
}

void BodyFluids::PostPostLoad()
{
	stl::write_vfunc<0x6, Hooks::BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x7, Hooks::BSLightingShader_RestoreGeometry>(RE::VTABLE_BSLightingShader[0]);
	stl::write_vfunc<0x2A, Hooks::BSLightingShaderProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
	logger::info("[Body Fluids] Installed hooks - BSLightingShader Setup/RestoreGeometry, BSLightingShaderProperty_GetRenderPasses");
}

void BodyFluids::DataLoaded()
{
	if (auto* events = SKSE::GetModCallbackEventSource()) {
		events->AddEventSink(this);
		logger::info("[Body Fluids] Listening for OStim's climax and scene end events");
	}
	sceneFiles = std::async(std::launch::async, [] {
		std::unordered_map<std::string, std::filesystem::path> files;
		try {
			std::error_code error;
			for (std::filesystem::recursive_directory_iterator it("Data/SKSE/Plugins/OStim/scenes", error), end; !error && it != end; it.increment(error)) {
				auto name = it->path().filename().string();
				std::ranges::transform(name, name.begin(), [](char a_char) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_char))); });
				if (name.ends_with(".json"))
					files.emplace(name.substr(0, name.size() - 5), it->path());
			}
		} catch (const std::exception& e) {
			logger::warn("[Body Fluids] OStim's scenes could not all be listed: {}", e.what());
		}
		logger::info("[Body Fluids] {} OStim scenes listed", files.size());
		return files;
	}).share();
}

uint32_t BodyFluids::SceneOrifices(std::string a_scene) const
{
	if (!sceneFiles.valid() || sceneFiles.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
		return 0;
	std::ranges::transform(a_scene, a_scene.begin(), [](char a_char) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_char))); });
	const auto& files = sceneFiles.get();
	const auto file = files.find(a_scene);
	if (file == files.end())
		return 0;
	std::ifstream stream(file->second);
	const auto scene = json::parse(stream, nullptr, false, true);
	if (scene.is_discarded() || !scene.is_object() || !scene.contains("actions") || !scene["actions"].is_array())
		return 0;
	uint32_t inside = 0;
	for (const auto& action : scene["actions"]) {
		if (!action.is_object() || !action.contains("type") || !action["type"].is_string())
			continue;
		const auto& type = action["type"].get_ref<const std::string&>();
		for (size_t i = 0; i < std::size(kOrifices); ++i)
			if (type == kOrifices[i].act)
				inside |= 1u << i;
	}
	return inside;
}

void BodyFluids::SetupResources()
{
	winrt::com_ptr<ID3D11Resource> texture;
	winrt::com_ptr<ID3D11ShaderResourceView> view;
	constexpr auto path = L"Data\\Shaders\\BodyFluids\\FluidMaterial.dds";
	if (SUCCEEDED(DirectX::CreateDDSTextureFromFile(globals::d3d::device, path, texture.put(), view.put()))) {
		Util::SetResourceName(texture.get(), "BodyFluids::Material");
		Util::SetResourceName(view.get(), "BodyFluids::Material SRV");
	} else {
		logger::warn("[Body Fluids] FluidMaterial.dds could not be loaded");
	}
	materialView = std::move(view);

	static bool hooked = false;
	if (std::exchange(hooked, true))
		return;
	stl::detour_vfunc<12, Hooks::ID3D11DeviceContext_DrawIndexed>(globals::d3d::context);
	logger::info("[Body Fluids] Installed hooks - ID3D11DeviceContext_DrawIndexed");
}

void BodyFluids::GameReset()
{
	resetPending = true;
}

RE::BSEventNotifyControl BodyFluids::ProcessEvent(const SKSE::ModCallbackEvent* a_event, RE::BSTEventSource<SKSE::ModCallbackEvent>*)
{
	// Both give the thread's id as the number
	if (a_event && a_event->sender && a_event->eventName == "ostim_actor_orgasm") {
		// The text is the scene's id
		const uint32_t inside = SceneOrifices(a_event->strArg.c_str());
		std::scoped_lock lock(startMutex);
		starting.push_back({ a_event->sender->GetFormID(), static_cast<int>(a_event->numArg), inside });
	} else if (a_event && a_event->eventName == "ostim_thread_end") {
		std::scoped_lock lock(startMutex);
		ending.push_back(static_cast<int>(a_event->numArg));
	}
	return RE::BSEventNotifyControl::kContinue;
}

bool BodyFluids::IsHidden(const RE::BSLightingShaderProperty* a_property, const RE::BSGeometry* a_geometry) const
{
	if (!settings.HideOtherFluids)
		return false;
	// Every fluid that mod draws is alpha blended, which most lighting shapes are not
	const auto* alpha = static_cast<const RE::NiAlphaProperty*>(a_geometry->GetGeometryRuntimeData().alphaProperty.get());
	const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(a_property->material);
	if (!alpha || !alpha->GetAlphaBlending() || !material)
		return false;
	// The bound texture is what is drawn; the texture set is what was asked for, and may still be loading
	return (material->diffuseTexture && IsOtherFluid(material->diffuseTexture->name.c_str())) ||
	       (material->textureSet && IsOtherFluid(material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse)));
}

BodyFluids::Film* BodyFluids::FindFilm(uint32_t a_id)
{
	const auto found = std::ranges::find(films, a_id, &Film::id);
	return found != films.end() ? &*found : nullptr;
}

BodyFluids::Film* BodyFluids::FindFilm(RE::FormID a_actor, uint32_t a_part)
{
	const auto found = std::ranges::find_if(films, [&](const Film& a_film) { return a_film.actor == a_actor && a_film.part == a_part; });
	return found != films.end() ? &*found : nullptr;
}

BodyFluids::Film* BodyFluids::GetFilm(RE::Actor* a_actor, uint32_t a_part, bool a_evict)
{
	if (auto* film = FindFilm(a_actor->GetFormID(), a_part))
		return film;

	if (films.size() >= kMaxFilms) {
		if (!a_evict)
			return nullptr;
		const auto* player = RE::PlayerCharacter::GetSingleton();
		const auto canEvict = [&](const Film& a_film) {
			return a_film.actor != a_actor->GetFormID() && (!player || a_film.actor != player->GetFormID());
		};
		auto victim = std::ranges::find_if(films, [&](const Film& a_film) { return !a_film.wet && canEvict(a_film); });
		if (victim == films.end())
			victim = std::ranges::find_if(films, canEvict);
		if (victim == films.end())
			return nullptr;
		films.erase(victim);
	}
	auto& film = films.emplace_back();
	film.id = ++serial;
	film.actor = a_actor->GetFormID();
	film.part = a_part;
	return &film;
}

void BodyFluids::EnsureHeight(Film& a_film)
{
	if (a_film.height)
		return;
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = kFilmSize;
	desc.MipLevels = desc.ArraySize = 1;
	// The splat shader reads the map it writes, which every device allows only for a 32-bit format
	desc.Format = DXGI_FORMAT_R32_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	a_film.height = std::make_unique<Texture2D>(desc, "BodyFluids::Height");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = desc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;
	a_film.height->CreateSRV(srvDesc);
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = desc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	a_film.height->CreateUAV(uavDesc);

	const float dry[4]{};
	globals::d3d::context->ClearUnorderedAccessViewFloat(a_film.height->uav.get(), dry);
}

float BodyFluids::Random(float a_min, float a_max)
{
	return std::uniform_real_distribution<float>(a_min, a_max)(random);
}

void BodyFluids::AddSplat(std::vector<Splat>& a_pending, float2 a_center, float a_radius, float a_height)
{
	a_pending.push_back({ a_center, { 1.0f, 0.0f }, a_radius, 1.0f, a_height, Random(0.0f, 100.0f) });
}

void BodyFluids::LayStrand(std::vector<Splat>& a_pending, float2 a_start, float a_heading, float a_length, float a_radius, float a_height, float a_toTexture)
{
	float2 point = a_start;
	float heading = a_heading;
	float curvature = 0.0f;  // per game unit
	const float phase = Random(0.0f, 6.2832f);
	for (float along = 0.0f; along < a_length;) {
		const float wave = 1.0f + 0.15f * std::sin(phase + along * 2.2f);
		const float radius = a_radius * wave * std::lerp(1.0f, 0.55f, along / a_length);
		const float2 direction{ std::cos(heading), std::sin(heading) };
		a_pending.push_back({ point, direction, radius * a_toTexture, 1.35f, a_height / kStrandOverlap, 0.0f, 0.0f });

		const float step = kStrandSpacing * radius;
		along += step;
		point += direction * (step * a_toTexture);
		curvature = 0.9f * curvature + Random(-0.06f, 0.06f);
		heading += curvature * step;
	}
	AddSplat(a_pending, point, 1.35f * a_radius * a_toTexture, 3.0f * a_height);
}

void BodyFluids::LaySpurt(std::vector<Splat>& a_pending, float2 a_center, float a_heading, std::optional<float> a_down, float a_toTexture)
{
	// Where the strand hits it smears into a pool along the way it was going, and drops spatter round it
	const float2 along{ std::cos(a_heading), std::sin(a_heading) };
	const float pool = Random(0.3f, 0.42f);
	a_pending.push_back({ a_center, along, pool * a_toTexture, Random(1.3f, 1.8f), Random(0.11f, 0.16f), Random(0.0f, 100.0f) });
	a_pending.push_back({ a_center, along, kHaloWidth * pool * a_toTexture, 1.5f, kHaloHeight, Random(0.0f, 100.0f) });
	for (int drops = static_cast<int>(Random(3.0f, 8.0f)); drops > 0; --drops) {
		const float angle = Random(0.0f, 6.2832f);
		const float distance = Random(0.6f, 1.4f) * a_toTexture;
		AddSplat(a_pending, { a_center.x + std::cos(angle) * distance, a_center.y + std::sin(angle) * distance }, Random(0.05f, 0.12f) * a_toTexture, Random(0.03f, 0.06f));
	}

	// The rest of the strand lies along the way it was going, and sometimes it split in flight
	LayStrand(a_pending, a_center, a_heading, Random(2.0f, 5.0f), Random(0.15f, 0.22f), Random(0.025f, 0.04f), a_toTexture);
	if (Random(0.0f, 1.0f) < 0.5f)
		LayStrand(a_pending, a_center, a_heading + Random(-0.6f, 0.6f), Random(1.5f, 3.0f), Random(0.06f, 0.09f), Random(0.012f, 0.02f), a_toTexture);
	// Fluid from the pool runs down the body; where the skin faces up or down it stays in the pool
	if (a_down) {
		const float2 across{ -std::sin(*a_down), std::cos(*a_down) };
		for (int i = -1; i <= 1; ++i) {
			const auto start = a_center + across * ((static_cast<float>(i) + Random(-0.2f, 0.2f)) * pool * a_toTexture);
			LayStrand(a_pending, start, *a_down + Random(-0.14f, 0.14f), Random(1.5f, 5.0f), Random(0.09f, 0.15f), Random(0.016f, 0.032f), a_toTexture);
		}
	}
}

void BodyFluids::PlaceTest(RE::Actor* a_actor)
{
	if (!a_actor) {
		status = T(TKEY("debug_placed_nobody"), "No character to place it on.");
		return;
	}
	auto* film = GetFilm(a_actor, kBody, true);
	film->wet = true;
	// Down the torso is down the texture
	LaySpurt(film->pending, testPosition, Random(0.0f, 6.2832f), 1.5708f, 1.0f / kUnitsPerTexture);
	status = T(TKEY("debug_placed_fixed"), "Placed at the fixed spot.");
}

bool BodyFluids::StartEmitter(RE::Actor* a_actor, int a_thread, uint32_t a_inside)
{
	const float amount = std::clamp(settings.Amount, 0.0f, kMaxAmount);
	if (amount == 0.0f)
		return true;
	const auto tip = FindTip(a_actor);
	if (!tip || broken)
		return false;
	if (std::ranges::any_of(emitters, [&](const Emitter& a_emitter) { return a_emitter.actor == a_actor->GetFormID() && !a_emitter.from; }))
		return true;

	Emitter emitter;
	emitter.actor = a_actor->GetFormID();
	emitter.thread = a_thread;
	emitter.inside = a_inside;
	emitter.dressed = Dressed(a_actor);
	emitter.pulses = BodyFluidsJet::Schedule(amount, [this](float low, float high) { return Random(low, high); });
	const auto count = emitter.pulses.size();

	// Skin needs a film to be landed on: its atlas is how the landing is found. The nearest bodies get theirs first.
	std::vector<std::pair<float, RE::Actor*>> nearby{ { 0.0f, a_actor } };
	ForEachActor([&](RE::Actor* a_other) {
		const float distance = float3::Distance(ToFloat3(a_other->GetPosition()), tip->position);
		if (a_other != a_actor && a_other->Get3D(false) && distance < kEmitterReach)
			nearby.emplace_back(distance, a_other);
	});
	std::ranges::sort(nearby);
	auto* player = RE::PlayerCharacter::GetSingleton();
	for (auto* priority : { static_cast<RE::Actor*>(player), a_actor })
		if (priority && priority->Get3D(false) && float3::Distance(ToFloat3(priority->GetPosition()), tip->position) < kEmitterReach)
			for (const auto part : kParts)
				GetFilm(priority, part, true);
	for (const auto& [distance, actor] : nearby)
		for (const auto part : kParts)
			GetFilm(actor, part, false);

	emitters.push_back(std::move(emitter));
	std::string into;
	for (size_t i = 0; i < std::size(kOrifices); ++i)
		if ((a_inside >> i) & 1)
			into += std::format(", its scene has it in a {}", kOrifices[i].name);
	logger::info("[Body Fluids] {} ({:08X}) emits {} spurts{}", a_actor->GetDisplayFullName(), a_actor->GetFormID(), count, into);
	return true;
}

void BodyFluids::Enter(RE::FormID a_emitter, RE::FormID a_receiver, int a_orifice)
{
	auto load = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.receiver == a_receiver && a_load.emitter == a_emitter && a_load.plugged; });
	if (load == loads.end()) {
		load = loads.emplace(loads.end());
		load->receiver = a_receiver;
		load->emitter = a_emitter;
	}
	if (std::exchange(load->orifice, a_orifice) != a_orifice)
		logger::info("[Body Fluids] {:08X} is in {:08X}'s {}", a_emitter, a_receiver, kOrifices[a_orifice].name);
}

void BodyFluids::UpdateEmitters(float a_delta, std::span<const int> a_ended)
{
	for (auto& emitter : emitters) {
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(emitter.actor);
		// What comes back out of a body comes out of the opening it went in by
		std::optional<Tip> tip;
		if (emitter.from) {
			const auto load = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.receiver == emitter.actor && a_load.emitter == emitter.from; });
			if (const auto opening = load != loads.end() ? OpeningNow(*load) : std::nullopt)
				tip = Tip{ opening->first + opening->second * kPoolLift, opening->second };
		} else
			tip = FindTip(actor);
		const bool ended = emitter.thread >= 0 && std::ranges::find(a_ended, emitter.thread) != a_ended.end();
		if (!tip || ended || (!emitter.dressed && Dressed(actor))) {
			emitter.pulse = emitter.pulses.size();
			continue;
		}
		emitter.previousTip = emitter.tipKnown ? emitter.tip : tip->position;
		emitter.previousDirection = emitter.tipKnown ? emitter.direction : tip->direction;
		emitter.tipVelocity = a_delta > 0.0f ? (tip->position - emitter.previousTip) / a_delta : float3();
		if (emitter.tipVelocity.Length() > kMaxTipSpeed) {
			emitter.previousTip = tip->position;
			emitter.previousDirection = tip->direction;
			emitter.tipVelocity = {};
		}
		emitter.tip = tip->position;
		emitter.direction = tip->direction;
		emitter.tipKnown = true;

		// In whoever's orifice its scene has it in and its shaft goes through, however far the tip pokes out
		if (!emitter.inside)
			continue;
		ForEachActor([&](RE::Actor* a_other) {
			if (a_other == actor || !a_other->Get3D(false) || float3::Distance(ToFloat3(a_other->GetPosition()), tip->position) > kEmitterReach)
				return;
			for (int i = 0; i < static_cast<int>(std::size(kOrifices)); ++i) {
				if ((emitter.inside >> i) & 1) {
					if (const auto opening = FindOrifice(a_other, i); opening && Into(*tip, *opening))
						Enter(emitter.actor, a_other->GetFormID(), i);
				}
			}
		});
	}
	std::erase_if(emitters, [](const Emitter& a_emitter) { return a_emitter.pulse >= a_emitter.pulses.size(); });
}

void BodyFluids::UpdateBodies(float a_delta)
{
	std::unordered_map<RE::FormID, float3> now;
	for (const auto& film : films) {
		if (now.contains(film.actor))
			continue;
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(film.actor);
		auto* pelvis = FindBone(actor, kPelvisBone);
		if (!pelvis)
			continue;
		const float3 at = ToFloat3(pelvis->world.translate);
		now[film.actor] = at;
		const auto before = bodies.find(film.actor);
		if (before == bodies.end())
			continue;
		const float3 moved = at - before->second;
		if (moved.Length() <= kSnapSpeed * a_delta + kSnapSlack)
			continue;

		// What lies on it goes with it, and so do the threads that hang from it. Where it is read from the skin
		// next, it has not moved since now; and fluid that was to land on it lands where it is next found. What
		// lies on what it wears goes with its bones, which have moved already.
		std::vector<uint32_t> own;
		for (const auto& other : films)
			if (other.actor == film.actor)
				own.push_back(other.id);
		auto isOwn = [&](uint32_t a_film) { return a_film && std::ranges::find(own, a_film) != own.end(); };
		auto worn = [&](const Point& a_point) { return a_point.grounded && a_point.wearer == film.actor; };
		for (auto& strand : strands) {
			const bool held = std::ranges::any_of(strand.points, [&](const Point& a_point) { return isOwn(a_point.film) || worn(a_point); });
			for (auto& point : strand.points) {
				if (isOwn(point.film)) {
					point.position += moved;
					point.carried = {};
					point.placed = clock;
				} else if (held && point.hangs)
					point.position += moved;
				if (point.spot && (isOwn(point.spot->film) || (!point.spot->film && point.spot->wearer == film.actor)))
					point.spot.reset();
			}
		}
	}
	bodies = std::move(now);
}

void BodyFluids::Hold(RE::FormID a_emitter, RE::FormID a_receiver, float a_volume)
{
	// What began inside the body it left, or did not come from a tip, is only gone
	if (!a_emitter || a_emitter == a_receiver)
		return;
	auto load = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.receiver == a_receiver && a_load.emitter == a_emitter && a_load.plugged; });
	if (load == loads.end()) {
		load = loads.emplace(loads.end());
		load->receiver = a_receiver;
		load->emitter = a_emitter;
	}
	load->volume += a_volume;
}

std::optional<std::pair<float3, float3>> BodyFluids::OpeningNow(const Load& a_load) const
{
	auto* receiver = RE::TESForm::LookupByID<RE::Actor>(a_load.receiver);
	if (a_load.orifice >= 0)
		return FindOrifice(receiver, a_load.orifice);
	auto* bone = a_load.opening ? FindBone(receiver, a_load.bone) : nullptr;
	if (!bone)
		return std::nullopt;
	float3 outward = ToFloat3(bone->world.rotate * a_load.outward);
	outward.Normalize();
	return std::pair{ ToFloat3(bone->world * a_load.local), outward };
}

const BodyFluids::Emitter* BodyFluids::Pool(const Strand& a_strand) const
{
	const auto pool = std::ranges::find(emitters, a_strand.id, &Emitter::strand);
	return pool != emitters.end() && pool->from && pool->tipKnown && !a_strand.points.empty() ? &*pool : nullptr;
}

BodyFluids::Strand& BodyFluids::NewStrand(Emitter& a_emitter)
{
	auto& strand = strands.emplace_back();
	strand.id = a_emitter.strand = ++serial;
	strand.seed = Random(0.0f, 100.0f);
	strand.emitter = a_emitter.actor;
	strand.jet = !a_emitter.from;
	return strand;
}

BodyFluids::Emitter& BodyFluids::StartOutflow(const Load& a_load)
{
	// It runs until it is stopped, or has all poured out
	auto& pool = emitters.emplace_back();
	pool.actor = a_load.receiver;
	pool.from = a_load.emitter;
	pool.dressed = Dressed(RE::TESForm::LookupByID<RE::Actor>(a_load.receiver));
	pool.pulses = { { 0.0f, FLT_MAX, kPourSpeed, 0.0f } };
	pool.pourAt = Random(kPourMin, kPourMax);
	// Fed from the start, so that the pool is drawn as it fills
	NewStrand(pool);
	return pool;
}

void BodyFluids::Pour(Emitter& a_pool, float a_step)
{
	// Once the load has no more to give, the rest pours out
	const auto load = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.receiver == a_pool.actor && a_load.emitter == a_pool.from; });
	const bool exhausted = load == loads.end() || load->volume < kSpentRadius * kSpentRadius || load->out > kOutflowTime;
	if (exhausted && a_pool.pool < kSpentRadius * kSpentRadius) {
		a_pool.pulse = a_pool.pulses.size();
		return;
	}
	if (a_pool.pourTo < 0.0f && (a_pool.pool >= a_pool.pourAt || exhausted)) {
		a_pool.pourTo = exhausted ? 0.0f : kPourLeft * a_pool.pool;
		a_pool.sinceEmit = kPourInterval;
	}
	a_pool.tipRadius = PoolRadius(a_pool.pool);
	if (a_pool.pourTo < 0.0f)
		return;
	a_pool.sinceEmit += a_step;
	if (a_pool.sinceEmit < kPourInterval || PointCount() >= kMaxPoints)
		return;
	a_pool.sinceEmit -= kPourInterval;

	// It oozes out as a thread that hangs from the pool, held to the one before it as far apart as they came out
	auto strand = std::ranges::find(strands, a_pool.strand, &Strand::id);
	auto& points = strand != strands.end() ? strand->points : NewStrand(a_pool).points;
	const float3 start = a_pool.tip + a_pool.direction * (a_pool.tipRadius + kPoolLift);
	float along = 0.0f;
	if (!points.empty()) {
		auto& previous = points.back();
		previous.rest = previous.hold = std::max(float3::Distance(previous.position, start), kMinRest);
		along = previous.along + previous.rest;
	}
	const float radius = std::max(kPourWidth * a_pool.tipRadius, kSpentRadius);
	auto& point = points.emplace_back();
	point.serial = ++serial;
	point.along = along;
	point.position = start;
	point.velocity = a_pool.direction * kPourSpeed + a_pool.tipVelocity;
	point.radius = radius;
	point.hangs = true;
	point.rest = point.hold = a_pool.tipRadius + kPoolLift;
	a_pool.pool = std::max(a_pool.pool - radius * radius * kPourSpeed * kPourInterval, 0.0f);
	++emitted;
	if (a_pool.pool > a_pool.pourTo)
		return;

	// Out: the thread lets go of the pool, which fills again
	a_pool.pourTo = -1.0f;
	a_pool.pourAt = Random(kPourMin, kPourMax);
	NewStrand(a_pool);
	if (exhausted)
		a_pool.pulse = a_pool.pulses.size();
}

void BodyFluids::UpdateLoads(float a_delta)
{
	for (auto& load : loads) {
		// Not let out, it is only gone
		if (!settings.Outflow)
			load.volume = 0.0f;
		const auto opening = OpeningNow(load);
		if (!opening)
			continue;
		const auto tip = FindTip(RE::TESForm::LookupByID<RE::Actor>(load.emitter));
		const bool was = load.plugged;
		load.plugged = tip && Into(*tip, *opening);
		if (load.plugged || !settings.Outflow)
			continue;
		if (was) {
			const float held = load.volume;
			load.volume = std::min(load.volume, kMaxOutflow);
			load.out = 0.0f;
			load.wait = Random(kOutflowWaitMin, kOutflowWaitMax);
			logger::info("[Body Fluids] {:08X} pulled out of {:08X}, which holds {:.2f}; {:.2f} of it seeps back out", load.emitter, load.receiver, held, load.volume);
		}
		load.out += a_delta;
		if (load.out < load.wait)
			continue;
		// It seeps into the pool in the opening
		auto pool = std::ranges::find_if(emitters, [&](const Emitter& a_emitter) { return a_emitter.actor == load.receiver && a_emitter.from == load.emitter; });
		auto& into = pool != emitters.end() ? *pool : StartOutflow(load);
		const float given = load.volume * (1.0f - std::exp(-kOutflowRate * a_delta));
		load.volume -= given;
		into.pool += given;
	}
	std::erase_if(loads, [&](const Load& a_load) {
		auto* receiver = RE::TESForm::LookupByID<RE::Actor>(a_load.receiver);
		const bool unfound = !a_load.Found() && a_load.searches >= kOpeningSearches;
		if (unfound)
			logger::info("[Body Fluids] Where {:08X} went into {:08X} was not found; what it holds stays in", a_load.emitter, a_load.receiver);
		// While the shaft is in, what it lets out goes on into it; while its pool is there, that needs the opening
		const bool pooling = std::ranges::any_of(emitters, [&](const Emitter& a_emitter) { return a_emitter.actor == a_load.receiver && a_emitter.from == a_load.emitter; });
		const bool spent = !a_load.plugged && !pooling && (a_load.volume < kSpentRadius * kSpentRadius || a_load.out > kOutflowTime);
		return unfound || !receiver || !receiver->Get3D(false) || (a_load.opening && !FindFilm(a_load.opening->film)) || spent;
	});
}

void BodyFluids::Emit(Emitter& a_emitter, float a_step, float a_frameShare)
{
	if (a_emitter.from) {
		Pour(a_emitter, a_step);
		return;
	}
	a_emitter.clock += a_step;
	while (a_emitter.pulse < a_emitter.pulses.size()) {
		const auto& pulse = a_emitter.pulses[a_emitter.pulse];
		const float into = a_emitter.clock - pulse.start;
		if (into < 0.0f)
			return;
		if (into >= pulse.duration) {
			a_emitter.strand = 0;
			a_emitter.sinceEmit = kEmitInterval;
			++a_emitter.pulse;
			continue;
		}
		a_emitter.sinceEmit += a_step;
		if (a_emitter.sinceEmit < kEmitInterval)
			return;
		a_emitter.sinceEmit -= kEmitInterval;
		const auto pressure = BodyFluidsJet::LaunchPressure(into / pulse.duration);
		const float radius = pulse.radius * pressure.width;

		// While its shaft is in another body, what it lets out stays there, however far the tip pokes through
		const auto held = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.emitter == a_emitter.actor && a_load.plugged && a_load.Found(); });
		if (held != loads.end()) {
			held->volume += radius * radius;
			a_emitter.strand = 0;
			++emitted;
			++absorbed;
			return;
		}

		const float3 nozzle = a_emitter.previousTip + (a_emitter.tip - a_emitter.previousTip) * a_frameShare;
		auto strand = std::ranges::find(strands, a_emitter.strand, &Strand::id);
		if (strand == strands.end()) {
			// The oldest strand makes room, unless an emitter still feeds it
			if (PointCount() >= kMaxPoints && !strands.empty() && std::ranges::find(emitters, strands.front().id, &Emitter::strand) == emitters.end())
				strands.erase(strands.begin());
			NewStrand(a_emitter);
			strand = strands.end() - 1;
			float3 forward = a_emitter.previousDirection + (a_emitter.direction - a_emitter.previousDirection) * a_frameShare;
			forward = forward.LengthSquared() > 1e-4f ? forward / forward.Length() : a_emitter.direction;
			a_emitter.jetHeading = BodyFluidsJet::Aim(forward, pulse);
		}

		auto& points = strand->points;
		float along = 0.0f;
		if (!points.empty()) {
			points.back().rest = std::max(float3::Distance(points.back().position, nozzle), kMinRest);
			along = points.back().along + points.back().rest;
		}

		auto& point = points.emplace_back();
		point.serial = ++serial;
		point.along = along;
		point.position = nozzle;
		point.velocity = a_emitter.jetHeading * (pulse.speed * pressure.speed) + a_emitter.tipVelocity;
		point.radius = radius;
		++emitted;
		return;
	}
}

void BodyFluids::Land(std::vector<Point>& a_points, size_t a_point)
{
	auto& points = a_points;
	auto& point = points[a_point];
	const Spot spot = *point.spot;
	point.spot.reset();
	auto* film = spot.film ? FindFilm(spot.film) : nullptr;
	if (spot.film && !film)
		return;
	if (point.film)
		if (auto* previous = FindFilm(point.film))
			LayTrail(*previous, point);

	point.uv = spot.uv;
	point.trailUV = spot.uv;
	point.position = spot.position;
	point.toTexture = spot.toTexture;
	point.lain = point.trail = point.tail = point.edge = 0.0f;
	point.spread = 1.0f;
	point.placed = clock;
	point.carried = {};
	point.carrierAcceleration = {};
	point.normalU = point.normalV = {};
	point.slide = {};
	point.releaseTime = 0.0f;
	point.grip = point.dripReserve = 0.0f;
	point.hangs = false;
	point.sweepStart.reset();
	point.normal = {};
	Lie(point, spot.normal);
	if (film) {
		point.film = spot.film;
		point.grounded = false;
		point.surveyed = false;
		film->wet = true;
		++landed;
	} else {
		// On anything else it lies as it was found to, still in the space of what carries it
		point.film = 0;
		point.grounded = true;
		point.surveyed = true;
		point.slide = {};
		auto* wearer = spot.wearer ? RE::TESForm::LookupByID<RE::Actor>(spot.wearer) : nullptr;
		auto* bone = wearer ? NearestBone(wearer, spot.position) : nullptr;
		point.wearer = bone ? spot.wearer : 0;
		point.bone.reset(bone);
		point.body = bone ? wearer->Get3D(false) : nullptr;
		if (bone) {
			point.local = bone->world.Invert() * RE::NiPoint3(spot.position.x, spot.position.y, spot.position.z);
			point.localNormal = bone->world.rotate.Transpose() * RE::NiPoint3(spot.normal.x, spot.normal.y, spot.normal.z);
		}
		point.place = bone ? 0 : CurrentPlace();
		++landedElsewhere;
	}

	// Lying beside a neighbour along the strand, it is as far from it as it should be: what drew the strand
	// out in flight is over
	auto settle = [](Point& a_first, const Point& a_second) {
		if (!a_first.torn && Lies(a_first) && Lies(a_second) && Apart(a_first, a_second) < kJoinDistance)
			a_first.rest = std::max(Apart(a_first, a_second), kMinRest);
	};
	if (a_point > 0)
		settle(points[a_point - 1], point);
	if (a_point + 1 < points.size())
		settle(point, points[a_point + 1]);
}

bool BodyFluids::BakeFilm(Strand& a_strand, size_t a_point, bool a_fed)
{
	const auto& points = a_strand.points;
	auto& point = a_strand.points[a_point];
	if (!point.film || !point.surveyed || point.lain < kFilmSettleTime || point.feeds || point.edge > 0.0f ||
		point.velocity.LengthSquared() >= 1e-8f || point.tail > 1e-3f)
		return false;
	auto* film = FindFilm(point.film);
	if (!film || (a_point > 0 && !points[a_point - 1].torn) ||
		(!point.torn && a_point + 1 < points.size()) || (a_fed && a_point + 1 == points.size()))
		return false;

	const float torso = film->part == kBody ? 1.0f : 0.0f;
	const float peak = point.radius * BodyFluidsContact::CoatHeight(point.radius, point.spread, torso);
	if (BodyFluidsContact::CoatDepth(peak) > BodyFluidsContact::MaxFilmDepth)
		return false;
	const auto stamp = BodyFluidsContact::CircularFootprint(point.alongU.LengthSquared(), point.alongV.LengthSquared(),
		point.alongU.Dot(point.alongV), point.radius * BodyFluidsContact::CoatWidth(point.spread, torso));
	if (stamp.radius < 0.75f / kFilmSize || !SplatShader())
		return false;

	LayTrail(*film, point);
	film->pending.push_back({ point.uv, { stamp.u, stamp.v }, stamp.radius, stamp.stretch, peak, 0.0f, 0.0f, true, 0.0f, false, true });
	return true;
}

bool BodyFluids::Joined(const Point& a_point, const Point& a_other)
{
	return a_point.film && a_point.film == a_other.film && float2::Distance(a_point.uv, a_other.uv) < kJoinDistance * a_point.toTexture;
}

float BodyFluids::Apart(const Point& a_point, const Point& a_other)
{
	// On one skin the texture measures it, however the body moves. Over a seam of the texture, between parts
	// or bodies, and to a point in the air, it is between where the two were last known to be.
	return Joined(a_point, a_other) ? float2::Distance(a_point.uv, a_other.uv) / a_point.toTexture : float3::Distance(a_point.position, a_other.position);
}

float BodyFluids::Reach(const Point& a_point, const Point& a_next)
{
	// A thread parts by how far it has drawn out, not by this: it is only never longer than a thread can be
	if (a_point.hangs || a_next.hangs)
		return kMaxThread;
	if (!Lies(a_point) && !Lies(a_next)) {
		// The narrowest part of a free strand pinches off first
		return BodyFluidsMotion::BreakLength(a_point.rest, std::min(a_point.radius, a_next.radius), BodyFluidsJet::FirstRadius, kThinTearStretch, kTearStretch);
	}
	if (!Lies(a_point) || !Lies(a_next))
		return kTearStretch * a_point.rest;
	// Both lie on something. Where no texture measures between them they may be on two parts, two bodies or
	// anything else, with air between: no strand spans that, only what lies side by side holds.
	const float held = kSkinTearStretch * a_point.rest;
	return Joined(a_point, a_next) ? held : std::min(held, kJoinDistance);
}

size_t BodyFluids::PointCount() const
{
	size_t count = 0;
	for (const auto& strand : strands)
		count += strand.points.size();
	return count;
}

float3 BodyFluids::Place(const Point& a_point) const
{
	return Lies(a_point) ? a_point.position + a_point.carried * std::clamp(clock - a_point.placed, 0.0f, kCarryTime) : a_point.position;
}

float3 BodyFluids::Speed(const Point& a_point)
{
	return Lies(a_point) ? a_point.velocity + a_point.carried : a_point.velocity;
}

void BodyFluids::Part(Strand& a_strand, size_t a_point)
{
	auto& points = a_strand.points;
	const auto& first = points[a_point];
	const auto& second = points[a_point + 1];
	const float length = float3::Distance(first.position, second.position);
	// Lying along skin, wholly in flight, or too short or too long to be a thread, it only parts
	if (Joined(first, second) || !(Lies(first) || Lies(second)) || length < kMinThread || length > kMaxThread || PointCount() + kMaxThreadPoints > kMaxPoints) {
		points[a_point].torn = true;
		return;
	}
	// Between two places it lies at it hangs from both. With one end lying somewhere it parts somewhere about
	// the middle, and what lies there holds what hangs from it.
	if (Lies(first) && Lies(second))
		Hang(a_strand, a_point, 0.0f, 1.0f);
	else if (const float cut = Random(0.35f, 0.65f); Lies(first))
		Hang(a_strand, a_point, 0.0f, cut);
	else
		Hang(a_strand, a_point, cut, 1.0f);
}

void BodyFluids::Hang(Strand& a_strand, size_t a_point, float a_from, float a_to)
{
	auto& points = a_strand.points;
	const Point first = points[a_point], second = points[a_point + 1];
	const float3 origin = Place(first);
	const float3 across = Place(second) - origin;
	const float length = across.Length();
	const bool fromFirst = a_from <= 0.0f, toSecond = a_to >= 1.0f;
	const auto count = static_cast<size_t>(std::clamp((a_to - a_from) * length / kThreadSpacing, 1.0f, static_cast<float>(kMaxThreadPoints)));
	// Each stretch between two of its points, as a share of the whole
	const float share = (a_to - a_from) / static_cast<float>(count - 1 + fromFirst + toSecond);
	auto stretch = [&](Point& a_start) {
		a_start.torn = false;
		a_start.hold = share * length;
		// Left whole it hangs as it is; parted, it springs back
		a_start.back = fromFirst && toSecond ? 0.0f : kSnapTime;
		// It is not all of one strength: where it is weakest is where it will part
		a_start.rest = std::max(share * first.rest, a_start.hold / kHangStretch) * Random(0.85f, 1.15f);
	};

	std::vector<Point> thread(count);
	float firstArea = first.radius * first.radius, secondArea = second.radius * second.radius;
	const float3 inherited = BodyFluidsMotion::MixedVelocity(Speed(first), firstArea, Speed(second), secondArea);
	float weight = 0.0f;
	for (size_t i = 0; i < count; ++i) {
		const float at = a_from + share * static_cast<float>(i + fromFirst);
		// The parted tip holds slightly more than the rest of the strand.
		const bool end = (!toSecond && i + 1 == count) || (!fromFirst && i == 0);
		auto& point = thread[i];
		point.serial = ++serial;
		point.position = origin + across * at;
		point.velocity = inherited;
		point.radius = std::lerp(first.radius, second.radius, at) * (end ? 0.72f : kThreadRadius);
		weight += point.radius * point.radius;
		point.along = std::lerp(first.along, second.along, at);
		point.hangs = true;
		stretch(point);
	}
	const float mass = BodyFluidsMotion::Redistribute(firstArea, secondArea, weight);
	const float radiusScale = std::sqrt(mass / std::max(weight, 1e-8f));
	points[a_point].radius = std::sqrt(firstArea);
	points[a_point + 1].radius = std::sqrt(secondArea);
	for (auto& point : thread)
		point.radius *= radiusScale;
	if (fromFirst)
		stretch(points[a_point]);
	else
		points[a_point].torn = true;
	if (!toSecond)
		thread.back().torn = true;
	points.insert(points.begin() + static_cast<std::ptrdiff_t>(a_point) + 1, thread.begin(), thread.end());
}

void BodyFluids::Snap(Strand& a_strand, size_t a_point)
{
	auto& points = a_strand.points;
	points[a_point].torn = true;
	// What it held taut springs back on both sides, as far as the next place it is held at
	auto thread = [&](size_t a_start) { return !points[a_start].torn && (points[a_start].hangs || points[a_start + 1].hangs); };
	for (size_t i = a_point; i-- > 0 && thread(i);) {
		points[i].back = kSnapTime;
		if (!points[i].hangs)
			break;
	}
	for (size_t i = a_point + 1; i + 1 < points.size() && thread(i); ++i) {
		points[i].back = kSnapTime;
		if (!points[i + 1].hangs)
			break;
	}
}

void BodyFluids::Halve(Strand& a_strand, size_t a_point)
{
	auto& points = a_strand.points;
	auto& first = points[a_point];
	const auto& second = points[a_point + 1];
	Point middle;
	middle.serial = ++serial;
	middle.position = (Place(first) + Place(second)) * 0.5f;
	float firstArea = first.radius * first.radius, secondArea = second.radius * second.radius;
	middle.velocity = BodyFluidsMotion::MixedVelocity(Speed(first), firstArea, Speed(second), secondArea);
	middle.radius = std::sqrt(BodyFluidsMotion::Redistribute(firstArea, secondArea, 0.50f * std::min(firstArea, secondArea)));
	first.radius = std::sqrt(firstArea);
	points[a_point + 1].radius = std::sqrt(secondArea);
	middle.along = 0.5f * (first.along + second.along);
	middle.hangs = true;
	middle.hold = first.hold *= 0.5f;
	middle.back = first.back;
	// Not evenly: one half is the weaker
	middle.rest = first.rest * Random(0.42f, 0.58f);
	first.rest -= middle.rest;
	points.insert(points.begin() + static_cast<std::ptrdiff_t>(a_point) + 1, middle);
}

void BodyFluids::Tend(Strand& a_strand, float a_step, bool a_pooled)
{
	auto& points = a_strand.points;
	for (size_t start = 0; start < points.size(); ++start) {
		if (!points[start].hangs)
			continue;
		size_t end = start;
		while (end + 1 < points.size() && !points[end].torn && points[end + 1].hangs)
			++end;
		// Its stretches run from the point it is joined to before it, if any, to the one after; or, last of the
		// strand a pool feeds, to the pool
		const bool pooled = a_pooled && end + 1 == points.size();
		const size_t from = start > 0 && !points[start - 1].torn ? start - 1 : start;
		const size_t to = end + 1 < points.size() && !points[end].torn ? end + 1 : pooled ? end + 1 : end;
		const bool before = from < start && Lies(points[from]), after = pooled || (to > end && Lies(points[to]));
		const bool held = before || after;
		for (size_t i = from; i < to; ++i) {
			auto& point = points[i];
			if (!held) {
				// No skin holds it: it is fluid in flight, as drawn out as a strand that still holds may be
				point.rest = std::max(point.rest, Apart(point, points[i + 1]) / kHangStretch);
			} else if (point.back > 0.0f) {
				point.back -= a_step;
				point.hold *= 1.0f - kSnapRate * a_step;
			} else
				point.hold *= 1.0f + (before && after ? kBridgeCreep : kDangleCreep) * a_step;
		}
		if (!held) {
			for (size_t i = start; i <= end; ++i) {
				points[i].hangs = false;
				points[i].age = 0.0f;
				points[i].sweepStart.reset();
			}
		}
		start = end;
	}
}

void BodyFluids::Detach(Point& a_point)
{
	if (a_point.film)
		if (auto* film = FindFilm(a_point.film))
			LayTrail(*film, a_point);
	a_point.position = Place(a_point) + a_point.normal * (0.1f * a_point.radius);
	a_point.velocity = Speed(a_point);
	a_point.carried = {};
	a_point.carrierAcceleration = {};
	a_point.releaseTime = 0.0f;
	a_point.grip = a_point.dripReserve = 0.0f;
	a_point.film = 0;
	a_point.grounded = false;
	a_point.wearer = 0;
	a_point.bone.reset();
	a_point.body = nullptr;
	a_point.age = 0.0f;
	a_point.spread = 1.0f;
	a_point.spot.reset();
	a_point.sweepStart.reset();
}

void BodyFluids::Drip(Point& a_point)
{
	if (PointCount() + 2 > kMaxPoints)
		return;
	// The drop is a strand of its own: a root on the skin where the point lies, and the drop on a stem under
	// it. It starts as next to nothing and fills from the point, so nothing changes all at once.
	Point root = a_point;
	root.serial = ++serial;
	const float area = a_point.radius * a_point.radius;
	a_point.dripReserve = BodyFluidsMotion::DripReserve(area, a_point.grip);
	const float seedArea = std::min(kStemRadius * kStemRadius, 0.20f * (area - a_point.dripReserve));
	if (seedArea <= 1e-6f)
		return;
	a_point.radius = std::sqrt(area - 2.0f * seedArea);
	root.radius = std::sqrt(seedArea);
	root.rest = kDripStem;
	root.hold = kDripNub;
	root.back = 0.0f;
	root.feeds = 0;
	root.torn = false;
	root.along = 0.0f;
	root.lain = root.trail = root.tail = 0.0f;
	root.trailMass = 0.0f;
	root.releaseTime = 0.0f;
	root.trailUV = root.uv;
	root.spread = 1.0f;

	Point drop;
	drop.serial = ++serial;
	drop.position = Place(a_point) + a_point.normal * kDripNub;
	drop.velocity = Speed(a_point);
	drop.radius = root.radius;
	drop.along = kDripStem;
	drop.hangs = true;
	a_point.feeds = drop.serial;

	auto& strand = strands.emplace_back();
	strand.id = ++serial;
	strand.seed = Random(0.0f, 100.0f);
	strand.points = { root, drop };
}

BodyFluids::Point* BodyFluids::Locate(uint32_t a_serial, std::vector<Point>*& o_points)
{
	for (auto& strand : strands) {
		const auto found = std::ranges::find(strand.points, a_serial, &Point::serial);
		if (found != strand.points.end()) {
			o_points = &strand.points;
			return &*found;
		}
	}
	return nullptr;
}

void BodyFluids::Feed(Point& a_point, float a_step)
{
	std::vector<Point>* points = nullptr;
	auto* drop = Locate(a_point.feeds, points);
	const float spare = a_point.radius * a_point.radius - a_point.dripReserve;
	const auto index = drop ? drop - points->data() : 0;
	// Done once what is left clings, or the drop has fallen, or lain down again
	if (!Lies(a_point) || !drop || !drop->hangs || index == 0 || (*points)[index - 1].torn || spare <= 1e-5f) {
		a_point.feeds = 0;
		return;
	}
	const float dropArea = drop->radius * drop->radius;
	const float capacity = kMaxDripRadius * kMaxDripRadius - dropArea;
	const float rate = kDripFeed / std::clamp(settings.Viscosity, 0.25f, 4.0f);
	const float given = std::min(spare * -std::expm1(-rate * a_step), capacity);
	// A full tip keeps its attachment until the strand lets go.
	if (given <= 0.0f)
		return;
	a_point.radius = std::sqrt(a_point.radius * a_point.radius - given);
	drop->velocity = BodyFluidsMotion::MixedVelocity(drop->velocity, dropArea, Speed(a_point), given);
	drop->radius = std::sqrt(dropArea + given);
	auto& stem = (*points)[index - 1];
	stem.hold = std::max(stem.hold, kDripSag * drop->radius);
}

void BodyFluids::Deposit(Film& a_film, const Point& a_point, float2 a_center, float2 a_axis, float a_radius, float a_stretch, float a_mass)
{
	// Integral of the additive (1 - r²)^1.5 stamp, in square texture units.
	const float skirt = 1.3f * a_radius;
	const float integral = (std::numbers::pi_v<float> / 2.5f) * skirt * skirt * a_stretch;
	const float fallbackArea = 1.0f / (a_point.toTexture * a_point.toTexture);
	const float chartArea = a_point.alongU.Cross(a_point.alongV).Length();
	const float height = a_mass / ((chartArea > 0.1f * fallbackArea ? chartArea : fallbackArea) * integral);
	a_film.pending.push_back({ a_center, a_axis, a_radius, a_stretch, height, 0.0f, 0.0f, false });
	a_film.wet = true;
}

void BodyFluids::LayTrail(Film& a_film, Point& a_point)
{
	if (a_point.trailMass <= 0.0f)
		return;
	const float2 path = a_point.uv - a_point.trailUV;
	const float length = path.Length();
	const float width = std::max(kTrailWidth * a_point.radius * a_point.toTexture, 1.0f / kFilmSize);
	const bool segment = length > 1e-6f;
	const float stretch = segment ? std::max(kTrailStretch, 0.5f * length / width + 0.65f) : 1.0f;
	Deposit(a_film, a_point, a_point.trailUV + path * 0.5f, segment ? path / length : float2(1.0f, 0.0f), width, stretch,
		std::exchange(a_point.trailMass, 0.0f));
	a_point.trail = 0.0f;
	a_point.trailUV = a_point.uv;
}

void BodyFluids::Cross(Point& a_point, Film& a_film, const Landing& a_found, const float3& a_camera, float a_read)
{
	if (auto* previous = FindFilm(a_point.film))
		LayTrail(*previous, a_point);
	a_point.edge = 0.0f;
	a_point.film = a_film.id;
	a_point.uv = { a_found.uv[0], a_found.uv[1] };
	a_point.position = float3(a_found.position) + a_camera;
	ReadSkin(a_point, a_found);
	a_point.normalU = a_point.normalV = {};
	a_point.surveyed = true;
	a_point.placed = a_read;
	a_point.trail = 0.0f;
	a_point.trailUV = a_point.uv;
	a_film.wet = true;
}

void BodyFluids::Lie(Point& a_point, const float3& a_normal)
{
	float3 normal = a_normal;
	if (normal.LengthSquared() < 0.25f)
		return;
	normal.Normalize();
	a_point.velocity = BodyFluidsMotion::Transport(a_point.velocity, a_point.normal, normal);
	a_point.normal = normal;
	a_point.downhill = BodyFluidsMotion::Tangent(float3(0.0f, 0.0f, -1.0f), normal);
	a_point.downhill.Normalize();
}

void BodyFluids::UpdateCarrier(Point& a_point, const float3& a_velocity, float a_delta)
{
	BodyFluidsMotion::TrackCarrier(a_point.carried, a_point.carrierAcceleration, a_velocity, a_delta, kMaxCarry);
}

void BodyFluids::UpdateGround(float a_delta)
{
	const uint32_t place = CurrentPlace();
	std::unordered_map<RE::FormID, RE::NiAVObject*> bodiesNow;
	auto bodyOf = [&](RE::FormID a_actor) {
		const auto [found, added] = bodiesNow.try_emplace(a_actor, nullptr);
		if (added)
			if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_actor))
				found->second = actor->Get3D(false);
		return found->second;
	};
	for (auto& strand : strands) {
		auto& points = strand.points;
		for (size_t i = points.size(); i-- > 0;) {
			auto& point = points[i];
			if (!point.grounded)
				continue;
			// What lies in the world stays in the place it lies in
			if (!point.wearer) {
				if (place && point.place != place) {
					if (i > 0)
						points[i - 1].torn = true;
					points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
				}
				continue;
			}
			// What lies on what a character wears goes with the bone it lies by, while the character is there
			if (!point.bone || !point.body || bodyOf(point.wearer) != point.body) {
				Detach(point);
				continue;
			}
			const auto& world = point.bone->world;
			const float3 now = ToFloat3(world * point.local);
			if (a_delta > 0.0f)
				UpdateCarrier(point, (now - point.position) / a_delta, a_delta);
			point.position = now;
			point.placed = clock;
			Lie(point, ToFloat3(world.rotate * point.localNormal));
		}
	}
}

void BodyFluids::ReadProbe(Point& a_point, const Landing& a_found)
{
	if (!a_point.grounded || a_point.hangs)
		return;
	if (!(a_found.ground & kGroundMet)) {
		// In sight and nothing there: what it lay on has gone
		if (a_found.ground & kGroundClear)
			Detach(a_point);
		return;
	}
	// How far under where it lies the surface was found, along its normal, and which way that surface faces now
	const float under = a_found.groundTime / kLandHorizon * (kProbeLift + kProbeDepth) - kProbeLift;
	if (std::abs(under) > kProbeGone) {
		Detach(a_point);
		return;
	}
	const float3 normal(a_found.groundNormal);
	if (a_point.wearer && a_point.bone) {
		const auto& world = a_point.bone->world;
		a_point.local = world.Invert() * (world * a_point.local - RE::NiPoint3(a_point.normal.x, a_point.normal.y, a_point.normal.z) * under);
		a_point.localNormal = world.rotate.Transpose() * RE::NiPoint3(normal.x, normal.y, normal.z);
	} else
		a_point.position -= a_point.normal * under;
	Lie(a_point, normal);
}

void BodyFluids::Creep(Point& a_point, float a_step)
{
	if (a_point.edge > 0.0f) {
		a_point.edge += a_step;
		if (a_point.edge > kEdgeWait) {
			a_point.edge = 0.0f;
			Detach(a_point);
		}
		return;
	}

	a_point.lain += a_step;
	a_point.spread = 1.0f + (kMaxSpread - 1.0f) * (1.0f - std::exp(-a_point.lain / kSpreadTime));
	if (!a_point.surveyed)
		return;

	const float adhesion = std::clamp(a_point.film ? settings.SkinAdhesion : settings.SurfaceAdhesion, 0.25f, 4.0f) * (a_point.wearer ? 1.6f : 1.0f);
	const BodyFluidsMotion::Contact material{ std::clamp(settings.Viscosity, 0.25f, 4.0f), adhesion,
		a_point.film ? 0.08f : a_point.wearer ? 0.35f : 0.16f };
	const float3 normalChange = a_point.normalU * a_point.slide.x + a_point.normalV * a_point.slide.y;
	const float3 force = BodyFluidsMotion::CurvedForce(float3(0.0f, 0.0f, -kGravity) - a_point.carrierAcceleration,
		a_point.normal, a_point.velocity, normalChange);
	a_point.carrierAcceleration *= std::exp(-8.0f * a_step);
	const float height = a_point.radius / a_point.spread;
	a_point.grip = BodyFluidsMotion::Grip(a_point.grip, a_point.velocity.Length(), height, a_step);
	const float outward = a_point.feeds ? 0.0f : force.Dot(a_point.normal);
	a_point.releaseTime = BodyFluidsMotion::PeelDose(a_point.releaseTime, outward, a_point.radius, a_point.spread, adhesion, a_point.grip, a_step);
	a_point.velocity = BodyFluidsMotion::SurfaceVelocity(a_point.velocity, a_point.normal, force, height, material, a_point.grip, a_step);
	const float speed = a_point.velocity.Length();
	a_point.tail += (std::min(kTailTime * speed, kMaxTail) - a_point.tail) * std::min(a_step / kTailLag, 1.0f);

	const float3 displacement = a_point.velocity * a_step;
	a_point.position += displacement;
	if (a_point.wearer && a_point.bone)
		a_point.local = a_point.bone->world.Invert() * RE::NiPoint3(a_point.position.x, a_point.position.y, a_point.position.z);
	if (!a_point.film)
		return;
	a_point.slide = BodyFluidsMotion::TextureVelocity(a_point.velocity, a_point.alongU, a_point.alongV);
	a_point.uv += a_point.slide * a_step;
	const float moved = speed * a_step;
	const float area = a_point.radius * a_point.radius;
	a_point.radius *= std::exp(-moved / kRunLength);
	a_point.trailMass += area - a_point.radius * a_point.radius;
	a_point.trail += moved;
	if (a_point.trail > kTrailWidth * a_point.radius)
		if (auto* film = FindFilm(a_point.film))
			LayTrail(*film, a_point);
}

bool BodyFluids::MergeAdjacent(Point& a_first, const Point& a_second)
{
	if (a_first.torn || !Joined(a_first, a_second) || !a_first.surveyed || !a_second.surveyed || a_first.feeds || a_second.feeds ||
		a_first.edge > 0.0f || a_second.edge > 0.0f || std::min(a_first.lain, a_second.lain) < 0.12f ||
		a_first.normal.Dot(a_second.normal) < 0.85f || (a_first.velocity - a_second.velocity).LengthSquared() > 0.25f)
		return false;
	const float distance = Apart(a_first, a_second);
	const float first = a_first.radius * a_first.radius, second = a_second.radius * a_second.radius;
	if (!BodyFluidsMotion::ContactOverlap(distance, a_first.radius, a_second.radius) || first + second > kMaxRadius * kMaxRadius || first + second < 1e-8f)
		return false;
	const float weight = second / (first + second);
	a_first.velocity = BodyFluidsMotion::Tangent(BodyFluidsMotion::MixedVelocity(a_first.velocity, first, a_second.velocity, second), a_first.normal);
	a_first.carried = BodyFluidsMotion::MixedVelocity(a_first.carried, first, a_second.carried, second);
	a_first.grip = std::lerp(a_first.grip, a_second.grip, weight);
	a_first.carrierAcceleration = BodyFluidsMotion::MixedVelocity(a_first.carrierAcceleration, first, a_second.carrierAcceleration, second);
	a_first.uv += (a_second.uv - a_first.uv) * weight;
	a_first.position += (a_second.position - a_first.position) * weight;
	a_first.radius = std::sqrt(first + second);
	a_first.trailMass += a_second.trailMass;
	a_first.rest = a_second.rest > 0.0f ? a_second.rest + distance * (1.0f - weight) : 0.0f;
	a_first.torn = a_second.torn;
	return true;
}

void BodyFluids::Step(float a_step, float a_frameShare)
{
	clock += a_step;
	for (auto& emitter : emitters)
		if (emitter.tipKnown)
			Emit(emitter, a_step, a_frameShare);
	for (auto& strand : strands)
		for (auto& point : strand.points)
			if (point.feeds)
				Feed(point, a_step);

	const float viscosity = std::clamp(settings.Viscosity, 0.25f, 4.0f);
	const float cohesion = std::clamp(settings.Cohesion, 0.25f, 4.0f);
	std::vector<uint32_t> drips;
	for (auto& strand : strands) {
		auto& points = strand.points;
		for (size_t i = 0; i + 1 < points.size(); ++i) {
			auto& here = points[i];
			auto& next = points[i + 1];
			if (here.torn || !Joined(here, next) || here.normal.Dot(next.normal) < 0.85f)
				continue;
			BodyFluidsMotion::ExchangeViscosity(here.velocity, here.radius * here.radius, next.velocity, next.radius * next.radius, kViscousRate * viscosity, a_step);
		}

		// What is in the air moves on, and a thread pulls where it is drawn taut; whatever it lies on holds what
		// lies there, and a pool what oozes out of it, as one more particle that stays where it is put
		const auto* pool = Pool(strand);
		particleScratch.resize(points.size());
		linkScratch.clear();
		for (size_t i = 0; i < points.size(); ++i) {
			const auto& point = points[i];
			particleScratch[i] = { Place(point), Lies(point) ? 0.0f : 1.0f / std::max(point.radius * point.radius, 1e-4f), Speed(point), point.hangs ? kThreadDrag : kDrag };
			if (i + 1 < points.size() && !point.torn && (point.hangs || points[i + 1].hangs))
				linkScratch.push_back({ static_cast<uint32_t>(i), static_cast<uint32_t>(i + 1), point.hold, kThreadStiff });
		}
		if (pool && !points.empty() && points.back().hangs) {
			particleScratch.push_back({ pool->tip, 0.0f, pool->tipVelocity, 0.0f });
			linkScratch.push_back({ static_cast<uint32_t>(points.size() - 1), static_cast<uint32_t>(points.size()), points.back().hold, kThreadStiff });
		}
		const auto hangingLinks = linkScratch.size();
		if (strand.jet) {
			for (size_t i = 0; i + 1 < points.size(); ++i) {
				const auto& start = points[i];
				const auto& end = points[i + 1];
				if (start.torn || start.rest <= 0.0f || start.hangs || end.hangs || Lies(start) || Lies(end) || start.spot || end.spot)
					continue;
				const float gap = float3::Distance(start.position, end.position);
				if (gap < Reach(start, end))
					linkScratch.push_back({ static_cast<uint32_t>(i), static_cast<uint32_t>(i + 1), kCapillaryLength * start.rest, 0.0f });
			}
		}
		int substeps = 1;
		for (const auto& link : linkScratch) {
			const auto& first = particleScratch[link.first];
			const auto& second = particleScratch[link.second];
			const float travel = (second.velocity - first.velocity).Length() * a_step;
			substeps = std::max(substeps, BodyFluidsMotion::RequiredSubsteps(travel, link.length, kMinRest));
		}
		const float interval = a_step / static_cast<float>(substeps);
		for (size_t i = 0; i < linkScratch.size(); ++i) {
			const float rate = i < hangingLinks ? 2.5f * kCohesiveRate : kCohesiveRate;
			linkScratch[i].stiffness = BodyFluidsMotion::ConstraintStiffness(rate * cohesion, interval, kThreadPasses);
		}
		for (int tick = 0; tick < substeps; ++tick) {
			for (size_t i = 0; i + 1 < points.size(); ++i) {
				const auto& first = points[i];
				const auto& second = points[i + 1];
				if (!first.torn && !Lies(first) && !Lies(second))
					BodyFluidsMotion::ExchangeViscosity(particleScratch[i].velocity, first.radius * first.radius,
						particleScratch[i + 1].velocity, second.radius * second.radius, kViscousRate * viscosity, interval);
			}
			Particles::Integrate(particleScratch, { 0.0f, 0.0f, -kGravity }, interval);
			Particles::Tauten(particleScratch, linkScratch, interval, kThreadPasses);
		}
		const auto hanging = std::span(linkScratch).first(hangingLinks);
		// Skin a thread hangs from is only found every few frames, and moves on in jumps: a pull is not let
		// fling it faster than it can swing
		for (const auto& link : hanging) {
			for (const auto end : { link.first, link.second }) {
				auto& velocity = particleScratch[end].velocity;
				if (const float speed = velocity.Length(); end < points.size() && points[end].hangs && speed > kMaxThreadSpeed)
					velocity *= kMaxThreadSpeed / speed;
			}
		}
		// Drawn out further than it gives, a thread is longer for good
		for (const auto& link : hanging)
			points[link.first].hold = std::max(link.length, float3::Distance(particleScratch[link.first].position, particleScratch[link.second].position) / kThreadYield);

		for (size_t i = 0; i < points.size(); ++i) {
			auto& point = points[i];
			if (Lies(point)) {
				Creep(point, a_step);
				const bool anchors = (i > 0 && !points[i - 1].torn && points[i - 1].hangs) ||
					(i + 1 < points.size() && !point.torn && points[i + 1].hangs);
				if (point.releaseTime >= BodyFluidsMotion::ReleaseDose && !point.feeds && !anchors) {
					drips.push_back(point.serial);
					point.releaseTime = 0.0f;
				}
				continue;
			}
			if (!point.hangs && !point.sweepStart) {
				point.sweepStart = point.position;
				point.sweepTime = clock - a_step;
			}
			const float3 before = point.position;
			point.position = particleScratch[i].position;
			point.velocity = particleScratch[i].velocity;
			point.age += a_step;
			if (!point.spot || clock < point.spot->time)
				continue;
			// A projected hit can cease to be valid after a linked strand changes direction.
			const bool pathNear = BodyFluidsMotion::SegmentNear(before, point.position, point.spot->position, kLandRadius + 0.5f * point.radius) ||
				(point.sweepStart && BodyFluidsMotion::SegmentNear(*point.sweepStart, point.position, point.spot->position, kLandRadius));
			const bool arrived = point.hangs ? point.age > kHangSettle && float3::Distance(point.position, point.spot->position) < kThreadLand :
				point.spot->swept || pathNear;
			if (arrived)
				Land(points, i);
			else if (point.hangs || clock - point.spot->time > 2.0f * a_step)
				point.spot.reset();
		}

		for (size_t i = 0; i + 1 < points.size(); ++i) {
			auto& point = points[i];
			auto& next = points[i + 1];
			if (!point.torn && point.surveyed && next.surveyed && Joined(point, next)) {
				const float2 uvOffset = next.uv - point.uv;
				const float3 separation = point.alongU * uvOffset.x + point.alongV * uvOffset.y;
				const float capillary = 0.024f * cohesion * (1.0f / std::max(point.radius, kSpentRadius) - 1.0f / std::max(next.radius, kSpentRadius));
				const float drop = capillary - separation.z;
				auto& from = drop > 0.0f ? point : next;
				auto& to = drop > 0.0f ? next : point;
				const float fromArea = from.radius * from.radius;
				const float toArea = to.radius * to.radius;
				const float rate = (strand.jet ? kJetDrainRate : kDrainRate) / viscosity;
				const float flow = BodyFluidsMotion::SurfaceFlow(std::abs(drop), std::max(separation.Length(), kMinRest), from.radius / from.spread,
					std::clamp(settings.SkinAdhesion, 0.25f, 4.0f), from.grip);
				const float given = std::min((-std::expm1(-rate * flow * a_step)) * fromArea,
					std::max(kMaxRadius * kMaxRadius - toArea, 0.0f));
				to.velocity = BodyFluidsMotion::Tangent(BodyFluidsMotion::MixedVelocity(to.velocity, toArea, from.velocity, given), to.normal);
				to.radius = std::sqrt(toArea + given);
				from.radius = std::sqrt(from.radius * from.radius - given);
			}
		}
		for (size_t i = points.size(); i-- > 1;) {
			if (!MergeAdjacent(points[i - 1], points[i]))
				continue;
			points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
		}

		// From the last back: what is done here may add points, and they come after the one it is done at
		for (size_t i = points.size(); i-- > 1;) {
			const auto& point = points[i - 1];
			const auto& next = points[i];
			if (point.torn || point.rest <= 0.0f)
				continue;
			if (point.hangs || next.hangs) {
				// A thread parts where it has drawn out too thin, or its ends have come too far apart to be
				// one. Grown long, it has one more point.
				if (point.hold > kTearStretch * point.rest || float3::Distance(point.position, next.position) > kMaxThread)
					Snap(strand, i - 1);
				else if (point.hold > 1.5f * kThreadSpacing && PointCount() < kMaxPoints)
					Halve(strand, i - 1);
				continue;
			}
			// Two points on skin the texture cannot measure between are as far apart as it seems only where
			// both were found at once, or one has only now landed: the body moves between one reading and the next
			const bool told = !point.film || !next.film || Joined(point, next) || point.placed == next.placed || point.placed == clock || next.placed == clock;
			if (told && Apart(point, next) > Reach(point, next))
				Part(strand, i - 1);
		}
		Tend(strand, a_step, pool != nullptr);

		// Gone: in the air, what has flown too long to land; lying somewhere, what has given all it held to a
		// neighbour or left it behind as it ran
		const bool fed = std::ranges::find(emitters, strand.id, &Emitter::strand) != emitters.end();
		for (size_t i = points.size(); i-- > 0;) {
			const bool baked = BakeFilm(strand, i, fed);
			if (!baked && (Lies(points[i]) ? points[i].radius >= kSpentRadius : points[i].hangs || points[i].age <= kFlightTime))
				continue;
			if (!baked && points[i].film) {
				auto& point = points[i];
				point.trailMass += point.radius * point.radius;
				if (auto* film = FindFilm(point.film))
					LayTrail(*film, point);
			}
			if (i > 0)
				points[i - 1].torn = true;
			missed += !Lies(points[i]);
			points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
		}
	}
	for (const auto dripping : drips) {
		std::vector<Point>* points = nullptr;
		if (auto* point = Locate(dripping, points); point && Lies(*point) && !point->feeds)
			Drip(*point);
	}
	std::erase_if(strands, [&](const Strand& a_strand) {
		return a_strand.points.empty() && std::ranges::find(emitters, a_strand.id, &Emitter::strand) == emitters.end();
	});
}

void BodyFluids::CastFlights()
{
	flightScratch.assign(kMaxFlights, {});
	Cast sent;
	sent.clock = clock;
	sent.camera = camera;
	float3 boundsMin(FLT_MAX), boundsMax(-FLT_MAX);
	// Of the points on skin, those are asked about, in turn, that may still move, or whose place tells how far
	// the strand is drawn out to a neighbour the texture cannot measure to
	std::vector<const Point*> lying;
	std::vector<const Point*> grounded;
	std::vector<Point*> swept;
	auto texel = [](float2 a_uv) {
		auto along = [](float a_coordinate) { return static_cast<uint32_t>(std::clamp(a_coordinate, 0.0f, 0.9999f) * kAtlasSize); };
		return along(a_uv.y) * kAtlasSize + along(a_uv.x);
	};
	auto extend = [&](const float3& a_start, const float3& a_velocity, float a_fall, float a_rewind = 0.0f) {
		const float ahead = kLandHorizon - a_rewind;
		for (const float time : { 0.0f, std::clamp(a_velocity.z / kGravity, 0.0f, ahead), ahead }) {
			float3 at = a_start + a_velocity * time;
			at.z -= 0.5f * kGravity * a_fall * time * time;
			boundsMin = float3::Min(boundsMin, at);
			boundsMax = float3::Max(boundsMax, at);
		}
	};
	for (auto& strand : strands) {
		auto& points = strand.points;
		for (size_t i = 0; i < points.size(); ++i) {
			auto& point = points[i];
			const bool atEdge = point.film && point.edge > 0.0f;
			if (point.film && !atEdge) {
				const bool measured = (i > 0 && !points[i - 1].torn && !Joined(points[i - 1], point)) || (i + 1 < points.size() && !point.torn && !Joined(point, points[i + 1]));
				if (!point.surveyed || point.radius >= kSpentRadius || measured)
					lying.push_back(&point);
				continue;
			}
			if (point.grounded) {
				grounded.push_back(&point);
				continue;
			}
			if (sent.serials.size() >= kMaxFlights)
				continue;

			float fall = 0.0f, back = 0.0f;
			float3 start, velocity;
			auto& flight = flightScratch[sent.serials.size()];
			if (atEdge) {
				// The skin beyond the edge is looked for straight in from above it, a little way on from where
				// the point ran off, and not on the skin it left
				start = Place(point) + point.downhill * kEdgeAhead + point.normal * kEdgeLift - camera;
				velocity = point.normal * (-(kEdgeLift + kEdgeDepth) / kLandHorizon);
				flight.radius = kEdgeRadius;
				if (const auto* left = FindFilm(point.film)) {
					flight.avoid = (static_cast<uint32_t>(left - films.data()) << 20) | texel(point.uv);
					flight.avoidTexels = kEdgeAvoid * point.toTexture * kAtlasSize;
				}
			} else {
				// Sweep the actual movement since submission before predicting the next part of the flight.
				fall = point.hangs ? 0.0f : 1.0f;
				start = point.position - camera;
				velocity = point.velocity;
				velocity.z -= point.hangs ? kHangFall : 0.0f;
				if (!point.hangs && point.sweepStart) {
					back = std::clamp(clock - point.sweepTime, 0.0f, 0.5f * kLandHorizon);
					flight.rewind = back;
					flight.previous = *point.sweepStart - camera;
					boundsMin = float3::Min(boundsMin, flight.previous);
					boundsMax = float3::Max(boundsMax, flight.previous);
					swept.push_back(&point);
				}
			}
			flight.position = start;
			flight.fall = fall;
			flight.velocity = velocity;
			sent.serials.push_back(point.serial);
			sent.rewinds.push_back(back);
			sent.probes.push_back(false);
			extend(start, velocity, fall, back);
		}
	}

	// Where a body holds what went in, and where that went in is not known from its bones, the skin the shaft goes
	// in by is looked for along the shaft
	for (const auto& load : loads) {
		if (load.Found() || load.searches >= kOpeningSearches || sent.serials.size() >= kMaxFlights)
			continue;
		const auto tip = FindTip(RE::TESForm::LookupByID<RE::Actor>(load.emitter));
		if (!tip)
			continue;
		auto& flight = flightScratch[sent.serials.size()];
		flight.position = tip->position - tip->direction * kShaftReach - camera;
		flight.fall = 0.0f;
		flight.velocity = tip->direction * (kShaftReach / kLandHorizon);
		flight.radius = kOpeningRadius;
		flight.facing = kOpeningFacing;
		flight.skip = UINT32_MAX;
		for (size_t i = 0; i < films.size(); ++i)
			if (films[i].actor == load.receiver && films[i].part != kHands)
				flight.skip &= ~(1u << i);
		sent.openings.emplace_back(sent.serials.size(), load.receiver, load.emitter, tip->position - tip->direction * kShaftReach, tip->direction);
		sent.serials.push_back(0);
		sent.rewinds.push_back(0.0f);
		sent.probes.push_back(false);
		extend(flight.position, flight.velocity, 0.0f);
	}

	// Points lying on anything but skin are looked at, in turn, straight in from just above where they lie
	auto* groundCS = settings.LandAnywhere ? GroundShader() : nullptr;
	auto* depth = groundCS ? Util::GetCurrentSceneDepthSRV(false) : nullptr;
	if (depth && !grounded.empty()) {
		size_t looked = 0;
		for (; looked < grounded.size() && looked < kMaxProbes && sent.serials.size() < kMaxFlights; ++looked) {
			const auto& point = *grounded[(probeTurn + looked) % grounded.size()];
			auto& flight = flightScratch[sent.serials.size()];
			flight.position = Place(point) + point.normal * kProbeLift - camera;
			flight.velocity = point.normal * (-(kProbeLift + kProbeDepth) / kLandHorizon);
			flight.skip = UINT32_MAX;
			sent.serials.push_back(point.serial);
			sent.rewinds.push_back(0.0f);
			sent.probes.push_back(true);
		}
		probeTurn += looked;
	}
	if (sent.serials.empty() && lying.empty())
		return;

	// Films are numbered as they stand now; which film each number was is kept with the cast
	std::vector<std::pair<Film*, LandBufferData>> targets;
	const float3 padding(sent.openings.empty() ? kLandRadius : kOpeningRadius);
	for (size_t i = 0; i < films.size(); ++i) {
		auto& film = films[i];
		sent.films.push_back(film.id);
		sent.cameras.push_back(film.atlasCamera);
		if (!film.Shown())
			continue;
		const float3 shift = camera - film.atlasCamera;
		targets.emplace_back(&film, LandBufferData{ boundsMin + shift - padding, 0, boundsMax + shift + padding, kLandHorizon,
										 { 0.0f, 0.0f, -kGravity }, kLandRadius, shift, static_cast<uint>(i),
										 film.previousAtlasCamera - film.atlasCamera, film.atlasInterval });
	}

	auto* landCS = LandShader();
	auto* probeCS = ProbeShader();
	const bool skin = landCS && probeCS && !targets.empty();
	const bool ground = depth && !sent.serials.empty();
	if (!skin && !ground)
		return;

	// A survey is a landing whose place is already known: only the skin there is read
	std::vector<Landing> asked;
	for (size_t i = 0; skin && i < lying.size() && asked.size() < kMaxSurveys; ++i) {
		const auto& point = *lying[(surveyTurn + i) % lying.size()];
		const auto* film = FindFilm(point.film);
		if (!film)
			continue;
		auto& record = asked.emplace_back();
		std::memset(&record, 0xFF, sizeof(record));
		record.entry = (static_cast<uint32_t>(film - films.data()) << 20) | texel(point.uv);
		record.uv[0] = point.uv.x;
		record.uv[1] = point.uv.y;
		sent.surveys.push_back(point.serial);
	}
	surveyTurn += asked.size();

	auto* device = globals::d3d::device;
	if (!landingsReadback) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(Landing) * (kMaxFlights + kMaxSurveys);
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = desc.ByteWidth / 4;
		uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		D3D11_BUFFER_DESC readbackDesc = desc;
		readbackDesc.BindFlags = 0;
		readbackDesc.MiscFlags = 0;
		readbackDesc.Usage = D3D11_USAGE_STAGING;
		readbackDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(device->CreateBuffer(&desc, nullptr, landings.put())) ||
			FAILED(device->CreateUnorderedAccessView(landings.get(), &uavDesc, landingsView.put())) ||
			FAILED(device->CreateBuffer(&readbackDesc, nullptr, landingsReadback.put()))) {
			landings = nullptr;
			landingsView = nullptr;
			landingsReadback = nullptr;
			return;
		}
		Util::SetResourceName(landings.get(), "BodyFluids::Landings");
		Util::SetResourceName(landingsView.get(), "BodyFluids::Landings UAV");
		Util::SetResourceName(landingsReadback.get(), "BodyFluids::Landings Readback");
	}
	if (!flightBuffer) {
		flightBuffer = std::make_unique<StructuredBuffer>(StructuredBufferDesc<Flight>(kMaxFlights, true), kMaxFlights, "BodyFluids::Flights");
		flightBuffer->CreateSRV();
	}
	if (!landBuffer)
		landBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LandBufferData>(), "BodyFluids::Land");
	if (!groundBuffer)
		groundBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GroundBufferData>(), "BodyFluids::Ground");
	flightBuffer->Update(flightScratch.data(), sizeof(Flight) * kMaxFlights);

	// Flights take the first records and surveys the ones after them
	auto* context = globals::d3d::context;
	const UINT nowhere[4]{ kNowhere, kNowhere, kNowhere, kNowhere };
	context->ClearUnorderedAccessViewUint(landingsView.get(), nowhere);
	const auto flights = static_cast<UINT>(sent.serials.size());
	const auto surveys = static_cast<UINT>(asked.size());
	if (surveys) {
		const D3D11_BOX box{ kMaxFlights * static_cast<UINT>(sizeof(Landing)), 0, 0, (kMaxFlights + surveys) * static_cast<UINT>(sizeof(Landing)), 1, 1 };
		context->UpdateSubresource(landings.get(), 0, &box, asked.data(), 0, 0);
	}
	const UINT records = surveys ? kMaxFlights + surveys : flights;

	ID3D11UnorderedAccessView* view = landingsView.get();
	ID3D11Buffer* buffers[2]{ landBuffer->CB(), groundBuffer->CB() };
	ID3D11ShaderResourceView* flown = flightBuffer->SRV();
	context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	context->CSSetConstantBuffers(0, 2, buffers);
	context->CSSetShaderResources(1, 1, &flown);
	// Every body is searched before any landing is read: a flight lands on whichever it meets first
	for (auto* shader : { landCS, probeCS }) {
		const bool searching = shader == landCS;
		if (!skin || (searching && !flights))
			continue;
		const FluidGpuPass timing(searching ? "BodyFluids::LandingAtlas" : "BodyFluids::LandingProbe");
		context->CSSetShader(shader, nullptr, 0);
		for (auto [film, data] : targets) {
			data.Count = searching ? flights : records;
			landBuffer->Update(data);
			ID3D11ShaderResourceView* atlas = film->atlas->srv.get();
			context->CSSetShaderResources(0, 1, &atlas);
			if (!searching) {
				ID3D11ShaderResourceView* previous = film->atlasPrevious ? film->atlasPrevious->srv.get() : nullptr;
				context->CSSetShaderResources(4, 1, &previous);
			}
			if (searching)
				context->Dispatch(kAtlasSize / 8, kAtlasSize / 8, 1);
			else
				context->Dispatch((records + 63) / 64, 1, 1);
		}
	}

	// And everything else, in the frame's depth: whose pixel it meets is in the mask the last frame drew
	if (ground) {
		const FluidGpuPass timing("BodyFluids::GroundSweep");
		const auto& frameBuffer = globals::game::frameBufferCached;
		const auto& resolution = frameBuffer.GetDynamicResolutionParams1();
		const auto* graphics = globals::game::graphicsState;
		GroundBufferData data{ frameBuffer.GetCameraViewProj(), frameBuffer.GetCameraViewProjInverse(),
			{ resolution.x * static_cast<float>(graphics->screenWidth), resolution.y * static_cast<float>(graphics->screenHeight) }, flights, kLandHorizon,
			{ 0.0f, 0.0f, -kGravity }, kGroundThickness };
		groundBuffer->Update(data);
		ID3D11ShaderResourceView* screen[2]{ depth, owners && !ownerActors.empty() ? owners->srv.get() : nullptr };
		context->CSSetShaderResources(2, 2, screen);
		context->CSSetShader(groundCS, nullptr, 0);
		context->Dispatch((flights + 63) / 64, 1, 1);
		if (screen[1])
			sent.owners = ownerActors;
	}

	ID3D11ShaderResourceView* none[5]{};
	ID3D11Buffer* noBuffers[2]{};
	view = nullptr;
	context->CSSetShaderResources(0, 5, none);
	context->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
	context->CSSetConstantBuffers(0, 2, noBuffers);
	context->CSSetShader(nullptr, nullptr, 0);
	context->CopyResource(landingsReadback.get(), landings.get());
	cast = std::move(sent);
	for (auto* point : swept) {
		point->sweepStart = point->position;
		point->sweepTime = clock;
	}
}

float BodyFluids::ToTexture(const Landing& a_found)
{
	// From how position changes across the texture
	const float unitsPerTexture = std::sqrt(float3(a_found.alongU).Length() * float3(a_found.alongV).Length());
	return unitsPerTexture > 1.0f ? 1.0f / unitsPerTexture : 1.0f / kUnitsPerTexture;
}

void BodyFluids::ReadSkin(Point& a_point, const Landing& a_found)
{
	Lie(a_point, float3(a_found.normal));
	a_point.alongU = float3(a_found.alongU);
	a_point.alongV = float3(a_found.alongV);
	a_point.slide = BodyFluidsMotion::TextureVelocity(a_point.velocity, a_point.alongU, a_point.alongV);
	a_point.toTexture = ToTexture(a_found);
}

void BodyFluids::ReadLandings()
{
	auto* context = globals::d3d::context;
	D3D11_MAPPED_SUBRESOURCE mapped{};
	const HRESULT result = context->Map(landingsReadback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
	if (result == DXGI_ERROR_WAS_STILL_DRAWING)
		return;
	const Cast sent = std::move(*cast);
	cast.reset();
	if (FAILED(result)) {
		logger::warn("[Body Fluids] The landings could not be read ({:#x})", static_cast<uint32_t>(result));
		return;
	}
	std::vector<Landing> records(kMaxFlights + sent.surveys.size());
	std::memcpy(records.data(), mapped.pData, sizeof(Landing) * records.size());
	context->Unmap(landingsReadback.get(), 0);

	auto time = [](uint32_t a_key) { return static_cast<float>(a_key >> 24) / kLandTimeSteps * kLandHorizon; };
	auto film = [](uint32_t a_key) { return static_cast<size_t>((a_key >> 20) & 15); };
	// What else the path meets: on the character whose pixel it is, if any
	auto ground = [&](const Landing& a_record, float a_rewind) -> std::optional<Spot> {
		if (a_record.ground != kGroundMet || !std::isfinite(a_record.groundTime))
			return std::nullopt;
		Spot spot{ sent.clock - a_rewind + a_record.groundTime, 0, {}, 0.0f, float3(a_record.groundPosition) + sent.camera, float3(a_record.groundNormal) };
		spot.swept = a_rewind > 0.0f && a_record.groundTime <= a_rewind;
		if (a_record.owner > 0 && a_record.owner <= sent.owners.size())
			spot.wearer = sent.owners[a_record.owner - 1];
		return spot;
	};

	for (size_t slot = 0; slot < sent.serials.size(); ++slot) {
		const auto& record = records[slot];
		std::vector<Point>* points = nullptr;
		auto* point = Locate(sent.serials[slot], points);
		if (!point)
			continue;
		if (sent.probes[slot]) {
			ReadProbe(*point, record);
			continue;
		}
		if (point->film) {
			// Cast from skin was only a point at the edge of it: it goes on where the skin beyond was found, or
			// failing that on whatever else is there
			if (point->edge <= 0.0f)
				continue;
			auto* beyond = record.entry != kNowhere && film(record.entry) < sent.films.size() ? FindFilm(sent.films[film(record.entry)]) : nullptr;
			if (beyond && float3(record.normal).LengthSquared() >= 0.25f)
				Cross(*point, *beyond, record, sent.cameras[film(record.entry)], sent.clock);
			else if (auto other = ground(record, 0.0f)) {
				point->spot = other;
				Land(*points, static_cast<size_t>(point - points->data()));
			}
			continue;
		}
		if (point->grounded)
			continue;

		const float start = sent.clock - sent.rewinds[slot];
		auto other = ground(record, sent.rewinds[slot]);
		// Fluid that comes out through skin before it goes in through any began inside that body, which holds
		// it. A thread only hangs through it.
		if (!point->hangs && record.exit != kNowhere && (record.entry == kNowhere || time(record.exit) < time(record.entry)) &&
			(!other || start + time(record.exit) <= other->time)) {
			const auto* inside = film(record.exit) < sent.films.size() ? FindFilm(sent.films[film(record.exit)]) : nullptr;
			const auto strand = std::ranges::find_if(strands, [&](const Strand& a_strand) { return &a_strand.points == points; });
			if (inside && strand != strands.end())
				Hold(strand->emitter, inside->actor, point->radius * point->radius);
			const auto index = point - points->data();
			if (index > 0)
				(*points)[index - 1].torn = true;
			points->erase(points->begin() + index);
			++absorbed;
			continue;
		}

		point->spot.reset();
		if (record.entry != kNowhere && film(record.entry) < sent.films.size()) {
			point->spot = Spot{ start + time(record.entry), sent.films[film(record.entry)], { record.uv[0], record.uv[1] }, ToTexture(record),
				float3(record.position) + sent.cameras[film(record.entry)], float3(record.normal) };
			point->spot->swept = sent.rewinds[slot] > 0.0f && time(record.entry) <= sent.rewinds[slot];
		}
		// Whichever it meets first. Skin met about when the frame's surface is, is that surface.
		if (other) {
			const float margin = kSameSurface / std::max(point->velocity.Length(), 1.0f);
			if (!point->spot || other->time + margin < point->spot->time)
				point->spot = other;
		}
	}

	for (const auto& [slot, receiver, emitter, start, direction] : sent.openings) {
		const auto load = std::ranges::find_if(loads, [&](const Load& a_load) { return a_load.receiver == receiver && a_load.emitter == emitter && !a_load.Found(); });
		if (load == loads.end())
			continue;
		++load->searches;
		const auto& record = records[slot];
		auto* skin = record.entry != kNowhere && film(record.entry) < sent.films.size() ? FindFilm(sent.films[film(record.entry)]) : nullptr;
		if (!skin || skin->actor != receiver || float3(record.normal).LengthSquared() < 0.25f)
			continue;
		// The skin found is the rim; the opening's middle is on the shaft's line, level with it
		const float3 at = float3(record.position) + sent.cameras[film(record.entry)];
		const float3 middle = start + direction * (at - start).Dot(direction);
		const float rim = static_cast<float>(record.entry >> 24) / kLandTimeSteps * kOpeningRadius;
		auto* actor = RE::TESForm::LookupByID<RE::Actor>(receiver);
		for (int i = 0; i < static_cast<int>(std::size(kOrifices)); ++i) {
			if (const auto orifice = FindOrifice(actor, i); orifice && float3::Distance(orifice->first, middle) < kOrificeReach) {
				load->orifice = i;
				logger::info("[Body Fluids] {:08X} went into {:08X}'s {}, its rim {:.2f} from the shaft", emitter, receiver, kOrifices[i].name, rim);
				break;
			}
		}
		if (load->orifice >= 0)
			continue;
		// Otherwise kept in the space of the nearest bone it moves with
		RE::NiAVObject* nearest = nullptr;
		for (const auto* name : kOpeningBones) {
			auto* bone = FindBone(actor, name);
			if (bone && (!nearest || float3::Distance(ToFloat3(bone->world.translate), middle) < float3::Distance(ToFloat3(nearest->world.translate), middle))) {
				nearest = bone;
				load->bone = name;
			}
		}
		if (!nearest)
			continue;
		load->opening = Spot{ sent.clock, skin->id, { record.uv[0], record.uv[1] }, ToTexture(record), at };
		load->local = nearest->world.Invert() * RE::NiPoint3(middle.x, middle.y, middle.z);
		load->outward = nearest->world.rotate.Transpose() * RE::NiPoint3(-direction.x, -direction.y, -direction.z);
		logger::info("[Body Fluids] {:08X} went into {:08X} by its {}, its rim {:.2f} from the shaft, at ({:.1f}, {:.1f}, {:.1f}) from its {}", emitter, receiver,
			SkinSurfaces::PartNames()[skin->part], rim, load->local.x, load->local.y, load->local.z, load->bone);
	}

	for (size_t slot = 0; slot < sent.surveys.size(); ++slot) {
		const auto& record = records[kMaxFlights + slot];
		std::vector<Point>* points = nullptr;
		auto* point = Locate(sent.surveys[slot], points);
		// Not read where that body's atlas was not at hand
		if (!point || film(record.entry) >= sent.films.size() || sent.films[film(record.entry)] != point->film || std::isnan(record.position[0]))
			continue;
		// It has run off the skin's edge, or over a seam of the texture. What it left runs up to that edge, and
		// it waits there while the skin beyond is looked for.
		const float3 normal(record.normal);
		if (normal.LengthSquared() < 0.25f) {
			if (point->edge <= 0.0f) {
				point->edge = kStep;
				if (auto* left = FindFilm(point->film))
					LayTrail(*left, *point);
			}
			continue;
		}
		if (point->edge > 0.0f)
			continue;

		ReadSkin(*point, record);
		point->normalU = float3(record.groundPosition);
		point->normalV = float3(record.groundNormal);
		const float3 found = float3(record.position) + sent.cameras[film(record.entry)];
		const float since = sent.clock - point->placed;
		if (record.hasSurfaceVelocity == 1) {
			const float3 measured(record.surfaceVelocity);
			if (!point->surveyed && measured.LengthSquared() <= kMaxCarry * kMaxCarry) {
				point->carried = measured;
				point->velocity -= BodyFluidsMotion::Tangent(measured, point->normal);
			} else
				UpdateCarrier(*point, measured, std::max(since, kStep));
		}
		const float2 drift = point->uv - float2(record.uv[0], record.uv[1]);
		point->position = found + point->alongU * drift.x + point->alongV * drift.y;
		point->surveyed = true;
		point->placed = sent.clock;
	}
}

void BodyFluids::UploadStrands()
{
	batches.assign(films.size() + 1, {});
	if (strands.empty())
		return;

	pointScratch.assign(kMaxPointsDrawn, {});
	segmentScratch.assign(kMaxPointsDrawn, 0);
	std::vector<std::vector<uint32_t>> lists(films.size() + 1);
	uint32_t count = 0;
	for (const auto& strand : strands) {
		const auto& points = strand.points;
		const auto feeder = std::ranges::find(emitters, strand.id, &Emitter::strand);
		const bool fed = feeder != emitters.end() && feeder->tipKnown;
		const size_t shown = points.size() + (fed ? 1 : 0);
		// On skin a run leaves a film. Other surfaces need geometry for the tail.
		auto runs = [&](size_t a_point) { return points[a_point].grounded && points[a_point].tail > kMinTail; };
		auto connects = [&](size_t a_point) {
			const auto& here = points[a_point];
			if (here.torn || a_point + 1 == shown)
				return false;
			if (a_point + 1 == points.size())
				return true;
			const auto& next = points[a_point + 1];
			if (!here.film || !next.film)
				return true;
			// Cap each side of a skin seam before submitting the mesh.
			return Joined(here, next) && (!here.surveyed || !next.surveyed || here.normal.Dot(next.normal) > 0.35f);
		};
		auto opens = [&](size_t a_point) { return a_point == 0 || !connects(a_point - 1); };
		auto closes = [&](size_t a_point) { return !connects(a_point); };
		auto tailBefore = [&](size_t a_point) { return runs(a_point) && opens(a_point); };
		auto tailAfter = [&](size_t a_point) { return runs(a_point) && closes(a_point) && !opens(a_point); };
		size_t tails = 0;
		for (size_t i = 0; i < points.size(); ++i)
			tails += tailBefore(i) + tailAfter(i);
		if (shown == 0 || count + shown + tails > kMaxPointsDrawn)
			continue;

		// How much thinner the strand is between a point and the next, for how far it has drawn out
		auto thinning = [&](size_t a_point) {
			const auto& here = points[a_point];
			if (here.rest <= 0.0f)
				return 1.0f;
			return std::clamp(1.0f / std::sqrt(Apart(here, points[a_point + 1]) / here.rest), kThinnest, kThickest);
		};

		const uint32_t base = count;
		for (size_t i = 0; i < shown; ++i) {
			auto* before = i < points.size() && tailBefore(i) ? &pointScratch[count++] : nullptr;
			auto& out = pointScratch[count++];
			auto* after = i < points.size() && tailAfter(i) ? &pointScratch[count++] : nullptr;
			if (i == points.size()) {
				out.position = feeder->tip - camera;
				out.motion = feeder->tipVelocity * -frameDelta;
				out.spread = 1.0f;
				out.seed = strand.seed;
				out.reach = FLT_MAX;
				out.along = points.empty() ? 0.0f : points.back().along + float3::Distance(points.back().position, feeder->tip);
				out.radius = feeder->tipRadius > 0.0f ? feeder->tipRadius : points.empty() ? 0.0f : points.back().radius;
				out.flags = kPointLast | (points.empty() ? kPointFirst : 0);
				continue;
			}
			const auto& point = points[i];
			const bool starts = opens(i);
			const bool ends = closes(i);
			float thin = 0.0f;
			int sides = 0;
			if (!starts) {
				thin += thinning(i - 1);
				++sides;
			}
			if (!ends && i + 1 < points.size()) {
				thin += thinning(i);
				++sides;
			}
			float width = sides ? thin / static_cast<float>(sides) : 1.0f;
			if (sides <= 1 && point.hangs)
				width = std::clamp(width, 0.42f, 0.56f);
			// Steps are of a fixed length and frames are not: what is left over of the frame is added here
			const float renderStep = point.edge > 0.0f ? 0.0f : static_cast<float>(stepDebt);
			const float speed = point.velocity.Length();
			const float3 run = speed > 1e-4f ? point.velocity / speed : point.downhill;
			const float2 uvRun = speed > 1e-4f ? point.slide / speed : float2();
			out.position = point.position + point.velocity * renderStep - camera;
			out.radius = point.radius * width;
			// What runs is narrower and stands higher than what lies still
			out.spread = std::lerp(point.spread, 1.0f, point.tail / kMaxTail);
			out.along = point.along;
			out.seed = strand.seed;
			// Where the texture cannot measure to the next point, the skin under either may have moved since the
			// strand was last found whole: the stretch between them is drawn no longer than it holds
			const bool loose = i + 1 < points.size() && point.rest > 0.0f && !Joined(point, points[i + 1]);
			out.reach = loose && !after ? Reach(point, points[i + 1]) : FLT_MAX;
			out.uv = point.uv + point.slide * renderStep;
			out.flags = (starts && !before ? kPointFirst : 0) | (ends && !after ? kPointLast : 0) | (point.hangs ? kPointHanging : 0);
			if (Lies(point)) {
				const float impact = BodyFluidsContact::Unit((point.lain + renderStep) / BodyFluidsContact::ImpactSeconds);
				out.flags |= BodyFluidsContact::ImpactFlag | (static_cast<uint32_t>(impact * 255.0f + 0.5f) << BodyFluidsContact::ImpactShift);
			}
			// In the air, how it flew; on skin, how it ran over the skin; on anything else, how that carried it as well
			out.motion = (point.grounded ? point.velocity + point.carried : point.velocity) * -frameDelta;
			if (const auto* film = point.film ? FindFilm(point.film) : nullptr) {
				out.film = static_cast<uint32_t>(film - films.data());
				out.flags |= kPointOnSkin;
				if (film->part == kBody)
					out.flags |= kPointOnTorso;
				out.skinRun = uvRun * std::min(0.8f * point.tail, 2.2f * out.radius);
			} else if (point.grounded) {
				out.normal = point.normal;
				out.flags |= kPointOnSurface;
			}
			// The same fluid, back up the way it came and thinner, where the strand now starts or ends
			for (auto* tail : { before, after }) {
				if (!tail)
					continue;
				*tail = out;
				tail->position -= run * point.tail;
				tail->uv -= uvRun * point.tail;
				tail->radius *= kTailRadius;
				tail->along += tail == before ? -point.tail : point.tail;
				// Further off than this, the texture has led somewhere else on the body
				tail->reach = 1.5f * point.tail + 0.5f;
				tail->flags = (out.flags & (kPointOnSkin | kPointOnSurface | kPointOnTorso | BodyFluidsContact::ImpactMask)) |
					kPointTail | (tail == before ? kPointFirst : kPointLast);
			}
		}

		// A segment is drawn with the body either of its ends lies on, and a point on its own as a drop. One
		// that runs from body to body is left out while either is not drawn: where its end is, is not known
		for (uint32_t i = base; i < count; ++i) {
			auto& here = pointScratch[i];
			auto owner = [](const StrandPoint& a_point) { return a_point.flags & kPointOnSkin ? a_point.film + 1 : 0; };
			if (debugView == DebugView::Particles) {
				if (!(here.flags & kPointTail)) {
					here.flags |= kPointFirst | kPointLast;
					lists[owner(here)].push_back(i | kSegmentDrop);
				}
				continue;
			}
			if (here.flags & kPointLast) {
				if (here.flags & kPointFirst)
					lists[owner(here)].push_back(i | kSegmentDrop);
				continue;
			}
			const uint32_t first = owner(here), second = owner(pointScratch[i + 1]);
			if (!first || !second || first == second || (films[first - 1].Shown() && films[second - 1].Shown()))
				lists[first ? first : second].push_back(i);
		}
	}
	if (count == 0)
		return;

	uint32_t offset = 0;
	for (size_t i = 0; i < lists.size(); ++i) {
		batches[i] = { offset, static_cast<uint32_t>(lists[i].size()) };
		std::ranges::copy(lists[i], segmentScratch.begin() + offset);
		offset += batches[i].count;
	}

	if (!strandPoints) {
		strandPoints = std::make_unique<StructuredBuffer>(StructuredBufferDesc<StrandPoint>(kMaxPointsDrawn, true), kMaxPointsDrawn, "BodyFluids::StrandPoints");
		strandPoints->CreateSRV();
		strandSegments = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint32_t>(kMaxPointsDrawn, true), kMaxPointsDrawn, "BodyFluids::StrandSegments");
		strandSegments->CreateSRV();
		strandBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<StrandBufferData>(), "BodyFluids::Strand");
	}
	strandPoints->Update(pointScratch.data(), sizeof(StrandPoint) * kMaxPointsDrawn);
	strandSegments->Update(segmentScratch.data(), sizeof(uint32_t) * kMaxPointsDrawn);
}

void BodyFluids::Prepass()
{
	auto* material = materialView.get();
	globals::d3d::context->PSSetShaderResources(kMaterialSlot, 1, &material);

	// What compiles set aside by a cleared cache made is out of date
	std::erase_if(retired, [](std::future<ID3D11DeviceChild*>& a_compile) {
		if (a_compile.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
			return false;
		if (auto* shader = a_compile.get())
			shader->Release();
		return true;
	});

	// Begun as the first frame is drawn, so that they are made before they are needed
	SplatShader();
	LandShader();
	ProbeShader();
	GroundShader();
	AtlasPixelShader();
	OwnerPixelShader();
	if (!REL::Module::IsVR())
		TransmissionShader();
	if (transmission.radiance && globals::state->frameCount - transmission.frame > 120)
		transmission = {};
	if (!rasterizer) {
		D3D11_RASTERIZER_DESC desc{};
		desc.FillMode = D3D11_FILL_SOLID;
		desc.CullMode = D3D11_CULL_NONE;
		desc.DepthClipEnable = TRUE;
		globals::d3d::device->CreateRasterizerState(&desc, rasterizer.put());
		if (rasterizer)
			Util::SetResourceName(rasterizer.get(), "BodyFluids::Rasterizer");
	}

	if (resetPending.exchange(false)) {
		films.clear();
		strands.clear();
		emitters.clear();
		loads.clear();
		bodies.clear();
		cast.reset();
		transmission = {};
		stepDebt = 0.0;
		status.clear();
	}

	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float3 cameraNow{ eye.x, eye.y, eye.z };
	previousCamera = frame == UINT_MAX ? cameraNow : camera;
	camera = cameraNow;

	std::vector<Climax> started;
	std::vector<int> ended;
	{
		std::scoped_lock lock(startMutex);
		started.swap(starting);
		ended.swap(ending);
	}
	if (settings.Emit) {
		for (const auto& climax : started) {
			// Only what a male character has to emit with is known how to find, so far
			auto* actor = RE::TESForm::LookupByID<RE::Actor>(climax.actor);
			if (actor && actor->GetActorBase() && actor->GetActorBase()->GetSex() == RE::SEX::kMale && !StartEmitter(actor, climax.thread, climax.inside))
				logger::info("[Body Fluids] {} ({:08X}) has no bones to emit from", actor->GetDisplayFullName(), climax.actor);
		}
	}

	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const float delta = paused || !globals::game::deltaTime ? 0.0f : std::clamp(*globals::game::deltaTime, 0.0f, 0.1f);
	frameDelta = delta;
	if (cast)
		ReadLandings();
	UpdateBodies(delta);
	UpdateGround(delta);
	UpdateEmitters(delta, ended);
	UpdateLoads(delta);
	BodyFluidsMotion::Advance(stepDebt, delta, [this, delta](float step, double remaining) {
		Step(step, BodyFluidsMotion::FrameShare(delta, remaining));
	});

	// An atlas is kept up for a body while fluid may land on it, while an opening is looked for on it, and
	// while strands lie on it
	const bool flying = !emitters.empty() || std::ranges::any_of(strands, [](const Strand& a_strand) {
		return std::ranges::any_of(a_strand.points, [](const Point& a_point) { return !Lies(a_point); });
	});
	const bool searching = std::ranges::any_of(loads, [](const Load& a_load) { return !a_load.Found(); });
	for (auto& film : films) {
		film.atlasWanted = flying || searching || std::ranges::any_of(strands, [&](const Strand& a_strand) {
			return std::ranges::find(a_strand.points, film.id, &Point::film) != a_strand.points.end();
		});
		film.unwanted = film.atlasWanted ? 0.0f : film.unwanted + delta;
		if (film.unseen != UINT_MAX)
			++film.unseen;
		if (film.unwanted > kFilmLinger) {
			film.atlas.reset();
			film.atlasPrevious.reset();
		}
	}
	std::erase_if(films, [](const Film& a_film) { return !a_film.wet && a_film.unwanted > kFilmLinger; });
	// A strand cannot lie on a body that has lost its film
	for (auto& strand : strands) {
		auto& points = strand.points;
		for (size_t i = points.size(); i-- > 0;) {
			if (!points[i].film || FindFilm(points[i].film))
				continue;
			if (i > 0)
				points[i - 1].torn = true;
			points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
		}
	}

	// A device that refuses a buffer stops the strands, not the game
	try {
		if (!cast)
			CastFlights();
		UploadStrands();
		// The mask of whose pixels are whose is drawn over this frame for whoever may be landed on now
		ownersWanted = settings.LandAnywhere && flying;
		ownerActors.clear();
		if (ownersWanted)
			for (const auto& film : films)
				if (std::ranges::find(ownerActors, film.actor) == ownerActors.end())
					ownerActors.push_back(film.actor);
		ownersWanted = !ownerActors.empty();
		EnsureOwners();
	} catch (const std::exception& e) {
		logger::error("[Body Fluids] Strands are off until the game restarts: {}", e.what());
		strands.clear();
		emitters.clear();
		loads.clear();
		cast.reset();
		batches.clear();
		broken = true;
	}

	if (!flying && emitted) {
		logger::info("[Body Fluids] Spurts done: {} points out, {} landed on skin, {} on anything else, {} ended inside a body, {} missed; strands were drawn {} times",
			emitted, landed, landedElsewhere, absorbed, missed, tallyDraws);
		emitted = landed = landedElsewhere = absorbed = missed = tallyDraws = 0;
	}

	if (std::ranges::all_of(films, [](const Film& a_film) { return a_film.pending.empty(); }))
		return;

	// Until its shader is made the fluid waits to be laid
	auto* splatCS = SplatShader();
	if (!splatCS) {
		if (splatShader.Failed())
			for (auto& film : films)
				film.pending.clear();
		return;
	}
	if (!splatBuffer)
		splatBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SplatBufferData>(), "BodyFluids::Splat");

	auto* context = globals::d3d::context;
	// A film may still be bound from the last draw that showed it
	ID3D11ShaderResourceView* noFilm = nullptr;
	context->PSSetShaderResources(kFilmSlot, 1, &noFilm);

	ID3D11Buffer* buffer = splatBuffer->CB();
	const FluidGpuPass timing("BodyFluids::FilmSplat");
	context->CSSetShader(splatCS, nullptr, 0);
	context->CSSetConstantBuffers(0, 1, &buffer);
	for (auto& film : films) {
		if (film.pending.empty())
			continue;
		EnsureHeight(film);
		ID3D11UnorderedAccessView* map = film.height->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &map, nullptr);
		for (const auto& splat : film.pending) {
			// Only the square of texels the splat can reach is visited
			const float skirt = splat.smear ? kSmearReach : kSplatReach;
			const float reach = skirt * splat.radius * std::max(splat.stretch, 1.0f + std::abs(splat.taper));
			const auto extent = static_cast<uint32_t>(std::ceil(2.0f * reach * kFilmSize)) + 1;
			const SplatBufferData data{
				splat.center, splat.axis, splat.radius, splat.stretch, splat.height, kFilmSize,
				{ static_cast<int>(std::floor((splat.center.x - reach) * kFilmSize)), static_cast<int>(std::floor((splat.center.y - reach) * kFilmSize)) },
				splat.seed, splat.unevenness, splat.merge ? 1u : 0u, splat.taper, splat.coat ? 2u : splat.smear ? 1u : 0u
			};
			splatBuffer->Update(data);
			context->Dispatch((extent + 7) / 8, (extent + 7) / 8, 1);
		}
		film.pending.clear();
	}

	ID3D11UnorderedAccessView* noMap = nullptr;
	buffer = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &noMap, nullptr);
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetShader(nullptr, nullptr, 0);
}

BodyFluids::Film* BodyFluids::FindFilm(const RE::BSRenderPass* a_pass, bool& o_main)
{
	auto* geometry = a_pass->geometry;
	auto* property = a_pass->shaderProperty;
	if (!geometry || !SkinMaterials::IsCompatible(property) || !property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned) ||
		SkinSurfaces::IsRaceMenuOverlay(geometry, property))
		return nullptr;

	auto* actor = SkinSurfaces::Owner(geometry);
	const RE::FormID owner = actor ? actor->GetFormID() : 0;
	if (!owner || std::ranges::find(films, owner, &Film::actor) == films.end())
		return nullptr;
	const auto shape = SkinSurfaces::Describe(geometry, actor);
	auto* texture = static_cast<RE::BSLightingShaderMaterialBase*>(property->material)->diffuseTexture.get();
	if (shape.firstPerson || !texture)
		return nullptr;

	const auto& skinInstance = geometry->GetGeometryRuntimeData().skinInstance;
	const auto* triShape = geometry->AsTriShape();
	const uint32_t vertices = std::max<uint32_t>(skinInstance && skinInstance->skinPartition ? skinInstance->skinPartition->vertexCount :
															triShape ? triShape->GetTrishapeRuntimeData().vertexCount : 0, 1);
	if (auto* own = FindFilm(owner, static_cast<uint32_t>(shape.part)); own && vertices > own->largestVertices) {
		own->largestVertices = vertices;
		own->largestSkin.reset(texture);
	}
	// A shape shows the film of whichever part its texture is the skin of: feet show the body's
	for (auto& film : films) {
		if (film.actor == owner && film.skin.get() == texture) {
			o_main = vertices == film.skinVertices;
			return &film;
		}
	}
	return nullptr;
}

void BodyFluids::BSLightingShader_SetupGeometry(const RE::BSRenderPass* a_pass)
{
	if (const uint current = globals::state->frameCount; frame != current) {
		frame = current;
		drawnLastFrame = std::exchange(drawn, 0u);
		strandDrawsLastFrame = std::exchange(strandDraws, 0u);
		for (auto& film : films) {
			if (film.largestSkin) {
				// Another body's layout was in the atlases
				if (film.largestSkin.get() != film.skin.get()) {
					film.atlas.reset();
					film.atlasPrevious.reset();
				}
				film.skin = film.largestSkin;
				film.skinVertices = film.largestVertices;
			}
			film.largestSkin.reset();
			film.largestVertices = 0;
		}
	}

	replaying = hosting = SIZE_MAX;
	owning = 0;
	airHost = false;
	hostShader = nullptr;
	auto* state = globals::state;
	auto& descriptor = state->permutationData.ExtraFeatureDescriptor;
	descriptor = (descriptor & ~(kFilmFlag | kTorsoFlag | (0xFu << 17u))) | (static_cast<uint32_t>(debugView) << 17u);
	auto* geometry = a_pass->geometry;
	const bool deferred = globals::deferred->deferredPass;
	const bool skin = geometry && SkinMaterials::IsCompatible(a_pass->shaderProperty) && a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned) &&
	                  !SkinSurfaces::IsRaceMenuOverlay(geometry, a_pass->shaderProperty);
	// The shaders a kind of skin needs are begun when it is first drawn, not when fluid first flies: some take seconds
	if (settings.Emit && state->currentShader && deferred && skin) {
		CompileVariant(atlasShaders, *state->currentShader, state->modifiedVertexDescriptor, "BODY_FLUIDS_ATLAS", "vs_5_0", "AtlasMain", "BodyFluids::AtlasVS");
		CompileVariant(strandShaders, *state->currentShader, state->modifiedVertexDescriptor, "BODY_FLUIDS_STRAND", "vs_5_0", "StrandMain", "BodyFluids::StrandVS");
		CompileVariant(strandPixelShaders, *state->currentShader, state->modifiedPixelDescriptor, "BODY_FLUIDS_VOLUME", "ps_5_0", "main", "BodyFluids::StrandPS");
		if (!REL::Module::IsVR() && debugView == DebugView::Final)
			CompileVariant(strandOpticalShaders, *state->currentShader, state->modifiedPixelDescriptor, "BODY_FLUIDS_OPTICS", "ps_5_0", "main", "BodyFluids::StrandOpticalPS");
	}

	// Whose shape this is, for the mask of whose pixels are whose, and whether its draw can take the strands
	// that lie on no skin: any character's skin can, where no body with a film is drawn before it
	const bool airWanted = skin && airborneFrame != frame && !batches.empty() && batches[0].count;
	if (deferred && geometry && ((ownersWanted && owners) || airWanted)) {
		auto* actor = SkinSurfaces::Owner(geometry);
		if (actor && !SkinSurfaces::Describe(geometry, actor).firstPerson) {
			airHost = airWanted;
			if (ownersWanted && owners)
				if (const auto number = std::ranges::find(ownerActors, actor->GetFormID()); number != ownerActors.end())
					owning = static_cast<uint32_t>(number - ownerActors.begin()) + 1;
		}
	}

	if (films.empty())
		return;
	bool mainShape = false;
	auto* film = FindFilm(a_pass, mainShape);
	if (!film)
		return;
	if (film->part == kBody)
		descriptor |= kTorsoFlag;

	// A shape's own draw has the bones and the soft body offsets bound, so it is drawn again from there. What
	// an earlier frame drew stays in the atlas, for the shapes this frame has yet to draw.
	if (film->atlasWanted && globals::deferred->deferredPass) {
		if (!film->atlas) {
			auto make = [](const char* a_name) {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = desc.Height = kAtlasSize;
				desc.MipLevels = desc.ArraySize = 1;
				desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
				desc.SampleDesc.Count = 1;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
				auto texture = std::make_unique<Texture2D>(desc, a_name);
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = desc.Format;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MipLevels = 1;
				texture->CreateSRV(srvDesc);
				D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
				rtvDesc.Format = desc.Format;
				rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
				texture->CreateRTV(rtvDesc);
				return texture;
			};
			film->atlas = make("BodyFluids::Atlas");
			film->atlasPrevious = make("BodyFluids::AtlasPrevious");
			film->atlasFrame = UINT_MAX;
			film->unseen = UINT_MAX;
		}
		replaying = static_cast<size_t>(film - films.data());
		if (mainShape && film->strandFrame != frame) {
			hosting = replaying;
			airHost = false;
		}
	}

	if (settings.Enabled && film->wet && film->height) {
		auto* view = film->height->srv.get();
		globals::d3d::context->PSSetShaderResources(kFilmSlot, 1, &view);
		descriptor |= kFilmFlag;
		++drawn;
	}
}

void BodyFluids::BSLightingShader_RestoreGeometry()
{
	if ((hosting < films.size() || airHost) && hostShader)
		DrawStrands(hosting);
	replaying = hosting = SIZE_MAX;
	owning = 0;
	airHost = false;
	hostShader = nullptr;
}

ID3D11DeviceChild* BodyFluids::Compile(Shader& a_slot, const wchar_t* a_path, const char* a_profile, const char* a_entry, const char* a_name, const std::function<Defines()>& a_defines)
{
	if (!a_slot.started) {
		if (compiles >= kMaxCompiles)
			return nullptr;
		a_slot.started = true;
		++compiles;
		// The strings are literals, and outlive the compile
		a_slot.compiling = std::async(std::launch::async, [this, a_path, a_profile, a_entry, a_name, defines = a_defines ? a_defines() : Defines{}] {
			ID3D11DeviceChild* shader = nullptr;
			try {
				shader = Util::CompileShader(a_path, defines, a_profile, a_entry);
			} catch (const std::exception& e) {
				logger::error("[Body Fluids] {} could not be made: {}", a_name, e.what());
			}
			--compiles;
			return shader;
		});
	}
	if (a_slot.compiling.valid() && a_slot.compiling.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
		a_slot.made.attach(a_slot.compiling.get());
		if (a_slot.made)
			Util::SetResourceName(a_slot.made.get(), a_name);
		else
			logger::warn("[Body Fluids] {} did not compile", a_name);
	}
	return a_slot.made.get();
}

ID3D11DeviceChild* BodyFluids::CompileVariant(ShaderMap& a_shaders, const RE::BSShader& a_shader, uint32_t a_descriptor, const char* a_define, const char* a_profile, const char* a_entry, const char* a_name)
{
	return Compile(a_shaders[a_descriptor], L"Data\\Shaders\\Lighting.hlsl", a_profile, a_entry, a_name, [&] {
		auto defines = SIE::ShaderCache::GetDefinePairs(a_shader, a_descriptor);
		defines.emplace_back(a_define, "");
		if (std::string_view(a_define) == "BODY_FLUIDS_OPTICS")
			defines.emplace_back("BODY_FLUIDS_VOLUME", "");
		return defines;
	});
}

ID3D11ComputeShader* BodyFluids::SplatShader()
{
	return static_cast<ID3D11ComputeShader*>(Compile(splatShader, L"Data\\Shaders\\BodyFluids\\Splat.cs.hlsl", "cs_5_0", "main", "BodyFluids::SplatCS"));
}

ID3D11ComputeShader* BodyFluids::LandShader()
{
	return static_cast<ID3D11ComputeShader*>(Compile(landShader, L"Data\\Shaders\\BodyFluids\\Land.cs.hlsl", "cs_5_0", "main", "BodyFluids::LandCS"));
}

ID3D11ComputeShader* BodyFluids::ProbeShader()
{
	return static_cast<ID3D11ComputeShader*>(Compile(probeShader, L"Data\\Shaders\\BodyFluids\\Land.cs.hlsl", "cs_5_0", "Probe", "BodyFluids::ProbeCS"));
}

ID3D11ComputeShader* BodyFluids::GroundShader()
{
	return static_cast<ID3D11ComputeShader*>(Compile(groundShader, L"Data\\Shaders\\BodyFluids\\Land.cs.hlsl", "cs_5_0", "Ground", "BodyFluids::GroundCS"));
}

ID3D11PixelShader* BodyFluids::AtlasPixelShader()
{
	return static_cast<ID3D11PixelShader*>(Compile(atlasPixelShader, L"Data\\Shaders\\BodyFluids\\Atlas.ps.hlsl", "ps_5_0", "main", "BodyFluids::AtlasPS"));
}

ID3D11PixelShader* BodyFluids::OwnerPixelShader()
{
	return static_cast<ID3D11PixelShader*>(Compile(ownerPixelShader, L"Data\\Shaders\\BodyFluids\\Owner.ps.hlsl", "ps_5_0", "main", "BodyFluids::OwnerPS"));
}

void BodyFluids::TakeHost()
{
	if (replaying >= films.size() && hosting >= films.size() && !airHost)
		return;
	auto* state = globals::state;
	const auto* shader = state->currentShader;
	if (!shader || !state->customVertexShader || shader->shaderType.get() != RE::BSShader::Type::Lighting)
		return;
	hostShader = shader;
	hostDescriptor = state->modifiedVertexDescriptor;
	hostPixelDescriptor = state->modifiedPixelDescriptor;
}

void BodyFluids::ReplayIntoAtlas(UINT a_indexCount, UINT a_startIndex, INT a_baseVertex)
{
	if (!a_indexCount || replaying >= films.size() || !hostShader)
		return;
	auto* vertexShader = static_cast<ID3D11VertexShader*>(CompileVariant(atlasShaders, *hostShader, hostDescriptor, "BODY_FLUIDS_ATLAS", "vs_5_0", "AtlasMain", "BodyFluids::AtlasVS"));
	auto* pixelShader = AtlasPixelShader();
	if (!vertexShader || !pixelShader || !rasterizer)
		return;

	auto* context = globals::d3d::context;
	const SavedState saved(context);
	auto& film = films[replaying];
	ID3D11RenderTargetView* atlases[2]{ film.atlas->rtv.get(), film.atlasPrevious->rtv.get() };
	const FluidGpuPass timing("BodyFluids::AtlasReplay");
	if (film.atlasFrame != frame) {
		film.previousAtlasCamera = previousCamera;
		film.atlasInterval = frameDelta;
		const float empty[4]{};
		for (auto* atlas : atlases)
			context->ClearRenderTargetView(atlas, empty);
	}
	const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(kAtlasSize), static_cast<float>(kAtlasSize), 0.0f, 1.0f };
	context->VSSetShader(vertexShader, nullptr, 0);
	context->PSSetShader(pixelShader, nullptr, 0);
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->OMSetRenderTargets(2, atlases, nullptr);
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterizer.get());
	context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
	context->OMSetDepthStencilState(nullptr, 0);
	Hooks::ID3D11DeviceContext_DrawIndexed::func(context, a_indexCount, a_startIndex, a_baseVertex);
	film.atlasCamera = camera;
	film.atlasFrame = frame;
	film.unseen = 0;
}

namespace
{
	bool IsMainDepth(ID3D11DepthStencilView* a_view)
	{
		if (!a_view || !globals::game::renderer)
			return false;
		winrt::com_ptr<ID3D11Resource> resource;
		a_view->GetResource(resource.put());
		return resource.get() == REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture);
	}

	std::optional<bool> MainDepthIsReversed()
	{
		const auto inverse = globals::game::frameBufferCached.GetCameraViewProjInverse().Transpose();
		const auto distanceSquared = [&](float depth) {
			const float4 position = float4::Transform(float4(0.f, 0.f, depth, 1.f), inverse);
			const float3 xyz{ position.x, position.y, position.z };
			return xyz.LengthSquared() / (position.w * position.w);
		};
		const float lower = distanceSquared(0.25f);
		const float upper = distanceSquared(0.75f);
		if (!std::isfinite(lower) || !std::isfinite(upper) || lower == upper)
			return std::nullopt;
		return lower > upper;
	}
}

void BodyFluids::ReplayOwner(UINT a_indexCount, UINT a_startIndex, INT a_baseVertex)
{
	if (!owning || !owners || !ownerBlend)
		return;
	auto* pixelShader = OwnerPixelShader();
	if (!pixelShader)
		return;
	auto* context = globals::d3d::context;
	const SavedState saved(context);
	if (!IsMainDepth(saved.depth) || !saved.depthState)
		return;
	D3D11_TEXTURE2D_DESC depthDesc{};
	REX::W32::AsReal(globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture)->GetDesc(&depthDesc);
	if (depthDesc.SampleDesc.Count != 1 || depthDesc.Width != owners->desc.Width || depthDesc.Height != owners->desc.Height)
		return;

	// Tag only the pixels where the opaque depth prepass drew the skin.
	D3D11_DEPTH_STENCIL_DESC host{};
	saved.depthState->GetDesc(&host);
	if (!host.DepthEnable || host.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO)
		return;
	if (!ownerDepthState) {
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = TRUE;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		desc.DepthFunc = D3D11_COMPARISON_EQUAL;
		desc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
		desc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
		desc.FrontFace = desc.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
		if (FAILED(globals::d3d::device->CreateDepthStencilState(&desc, ownerDepthState.put())))
			return;
		Util::SetResourceName(ownerDepthState.get(), "BodyFluids::OwnerDepth");
	}

	// The blend factor carries the character's number into the mask
	ID3D11RenderTargetView* target = owners->rtv.get();
	const float number = static_cast<float>(owning) / 255.0f;
	const float factor[4]{ number, number, number, number };
	context->OMSetRenderTargets(1, &target, saved.depth);
	context->PSSetShader(pixelShader, nullptr, 0);
	context->OMSetBlendState(ownerBlend.get(), factor, UINT_MAX);
	context->OMSetDepthStencilState(ownerDepthState.get(), 0);
	const FluidGpuPass timing("BodyFluids::OwnerReplay");
	Hooks::ID3D11DeviceContext_DrawIndexed::func(context, a_indexCount, a_startIndex, a_baseVertex);
}

void BodyFluids::EnsureOwners()
{
	if (!ownersWanted)
		return;
	auto& depth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	if (!depth.texture)
		return;
	D3D11_TEXTURE2D_DESC depthDesc{};
	REX::W32::AsReal(depth.texture)->GetDesc(&depthDesc);
	if (!owners || owners->desc.Width != depthDesc.Width || owners->desc.Height != depthDesc.Height) {
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = depthDesc.Width;
		desc.Height = depthDesc.Height;
		desc.MipLevels = desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		owners = std::make_unique<Texture2D>(desc, "BodyFluids::Owners");
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		owners->CreateSRV(srvDesc);
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = desc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		owners->CreateRTV(rtvDesc);
	}
	if (!ownerBlend) {
		D3D11_BLEND_DESC desc{};
		auto& target = desc.RenderTarget[0];
		target.BlendEnable = TRUE;
		target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
		target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ZERO;
		target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&desc, ownerBlend.put()));
		Util::SetResourceName(ownerBlend.get(), "BodyFluids::OwnerBlend");
	}
	const float none[4]{};
	globals::d3d::context->ClearRenderTargetView(owners->rtv.get(), none);
}

ID3D11ComputeShader* BodyFluids::TransmissionShader()
{
	return static_cast<ID3D11ComputeShader*>(Compile(transmissionResolve, L"Data\\Shaders\\BodyFluids\\Transmission.cs.hlsl", "cs_5_0", "main", "BodyFluids::TransmissionCS"));
}

bool BodyFluids::PrepareTransmission(const D3D11_VIEWPORT& a_viewport, bool a_reversed)
{
	auto* resolve = TransmissionShader();
	if (!resolve || a_viewport.TopLeftX != 0.0f || a_viewport.TopLeftY != 0.0f ||
		a_viewport.MinDepth != 0.0f || a_viewport.MaxDepth != 1.0f || a_viewport.Width < 1.0f || a_viewport.Height < 1.0f)
		return false;

	auto* renderer = globals::game::renderer;
	if (globals::game::shadowState->GetRuntimeData().renderTargets[0] != RE::RENDER_TARGET::kMAIN)
		return false;
	const auto& scene = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMAIN];
	const auto& opaque = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!scene.texture || !scene.UAV || !opaque.texture || !opaque.depthSRV)
		return false;
	const std::array viewport{ static_cast<uint32_t>(std::ceil(a_viewport.Width)), static_cast<uint32_t>(std::ceil(a_viewport.Height)) };
	if (transmission.radiance && transmission.frame == frame)
		return transmission.scene == REX::W32::AsReal(scene.texture) && transmission.viewport == viewport && transmission.reversed == a_reversed;

	D3D11_TEXTURE2D_DESC sceneDesc{}, opaqueDesc{};
	REX::W32::AsReal(scene.texture)->GetDesc(&sceneDesc);
	REX::W32::AsReal(opaque.texture)->GetDesc(&opaqueDesc);
	if (sceneDesc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || sceneDesc.SampleDesc.Count != 1 || sceneDesc.ArraySize != 1 ||
		opaqueDesc.SampleDesc.Count != 1 || opaqueDesc.ArraySize != 1 || sceneDesc.Width != opaqueDesc.Width || sceneDesc.Height != opaqueDesc.Height ||
		viewport[0] > sceneDesc.Width || viewport[1] > sceneDesc.Height)
		return false;

	if (!transmission.radiance || transmission.scene != REX::W32::AsReal(scene.texture) ||
		transmission.radiance->desc.Width < viewport[0] || transmission.radiance->desc.Height < viewport[1]) {
		try {
			TransmissionTargets next;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = viewport[0];
			desc.Height = viewport[1];
			if (transmission.radiance && transmission.scene == REX::W32::AsReal(scene.texture)) {
				desc.Width = std::max(desc.Width, transmission.radiance->desc.Width);
				desc.Height = std::max(desc.Height, transmission.radiance->desc.Height);
			}
			desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
			desc.Format = sceneDesc.Format;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = desc.Format;
			srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srv.Texture2D.MipLevels = 1;
			D3D11_RENDER_TARGET_VIEW_DESC rtv{};
			rtv.Format = desc.Format;
			rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			next.radiance = std::make_unique<Texture2D>(desc, "BodyFluids::OpticalRadiance");
			next.rayMotion = std::make_unique<Texture2D>(desc, "BodyFluids::OpticalRayMotion");
			for (auto* target : { next.radiance.get(), next.rayMotion.get() }) {
				target->CreateSRV(srv);
				target->CreateRTV(rtv);
			}
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			next.sceneCopy = std::make_unique<Texture2D>(desc, "BodyFluids::OpaqueColor");
			next.sceneCopy->CreateSRV(srv);
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
			next.depth = std::make_unique<Texture2D>(desc, "BodyFluids::OpticalDepth");
			srv.Format = DXGI_FORMAT_R32_FLOAT;
			next.depth->CreateSRV(srv);
			D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
			dsv.Format = DXGI_FORMAT_D32_FLOAT;
			dsv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			next.depth->CreateDSV(dsv);
			next.constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc(16u, false), "BodyFluids::TransmissionConstants");
			next.scene = REX::W32::AsReal(scene.texture);
			transmission = std::move(next);
		} catch (const std::exception& e) {
			logger::warn("[Body Fluids] Transmission targets unavailable: {}", e.what());
			return false;
		}
	}

	auto* context = globals::d3d::context;
	const float empty[4]{ 0.0f, 0.0f, 0.0f, -1.0f };
	context->ClearRenderTargetView(transmission.radiance->rtv.get(), empty);
	context->ClearDepthStencilView(transmission.depth->dsv.get(), D3D11_CLEAR_DEPTH, a_reversed ? 0.0f : 1.0f, 0);
	transmission.frame = frame;
	transmission.resolve.copy_from(resolve);
	transmission.viewport = viewport;
	transmission.reversed = a_reversed;
	return true;
}

void BodyFluids::CompositeTransmission(ID3D11Texture2D* a_scene, ID3D11UnorderedAccessView* a_color,
	ID3D11UnorderedAccessView* a_motion, ID3D11ShaderResourceView* a_opaqueDepth)
{
	if (!transmission.radiance || transmission.frame != globals::state->frameCount || transmission.scene != a_scene || !a_color || !a_opaqueDepth)
		return;
	if (!transmission.resolve)
		return;

	auto* context = globals::d3d::context;
	const FluidGpuPass timing("BodyFluids::Transmission");
	const auto [width, height] = transmission.viewport;
	const D3D11_BOX region{ 0, 0, 0, width, height, 1 };
	context->CopySubresourceRegion(transmission.sceneCopy->resource.get(), 0, 0, 0, 0, a_scene, 0, &region);
	const std::array<uint32_t, 4> constantsData{ width, height, transmission.reversed, a_motion != nullptr };
	transmission.constants->Update(constantsData);
	winrt::com_ptr<ID3D11Buffer> original;
	context->CSGetConstantBuffers(0, 1, original.put());
	ID3D11Buffer* constants = transmission.constants->CB();
	context->CSSetConstantBuffers(0, 1, &constants);
	ID3D11ShaderResourceView* inputs[]{ transmission.sceneCopy->srv.get(), transmission.radiance->srv.get(),
		transmission.rayMotion->srv.get(), transmission.depth->srv.get(), a_opaqueDepth };
	context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
	ID3D11UnorderedAccessView* outputs[]{ a_color, a_motion };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(outputs), outputs, nullptr);
	context->CSSetShader(transmission.resolve.get(), nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ID3D11ShaderResourceView* clearInputs[ARRAYSIZE(inputs)]{};
	ID3D11UnorderedAccessView* clearOutputs[ARRAYSIZE(outputs)]{};
	context->CSSetShaderResources(0, ARRAYSIZE(clearInputs), clearInputs);
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(clearOutputs), clearOutputs, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	constants = original.get();
	context->CSSetConstantBuffers(0, 1, &constants);
}

void BodyFluids::DrawStrands(size_t a_film)
{
	const bool hosted = a_film < films.size() && films[a_film].strandFrame != frame;
	if (!settings.Enabled || debugFilmOnly || !strandPoints || !rasterizer || batches.size() != films.size() + 1)
		return;
	// The strands in the air go with whichever body is drawn first
	const bool airborne = airborneFrame != frame && batches[0].count;
	if (!airborne && (!hosted || !batches[a_film + 1].count))
		return;
	auto* vertexShader = static_cast<ID3D11VertexShader*>(CompileVariant(strandShaders, *hostShader, hostDescriptor, "BODY_FLUIDS_STRAND", "vs_5_0", "StrandMain", "BodyFluids::StrandVS"));
	if (!vertexShader)
		return;

	auto* context = globals::d3d::context;
	const SavedState saved(context, true);
	if (!IsMainDepth(saved.depth) || std::ranges::find(saved.targets, nullptr) != saved.targets.end())
		return;
	D3D11_DEPTH_STENCIL_VIEW_DESC depthView{};
	saved.depth->GetDesc(&depthView);
	if (depthView.Flags & D3D11_DSV_READ_ONLY_DEPTH)
		return;
	const auto reversed = MainDepthIsReversed();
	if (!reversed.has_value())
		return;
	auto& strandDepth = strandDepthStates[*reversed ? 1 : 0];
	if (!strandDepth) {
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = TRUE;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		desc.DepthFunc = *reversed ? D3D11_COMPARISON_GREATER_EQUAL : D3D11_COMPARISON_LESS_EQUAL;
		desc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
		desc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
		desc.FrontFace = desc.BackFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
		if (FAILED(globals::d3d::device->CreateDepthStencilState(&desc, strandDepth.put())))
			return;
		Util::SetResourceName(strandDepth.get(), *reversed ? "BodyFluids::StrandDepthReversed" : "BodyFluids::StrandDepth");
	}
	if (!strandIndices) {
		std::array<uint16_t, kStrandIndices> grid{};
		size_t i = 0;
		for (UINT ring = 0; ring < kStrandStrips; ++ring) {
			for (UINT side = 0; side < kStrandSides; ++side) {
				const auto top = static_cast<uint16_t>(ring * (kStrandSides + 1) + side);
				const auto bottom = static_cast<uint16_t>(top + kStrandSides + 1);
				grid[i++] = top;
				grid[i++] = bottom;
				grid[i++] = static_cast<uint16_t>(top + 1);
				grid[i++] = static_cast<uint16_t>(top + 1);
				grid[i++] = bottom;
				grid[i++] = static_cast<uint16_t>(bottom + 1);
			}
		}
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(grid);
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
		const D3D11_SUBRESOURCE_DATA initial{ grid.data(), 0, 0 };
		if (FAILED(globals::d3d::device->CreateBuffer(&desc, &initial, strandIndices.put())))
			return;
		Util::SetResourceName(strandIndices.get(), "BodyFluids::StrandIndices");
	}
	if (!saved.viewportCount)
		return;
	const auto& viewport = saved.viewports[0];
	ID3D11PixelShader* pixelShader = nullptr;
	if (!REL::Module::IsVR() && debugView == DebugView::Final) {
		pixelShader = static_cast<ID3D11PixelShader*>(CompileVariant(strandOpticalShaders, *hostShader, hostPixelDescriptor, "BODY_FLUIDS_OPTICS", "ps_5_0", "main", "BodyFluids::StrandOpticalPS"));
		if (pixelShader && !PrepareTransmission(viewport, *reversed))
			pixelShader = nullptr;
	}
	if (pixelShader) {
		ID3D11RenderTargetView* targets[]{ transmission.radiance->rtv.get(), transmission.rayMotion->rtv.get() };
		context->OMSetRenderTargets(ARRAYSIZE(targets), targets, transmission.depth->dsv.get());
	} else {
		pixelShader = static_cast<ID3D11PixelShader*>(CompileVariant(strandPixelShaders, *hostShader, hostPixelDescriptor, "BODY_FLUIDS_VOLUME", "ps_5_0", "main", "BodyFluids::StrandPS"));
		if (!pixelShader)
			return;
	}
	context->OMSetDepthStencilState(strandDepth.get(), 0);
	context->OMSetBlendState(nullptr, nullptr, UINT_MAX);

	// An atlas another body's draw has yet to renew this frame is still as last frame's camera saw it
	StrandBufferData data{ camera - previousCamera };
	data.Screen = { 0.5f * viewport.Height, 0.0f, 0.0f, 0.0f };
	static_assert(std::size(data.AtlasShift) == kMaxFilms);
	std::array<ID3D11ShaderResourceView*, kStrandSlots> resources{ strandPoints->SRV(), strandSegments->SRV() };
	for (size_t i = 0; i < films.size(); ++i) {
		if (films[i].Shown()) {
			resources[2 + i] = films[i].atlas->srv.get();
			resources[2 + kMaxFilms + i] = films[i].atlasPrevious->srv.get();
			const float3 shift = films[i].atlasCamera - camera;
			data.AtlasShift[i] = { shift.x, shift.y, shift.z, films[i].atlasFrame == frame ? 1.0f : 0.0f };
		}
	}
	ID3D11Buffer* buffer = strandBuffer->CB();
	context->VSSetShader(vertexShader, nullptr, 0);
	context->PSSetShader(pixelShader, nullptr, 0);
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->IASetIndexBuffer(strandIndices.get(), DXGI_FORMAT_R16_UINT, 0);
	context->RSSetState(rasterizer.get());
	context->VSSetShaderResources(kStrandSlot, kStrandSlots, resources.data());
	context->VSSetConstantBuffers(kStrandBufferSlot, 1, &buffer);

	auto draw = [&](const Batch& a_batch) {
		if (!a_batch.count)
			return;
		data.SegmentOffset = a_batch.offset;
		strandBuffer->Update(data);
		const FluidGpuPass timing("BodyFluids::StrandDraw");
		context->DrawIndexedInstanced(kStrandIndices, a_batch.count, 0, 0, 0);
		++strandDraws;
		++tallyDraws;
	};
	if (airborne) {
		airborneFrame = frame;
		draw(batches[0]);
	}
	if (hosted) {
		draw(batches[a_film + 1]);
		films[a_film].strandFrame = frame;
	}
}

#undef I18N_KEY_PREFIX
