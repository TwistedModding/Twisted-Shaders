#include "BodyFluids.h"
#include "BodyFluidsJet.h"
#include "BodyFluidsMotion.h"
#include "BodyFluidsSurface.h"
#include "BodyFluids/Contact.hlsli"

#include <bit>
#include <DDSTextureLoader.h>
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
	ReconstructSkin,
	Emit,
	Amount,
	JetAmount,
	Milkiness,
	Gloss,
	Relief,
	HideOtherFluids,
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
	// The film's map of which fluid is on top, and after it how each fluid looks
	constexpr UINT kKindSlot = 117;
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

	float Roughness(float a_gloss)
	{
		return std::lerp(kDullRoughness, kGlossyRoughness, std::clamp(a_gloss, 0.0f, 1.0f));
	}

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

	// Bodies within this distance of an emitter can be landed on, game units. They are looked for this often, seconds.
	constexpr float kEmitterReach = 250.0f;
	constexpr float kPrepareInterval = 2.0f;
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

	// A pool is drawn as a ball of what has gathered. Once enough has it oozes out, down to kPourLeft of it: a thread
	// kPourWidth as wide as the pool, from kPoolLift past its edge, game units, a point every kPourInterval, seconds,
	// that hangs from the pool and sags as a thread does. Once out it lets go of the pool, which fills again.
	constexpr float kPoolLift = 0.3f;
	constexpr float kPourLeft = 0.25f;
	constexpr float kPourWidth = 0.65f;
	constexpr float kPourInterval = 0.1f;
	constexpr float kMaxPoolRadius = 2.0f;

	// Radius of a ball of what has gathered: a stretch of strand as long as it is wide
	float PoolRadius(float a_gathered)
	{
		return std::min(std::cbrt(0.5f * a_gathered), kMaxPoolRadius);
	}

	// Strands move in steps of this length, seconds.
	constexpr float kStep = static_cast<float>(BodyFluidsMotion::FixedStep);
	// 9.8 metres per second squared, in game units
	constexpr float kGravity = BodyFluidsMotion::Gravity;
	// Share of its speed fluid in flight loses to the air each second
	constexpr float kDrag = 0.4f;
	constexpr float kViscousRate = 26.0f;
	constexpr float kCohesiveRate = 42.0f;
	constexpr float kCapillaryLength = 0.93f;
	// Stretch limits for hanging threads and loose links outside a jet.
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
	static_assert(kMaxPointsDrawn <= 2048);
	constexpr UINT kSegmentWords = kMaxPointsDrawn * (1 + BodyFluidsContact::PatchStride) + BodyFluidsSurface::MaxWords;

	// Flight capacity, prediction horizon in seconds and maximum skin search radius in game units.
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
	// Stretch limit between settled contacts on skin.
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
	// As it fills it hangs kDripSag of its own radius down.
	constexpr float kDripNub = 0.05f;
	constexpr float kStemRadius = 0.06f;
	constexpr float kDripFeed = 0.44f;
	constexpr float kMaxDripRadius = 0.16f;
	constexpr float kMaxJetBead = 0.12f;
	constexpr float kDripSag = 1.0f;
	constexpr float kDripStem = 0.6f;
	// Skin is taken to go on as it was moving for no longer than this, seconds, since it was last found
	constexpr float kCarryTime = 0.1f;
	// Along a strand lying on skin, fluid runs to wherever it has got lower: this share of what a point holds
	// each second, for each game unit its neighbour lies lower, up to one. So one run gathers what lay beside
	// it, and a line of fluid comes down in a few drops, not as a row of them.
	constexpr float kDrainRate = 0.8f;
	constexpr float kJetDrainRate = 0.17f;
	// A point drained to less than this radius is spent, and a drop gathers to no more than this
	constexpr float kSpentRadius = 0.03f;
	constexpr float kMaxRadius = 0.5f;
	constexpr float kSpentVolume = kSpentRadius * kSpentRadius;
	constexpr float kJetFilmRadius = 1.5f * kSpentRadius;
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

	// A body near an emitter keeps its film and atlas this long, seconds, after they were last of
	// use: the next fluid let out is likely to need them again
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

	struct Tip
	{
		float3 position;  // world
		float3 direction;
	};

	// Where a place is now and which way it faces; none where its character or a node of it is not there
	std::optional<Tip> FindTip(const BodyFluidsClients::Place& a_place)
	{
		float3 position = a_place.position;
		float3 direction = a_place.direction;
		if (a_place.actor) {
			auto* actor = RE::TESForm::LookupByID<RE::Actor>(a_place.actor);
			auto* node = actor ? actor->Get3D(false) : nullptr;
			if (node && !a_place.node.empty())
				node = FindBone(actor, a_place.node.c_str());
			if (!node)
				return std::nullopt;
			position = ToFloat3(node->world * RE::NiPoint3(position.x, position.y, position.z));
			if (a_place.aimFrom.empty())
				direction = ToFloat3(node->world.rotate * RE::NiPoint3(direction.x, direction.y, direction.z));
			else if (const auto* from = FindBone(actor, a_place.aimFrom.c_str()))
				direction = ToFloat3(node->world.translate - from->world.translate);
			else
				return std::nullopt;
		}
		if (direction.Length() < 1e-3f)
			return std::nullopt;
		direction.Normalize();
		return Tip{ position + direction * a_place.offset, direction };
	}

	// A short jet of the default fluid from the right hand, let out through the API as another mod would
	CSBodyFluidsResult FireTest(const RE::Actor* a_actor)
	{
		constexpr CSBodyFluidsPulse pulses[]{ { 0.1f, 0.3f, 110.0f, 0.18f }, { 0.7f, 0.3f, 90.0f, 0.16f, 0.0f, 0.1f }, { 1.3f, 0.3f, 70.0f, 0.14f, 3.0f, 0.1f } };
		CSBodyFluidsEmitterDesc desc{ .struct_size = sizeof(CSBodyFluidsEmitterDesc), .kind = CS_BODY_FLUIDS_JET };
		// Past the fingers: what starts inside the hand stays in it
		desc.place = { .actor = a_actor->GetFormID(), .offset = 14.0f, .node = "NPC R Hand [RHnd]", .aim_from = "NPC R Forearm [RLar]" };
		desc.jet = { pulses, static_cast<uint32_t>(std::size(pulses)) };
		CSBodyFluidsEmitter emitter = 0;
		return CS_GetBodyFluidsAPI(CS_BODY_FLUIDS_VERSION)->start_emitter(&desc, &emitter);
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
	ImGui::Checkbox(T(TKEY("emit"), "Let Other Mods Emit Fluid"), &settings.Emit);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("emit_tooltip"), "Other mods decide when and where fluid is let out. Off, they let out no more. What is already out stays."));
	}

	{
		auto _ = Util::DisableGuard(!settings.Enabled);
		ImGui::Checkbox(T(TKEY("reconstruct_skin"), "Merge Fluid on Skin"), &settings.ReconstructSkin);
		ImGui::SliderFloat(T(TKEY("milkiness"), "Cloudiness"), &settings.Milkiness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("milkiness_tooltip"), "How much thicker parts of the fluid scatter light. Thin edges and trails stay clearer. A fluid that another mod defines has its own."));
		}
		ImGui::SliderFloat(T(TKEY("gloss"), "Gloss"), &settings.Gloss, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("gloss_tooltip"), "How sharp the wet highlight is. The highlight needs Wetness Effects to be installed. A fluid that another mod defines has its own."));
		}
		ImGui::SliderFloat(T(TKEY("relief"), "Relief"), &settings.Relief, 0.0f, kMaxRelief, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("relief_tooltip"), "How strongly the fluid's thickness bends the light. 1 is its real shape, higher exaggerates it."));
		}
	}

	ImGui::SliderFloat(T(TKEY("amount"), "Fluid Amount"), &settings.Amount, 0.0f, kMaxAmount, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("amount_tooltip"), "Scales the amount of fluid in new emissions. Zero prevents new emissions."));
	ImGui::SliderFloat(T(TKEY("jet_amount"), "Jet Volume"), &settings.JetAmount, 0.1f, 1.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("jet_amount_tooltip"), "Scales the volume of new jet pulses after Fluid Amount. At 1x, jets use the full requested volume."));
	ImGui::SliderFloat(T(TKEY("viscosity"), "Viscosity"), &settings.Viscosity, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("cohesion"), "Cohesion"), &settings.Cohesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("skin_adhesion"), "Skin Adhesion"), &settings.SkinAdhesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("surface_adhesion"), "Surface Adhesion"), &settings.SurfaceAdhesion, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp);

	ImGui::Checkbox(T(TKEY("land_anywhere"), "Lands on Anything"), &settings.LandAnywhere);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("land_anywhere_tooltip"), "Fluid that misses bare skin lands on whatever it meets: the floor, a bed, furniture, clothing. On clothing it moves with the character. Off, what misses skin falls out of sight."));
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

	section.Hint(T(TKEY("debug_hint"), "Fire Test Jet lets the default fluid out from the right hand of the character nearest you, or from yours when nobody is near."));
	{
		auto _ = Util::DisableGuard(!settings.Emit || settings.Amount <= 0.0f);
		if (Util::Button(T(TKEY("debug_fire"), "Fire Test Jet"))) {
			const RE::Actor* from = FindNearestActor();
			if (!from)
				from = RE::PlayerCharacter::GetSingleton();
			const bool firing = from && FireTest(from) == CS_BODY_FLUIDS_OK;
			status = firing ? T(TKEY("debug_firing"), "Firing.") : broken ? T(TKEY("debug_broken"), "Strands are off after a device error; see the log.") :
			                                                                T(TKEY("debug_refused"), "Not accepted: no game is running, or too much is being emitted.");
		}
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("debug_clear"), "Remove All Fluid")))
		CS_GetBodyFluidsAPI(CS_BODY_FLUIDS_VERSION)->clear(0);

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
	ImGui::Text(T(TKEY("debug_strands"), "Fluids defined: %zu. Emitters: %zu. Points in the air: %zu, on skin: %zu, on anything else: %zu. Strand draws last frame: %u."), fluids.size(), emitters.size(), flying, lying, elsewhere, strandDrawsLastFrame);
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
	for (auto* shader : { &splatShader, &landShader, &probeShader, &groundShader, &atlasPixelShader, &ownerPixelShader, &transmissionResolve, &surfaceShader })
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
		Roughness(settings.Gloss),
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
	BodyFluidsClients::NewSession();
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

std::unique_ptr<Texture2D> BodyFluids::MakeMap(DXGI_FORMAT a_format, const char* a_name)
{
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = desc.Height = kFilmSize;
	desc.MipLevels = desc.ArraySize = 1;
	desc.Format = a_format;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	auto map = std::make_unique<Texture2D>(desc, a_name);

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = desc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MipLevels = 1;
	map->CreateSRV(srvDesc);
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = desc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	map->CreateUAV(uavDesc);

	const UINT none[4]{};
	globals::d3d::context->ClearUnorderedAccessViewUint(map->uav.get(), none);
	return map;
}

float BodyFluids::Random(float a_min, float a_max)
{
	return std::uniform_real_distribution<float>(a_min, a_max)(random);
}

void BodyFluids::AddSplat(std::vector<Splat>& a_pending, float2 a_center, float a_radius, float a_height)
{
	a_pending.push_back({ a_center, { 1.0f, 0.0f }, a_radius, 1.0f, a_height, 0, Random(0.0f, 100.0f) });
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
		a_pending.push_back({ point, direction, radius * a_toTexture, 1.35f, a_height / kStrandOverlap, 0, 0.0f, 0.0f });

		const float step = kStrandSpacing * radius;
		along += step;
		point += direction * (step * a_toTexture);
		curvature = 0.9f * curvature + Random(-0.06f, 0.06f);
		heading += curvature * step;
	}
	AddSplat(a_pending, point, 1.35f * a_radius * a_toTexture, 3.0f * a_height);
}

void BodyFluids::LaySplash(std::vector<Splat>& a_pending, float2 a_center, float a_heading, std::optional<float> a_down, float a_toTexture)
{
	// Where the strand hits it smears into a pool along the way it was going, and drops spatter round it
	const float2 along{ std::cos(a_heading), std::sin(a_heading) };
	const float pool = Random(0.3f, 0.42f);
	a_pending.push_back({ a_center, along, pool * a_toTexture, Random(1.3f, 1.8f), Random(0.11f, 0.16f), 0, Random(0.0f, 100.0f) });
	a_pending.push_back({ a_center, along, kHaloWidth * pool * a_toTexture, 1.5f, kHaloHeight, 0, Random(0.0f, 100.0f) });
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
	LaySplash(film->pending, testPosition, Random(0.0f, 6.2832f), 1.5708f, 1.0f / kUnitsPerTexture);
	status = T(TKEY("debug_placed_fixed"), "Placed at the fixed spot.");
}

void BodyFluids::UploadFluids()
{
	std::array<FluidLook, CS_BODY_FLUIDS_MAX_FLUIDS> looks{};
	for (size_t i = 0; i < fluids.size(); ++i) {
		const auto& fluid = fluids[i];
		looks[i] = { float3(fluid.color), fluid.density, Roughness(fluid.gloss), fluid.opacity, fluid.flags & CS_BODY_FLUIDS_FLUID_LIGHTENS ? 1.0f : 0.0f };
	}
	if (!fluidLooks) {
		constexpr UINT count = CS_BODY_FLUIDS_MAX_FLUIDS;
		fluidLooks = std::make_unique<StructuredBuffer>(StructuredBufferDesc<FluidLook>(count, true), count, "BodyFluids::Fluids");
		fluidLooks->CreateSRV();
	}
	fluidLooks->Update(looks.data(), sizeof(looks));
}

void BodyFluids::BindFluids(const Film* a_film) const
{
	ID3D11ShaderResourceView* views[2]{ a_film && a_film->kind ? a_film->kind->srv.get() : nullptr, fluidLooks ? fluidLooks->SRV() : nullptr };
	globals::d3d::context->PSSetShaderResources(kKindSlot, 2, views);
}

BodyFluids::Medium BodyFluids::MediumOf(uint32_t a_fluid) const
{
	const auto& fluid = fluids[a_fluid];
	auto scaled = [](float a_setting, float a_own) { return std::clamp(std::clamp(a_setting, 0.25f, 4.0f) * a_own, 0.05f, 8.0f); };
	return { scaled(settings.Viscosity, fluid.viscosity), scaled(settings.Cohesion, fluid.cohesion),
		scaled(settings.SkinAdhesion, fluid.skin_adhesion), scaled(settings.SurfaceAdhesion, fluid.surface_adhesion) };
}

void BodyFluids::PrepareBodies(const RE::Actor* a_actor, const float3& a_place, bool a_evict)
{
	// The nearest bodies get theirs first
	std::vector<std::pair<float, RE::Actor*>> nearby;
	ForEachActor([&](RE::Actor* a_other) {
		const float distance = a_other == a_actor ? 0.0f : float3::Distance(ToFloat3(a_other->GetPosition()), a_place);
		if (a_other->Get3D(false) && distance < kEmitterReach)
			nearby.emplace_back(distance, a_other);
	});
	std::ranges::sort(nearby);
	if (a_evict) {
		const RE::Actor* player = RE::PlayerCharacter::GetSingleton();
		for (const auto& [distance, actor] : nearby)
			if (actor == player || actor == a_actor)
				for (const auto part : kParts)
					GetFilm(actor, part, true);
	}
	for (const auto& [distance, actor] : nearby)
		for (const auto part : kParts)
			GetFilm(actor, part, false);
}

void BodyFluids::StartEmitter(const BodyFluidsClients::Start& a_start)
{
	const float amount = std::clamp(settings.Amount, 0.0f, kMaxAmount);
	const auto tip = FindTip(a_start.place);
	if (broken || !tip || amount == 0.0f) {
		BodyFluidsClients::Report(a_start.emitter, broken || !tip ? CS_BODY_FLUIDS_FAILED : CS_BODY_FLUIDS_DONE, 0.0f, 0.0f);
		return;
	}
	PrepareBodies(RE::TESForm::LookupByID<RE::Actor>(a_start.place.actor), tip->position, true);

	auto& emitter = emitters.emplace_back(a_start);
	emitter.within = CurrentPlace();
	emitter.prepareIn = kPrepareInterval;
	const float width = std::sqrt(amount * (emitter.kind == CS_BODY_FLUIDS_JET ? std::clamp(settings.JetAmount, 0.1f, 1.0f) : 1.0f));
	for (auto& pulse : emitter.pulses)
		pulse.radius *= width;
	emitter.burst.radius_min *= width;
	emitter.burst.radius_max *= width;
	emitter.pool.volume *= amount;
	if (emitter.kind == CS_BODY_FLUIDS_POOL) {
		// Fed from the start, so that the pool is drawn as it fills
		emitter.pourAt = Random(emitter.pool.pour_min, emitter.pool.pour_max);
		NewStrand(emitter);
	}
}

void BodyFluids::EndEmitters(RE::FormID a_actor)
{
	std::erase_if(emitters, [&](const Emitter& a_emitter) {
		if (a_actor && a_emitter.place.actor != a_actor)
			return false;
		BodyFluidsClients::Report(a_emitter.emitter, a_emitter.Done() ? a_emitter.state : CS_BODY_FLUIDS_FAILED, a_emitter.volume, 0.0f);
		return true;
	});
}

void BodyFluids::ClearFluid(RE::FormID a_actor)
{
	EndEmitters(a_actor);
	if (a_actor) {
		std::erase_if(films, [&](const Film& a_film) { return a_film.actor == a_actor; });
		RemovePoints([&](const Point& a_point) { return (a_point.film && !FindFilm(a_point.film)) || (a_point.grounded && a_point.wearer == a_actor); });
		return;
	}
	films.clear();
	strands.clear();
	bodies.clear();
	cast.reset();
	transmission = {};
	stepDebt = 0.0;
	status.clear();
}

void BodyFluids::RemovePoints(const std::function<bool(const Point&)>& a_gone)
{
	for (auto& strand : strands) {
		auto& points = strand.points;
		for (size_t i = points.size(); i-- > 0;) {
			if (!a_gone(points[i]))
				continue;
			if (i > 0)
				points[i - 1].torn = true;
			points.erase(points.begin() + static_cast<std::ptrdiff_t>(i));
		}
	}
}

void BodyFluids::UpdateEmitters(float a_delta)
{
	const uint32_t place = CurrentPlace();
	for (auto& emitter : emitters) {
		if (emitter.Done())
			continue;
		const auto tip = FindTip(emitter.place);
		if (!tip || (!emitter.place.actor && place && emitter.within != place)) {
			emitter.state = CS_BODY_FLUIDS_FAILED;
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

		// Others come near while it runs
		emitter.prepareIn -= a_delta;
		if (emitter.prepareIn <= 0.0f) {
			emitter.prepareIn = kPrepareInterval;
			PrepareBodies(RE::TESForm::LookupByID<RE::Actor>(emitter.place.actor), emitter.tip, false);
		}
	}
	for (const auto& emitter : emitters)
		BodyFluidsClients::Report(emitter.emitter, emitter.state, emitter.volume, emitter.gathered);
	std::erase_if(emitters, [](const Emitter& a_emitter) { return a_emitter.Done(); });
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
				} else if (held && point.hangs) {
					point.position += moved;
					point.sweepStart.reset();
				}
				if (point.spot && (isOwn(point.spot->film) || (!point.spot->film && point.spot->wearer == film.actor)))
					point.spot.reset();
			}
		}
	}
	bodies = std::move(now);
}

const BodyFluids::Emitter* BodyFluids::Pool(const Strand& a_strand) const
{
	const auto pool = std::ranges::find(emitters, a_strand.id, &Emitter::strand);
	return pool != emitters.end() && pool->kind == CS_BODY_FLUIDS_POOL && pool->tipKnown && !a_strand.points.empty() ? &*pool : nullptr;
}

BodyFluids::Strand& BodyFluids::NewStrand(Emitter& a_emitter)
{
	auto& strand = strands.emplace_back();
	strand.id = a_emitter.strand = ++serial;
	strand.seed = Random(0.0f, 100.0f);
	strand.emitter = a_emitter.emitter;
	strand.jet = a_emitter.kind == CS_BODY_FLUIDS_JET;
	return strand;
}

void BodyFluids::MakeRoom()
{
	if (PointCount() < kMaxPoints)
		return;
	const auto idle = std::ranges::find_if(strands, [&](const Strand& a_strand) { return std::ranges::find(emitters, a_strand.id, &Emitter::strand) == emitters.end(); });
	if (idle != strands.end())
		strands.erase(idle);
	else if (const auto fed = std::ranges::find_if(strands, [](const Strand& a_strand) { return !a_strand.points.empty(); }); fed != strands.end())
		fed->points.erase(fed->points.begin());
}

void BodyFluids::Pour(Emitter& a_pool, float a_step)
{
	const float given = a_pool.pool.volume * -std::expm1(-a_pool.pool.rate * a_step);
	a_pool.pool.volume -= given;
	a_pool.gathered += given;
	// Once there is no more to come, the rest pours out
	const bool exhausted = a_pool.pool.volume < kSpentVolume;
	if (exhausted && a_pool.gathered < kSpentVolume) {
		a_pool.state = CS_BODY_FLUIDS_DONE;
		return;
	}
	if (a_pool.pourTo < 0.0f && (a_pool.gathered >= a_pool.pourAt || exhausted)) {
		a_pool.pourTo = exhausted ? 0.0f : kPourLeft * a_pool.gathered;
		a_pool.sinceEmit = kPourInterval;
	}
	a_pool.tipRadius = PoolRadius(a_pool.gathered);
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
	const float radius = std::clamp(kPourWidth * a_pool.tipRadius, kSpentRadius, kMaxRadius);
	auto& point = points.emplace_back();
	point.serial = ++serial;
	point.fluid = a_pool.fluid;
	point.along = along;
	point.position = start;
	point.velocity = a_pool.direction * a_pool.pool.speed + a_pool.tipVelocity;
	point.radius = radius;
	point.hangs = true;
	point.rest = point.hold = a_pool.tipRadius + kPoolLift;
	const float poured = std::min(radius * radius * a_pool.pool.speed * kPourInterval, a_pool.gathered);
	a_pool.gathered -= poured;
	a_pool.volume += poured;
	++emitted;
	if (a_pool.gathered > a_pool.pourTo)
		return;

	// Out: the thread lets go of the pool, which fills again
	a_pool.pourTo = -1.0f;
	a_pool.pourAt = Random(a_pool.pool.pour_min, a_pool.pool.pour_max);
	if (exhausted) {
		a_pool.strand = 0;
		a_pool.state = CS_BODY_FLUIDS_DONE;
	} else
		NewStrand(a_pool);
}

void BodyFluids::Emit(Emitter& a_emitter, float a_step, float a_frameShare)
{
	a_emitter.clock += a_step;
	switch (a_emitter.kind) {
	case CS_BODY_FLUIDS_JET:
		Jet(a_emitter, a_step, a_frameShare);
		break;
	case CS_BODY_FLUIDS_POOL:
		Pour(a_emitter, a_step);
		break;
	case CS_BODY_FLUIDS_BURST:
		Throw(a_emitter, a_frameShare);
		break;
	}
}

void BodyFluids::Jet(Emitter& a_jet, float a_step, float a_frameShare)
{
	const float tick = static_cast<float>(a_jet.jetTick++);
	for (; a_jet.released < a_jet.pulses.size(); ++a_jet.released) {
		const auto& pulse = a_jet.pulses[a_jet.released];
		const float begin = std::round(pulse.start / a_step);
		const float end = std::round((pulse.start + pulse.duration) / a_step);
		if (tick < begin)
			return;
		if (tick >= end) {
			a_jet.strand = 0;
			continue;
		}
		if (pulse.speed == 0.0f)
			return;

		MakeRoom();
		auto strand = std::ranges::find(strands, a_jet.strand, &Strand::id);
		if (strand == strands.end()) {
			NewStrand(a_jet);
			strand = strands.end() - 1;
			a_jet.jetHeading = BodyFluidsJet::Aim(a_jet.HeadingAt(a_frameShare), pulse.azimuth, pulse.deflection);
		}

		const float3 nozzle = a_jet.NozzleAt(a_frameShare);
		const float samples = end - begin;
		const float share = (tick - begin + 0.5f) / samples;
		const float speed = pulse.speed * BodyFluidsJet::LaunchPressure(share);
		const float span = speed * (pulse.duration / samples);
		auto& points = strand->points;
		float along = 0.0f;
		if (!points.empty()) {
			points.back().rest = std::max(0.5f * (points.back().jetSpan + span), kMinRest);
			along = points.back().along + points.back().rest;
		}

		auto& point = points.emplace_back();
		point.serial = ++serial;
		point.fluid = a_jet.fluid;
		point.along = along;
		point.position = nozzle;
		point.velocity = a_jet.jetHeading * (speed * BodyFluidsJet::ExitSpeedRatio(share)) + a_jet.tipVelocity;
		point.radius = pulse.radius;
		point.jetSpan = span;
		point.rupture = BodyFluidsJet::BreakStretch(point.radius, MediumOf(point.fluid).cohesion);
		a_jet.volume += point.Mass();
		++emitted;
		return;
	}
	a_jet.state = CS_BODY_FLUIDS_DONE;
}

void BodyFluids::Throw(Emitter& a_burst, float a_frameShare)
{
	const auto& burst = a_burst.burst;
	const float share = burst.duration > 0.0f ? std::min(a_burst.clock / burst.duration, 1.0f) : 1.0f;
	const auto due = static_cast<size_t>(std::ceil(share * static_cast<float>(burst.count)));
	for (; a_burst.released < due; ++a_burst.released) {
		MakeRoom();
		auto& point = NewStrand(a_burst).points.emplace_back();
		point.serial = ++serial;
		point.fluid = a_burst.fluid;
		point.position = a_burst.NozzleAt(a_frameShare);
		point.radius = Random(burst.radius_min, burst.radius_max);
		// Evenly over the cone
		const float cosine = Random(std::cos(burst.spread), 1.0f);
		const auto heading = BodyFluidsJet::Aim(a_burst.HeadingAt(a_frameShare), Random(0.0f, 6.2832f), std::sqrt(1.0f - cosine * cosine) / cosine);
		point.velocity = heading * Random(burst.speed_min, burst.speed_max) + a_burst.tipVelocity;
		a_burst.volume += Volume(point);
		++emitted;
	}
	a_burst.strand = 0;
	if (a_burst.released >= burst.count)
		a_burst.state = CS_BODY_FLUIDS_DONE;
}

float BodyFluids::Volume(const Point& a_point)
{
	if (a_point.jetSpan > 0.0f)
		return a_point.Mass();
	// On its own it is a ball
	return a_point.radius * a_point.radius * std::max(a_point.rest, 4.0f / 3.0f * a_point.radius);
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
	point.rimSlope = {};
	point.slide = {};
	point.runAxis = {};
	point.releaseTime = 0.0f;
	point.grip = point.dripReserve = 0.0f;
	point.hangs = false;
	point.pendant = false;
	point.bridgeSpan = 0.0f;
	point.skinDraw = -1.0f;
	point.tailAxis = {};
	point.sweepStart.reset();
	point.normal = {};
	if (point.jetSpan > 0.0f) {
		const float volume = point.Mass();
		const float speed = -point.velocity.Dot(spot.normal);
		const float viscosity = MediumOf(point.fluid).viscosity;
		const float wetRadius = BodyFluidsJet::WetRadius(point.radius, speed, viscosity);
		// On skin only the newly swept strip needs wetting. On the ground carry the
		// pressure of the nearest wet neighbour along the incoming strand.
		auto load = [&](const Point& other) {
			if (!Lies(other) || other.film != spot.film || other.normal.Dot(spot.normal) < 0.85f)
				return 0.0f;
			if (film) {
				const float2 d = other.uv - spot.uv;
				const float offset = other.surveyed ? (other.alongU * d.x + other.alongV * d.y).Length() :
				                                       float3::Distance(other.position, point.position);
				return BodyFluidsContact::Unit(1.0f - offset / (1.5f * wetRadius));
			}
			const float gap = float3::DistanceSquared(other.position, point.position);
			return other.impactLoad * std::max(0.0f, 1.0f - gap / 2.25f - other.lain);
		};
		const float before = a_point > 0 ? load(points[a_point - 1]) : 0.0f;
		const float after = a_point + 1 < points.size() ? load(points[a_point + 1]) : 0.0f;
		const float nearby = std::max(before, after);
		point.impactLoad = film ? 1.0f - nearby : volume + nearby;
		// A depth hit on an actor or just beyond a skin seam has no surveyed plane to spread over.
		const bool world = !film && !spot.wearer && !point.film;
		point.impactRadius = world ? BodyFluidsJet::ImpactRadius(point.radius, point.impactLoad, speed, viscosity) : film ? wetRadius : 0.0f;
		point.radius = std::sqrt(volume);
		point.jetSpan = 1.0f;
		point.rupture = 0.0f;
		point.neck = 0.0f;
	}
	Lie(point, spot.normal);
	if (point.jetSpan > 0.0f)
		point.velocity *= 0.36f;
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
	const float radius = point.jetSpan > 0.0f ? BodyFluidsJet::ContactRadius(point.Mass(), point.spread, 0.0f) : point.radius;
	const auto stamp = BodyFluidsContact::CircularFootprint(point.alongU.LengthSquared(), point.alongV.LengthSquared(),
		point.alongU.Dot(point.alongV), radius * BodyFluidsContact::CoatWidth(point.spread, torso));
	if (stamp.radius < 0.75f / kFilmSize || !SplatShader())
		return false;
	// An isolated jet bead may look shallow while still holding enough to move on a tilted surface.
	if (point.jetSpan > 0.0f && point.radius > kJetFilmRadius)
		return false;

	LayTrail(*film, point);
	if (point.jetSpan > 0.0f)
		Deposit(*film, point, point.uv, { stamp.u, stamp.v }, stamp.radius, stamp.stretch, point.Mass());
	else
		film->pending.push_back({ point.uv, { stamp.u, stamp.v }, stamp.radius, stamp.stretch, peak, point.fluid, 0.0f, 0.0f, true, 0.0f, BodyFluidsContact::CoatProfile });
	return true;
}

bool BodyFluids::Joined(const Point& a_point, const Point& a_other)
{
	if (!a_point.film || a_point.film != a_other.film)
		return false;
	const float2 delta = a_other.uv - a_point.uv;
	if (a_point.jetSpan > 0.0f && a_point.surveyed && a_other.surveyed) {
		const float3 from = a_point.alongU * delta.x + a_point.alongV * delta.y;
		const float3 to = a_other.alongU * delta.x + a_other.alongV * delta.y;
		const float3 tangent = (from + to) * 0.5f;
		const float3 separation = a_other.position - a_point.position;
		const float minAlignment = a_point.skinDraw >= 0.0f ? BodyFluidsContact::BendLimit : 0.65f;
		return a_point.normal.Dot(a_other.normal) > minAlignment && from.Dot(to) >= 0.0f &&
		       std::max(from.LengthSquared(), to.LengthSquared()) < kJoinDistance * kJoinDistance &&
		       (separation - tangent).Length() < 0.10f + 0.45f * tangent.Length();
	}
	return delta.Length() < kJoinDistance * a_point.toTexture;
}

float BodyFluids::Apart(const Point& a_point, const Point& a_other)
{
	// On one skin the texture measures it, however the body moves. Over a seam of the texture, between parts
	// or bodies, and to a point in the air, it is between where the two were last known to be.
	if (a_point.jetSpan > 0.0f && a_point.film && a_point.film == a_other.film && a_point.surveyed) {
		const float2 uv = a_other.uv - a_point.uv;
		const float3 from = a_point.alongU * uv.x + a_point.alongV * uv.y;
		if (!a_other.surveyed)
			return from.Length();
		return 0.5f * (from.Length() + (a_other.alongU * uv.x + a_other.alongV * uv.y).Length());
	}
	return Joined(a_point, a_other) ? float2::Distance(a_point.uv, a_other.uv) / a_point.toTexture : float3::Distance(a_point.position, a_other.position);
}

float BodyFluids::Reach(const Point& a_point, const Point& a_next)
{
	// A thread parts by how far it has drawn out, not by this: it is only never longer than a thread can be
	if (a_point.hangs || a_next.hangs)
		return kMaxThread;
	if (!Lies(a_point) && !Lies(a_next)) {
		if (a_point.rupture > 0.0f && a_next.rupture > 0.0f)
			return a_point.rest * std::min(a_point.rupture, a_next.rupture);
		// The narrowest part of a free strand pinches off first
		return BodyFluidsMotion::BreakLength(a_point.rest, std::min(a_point.radius, a_next.radius), BodyFluidsJet::FullRadius, kThinTearStretch, kTearStretch);
	}
	if (!Lies(a_point) || !Lies(a_next))
		return kTearStretch * a_point.rest;
	// Both lie on something. Where no texture measures between them they may be on two parts, two bodies or
	// anything else, with air between: no strand spans that, only what lies side by side holds.
	const float held = kSkinTearStretch * a_point.rest;
	if (!Joined(a_point, a_next))
		return std::min(held, kJoinDistance);
	if (a_point.jetSpan > 0.0f && a_next.jetSpan > 0.0f) {
		const float reach = BodyFluidsJet::SkinReach(a_point.Mass(), a_next.Mass());
		return std::min(a_point.lain, a_next.lain) > 0.12f ? reach : std::max(held, reach);
	}
	return held;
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
	// A free jet parcel still carries its emitted length. Only settled parcels can donate to a hanging thread.
	if (first.rupture > 0.0f || second.rupture > 0.0f || Joined(first, second) || !(Lies(first) || Lies(second)) ||
		length < kMinThread || length > kMaxThread || PointCount() + kMaxThreadPoints > kMaxPoints) {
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
	const bool bridge = fromFirst && toSecond && first.jetSpan > 0.0f && first.film && first.film == second.film && length < kMinThread;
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
		point.fluid = first.fluid;
		point.jetSpan = first.jetSpan;
		point.position = origin + across * at;
		point.velocity = inherited;
		point.radius = std::lerp(first.radius, second.radius, at) * (end ? 0.72f : kThreadRadius);
		if (bridge) {
			point.bridgeSpan = length;
			point.radius = std::min(point.radius, 0.052f * std::sqrt(length));
		}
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
	middle.fluid = first.fluid;
	middle.jetSpan = first.jetSpan;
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
		auto& bend = points[start];
		if (bend.bridgeSpan > 0.0f && start == end && (before || after) && !pooled) {
			const bool bridged = before && after;
			const bool highFirst = before && (!after || Place(points[from]).z >= Place(points[to]).z);
			auto& upper = points[highFirst ? from : to];
			const auto& lower = points[highFirst ? to : from];
			float arc = Apart(upper, bend);
			if (bridged) {
				const float3 offset = BodyFluidsMotion::RimOffset(Place(upper), Place(lower), upper.normal, bend.radius);
				const float3 rim = Place(upper) + offset;
				bend.normal = offset;
				if (bend.age == 0.0f) {
					bend.position = (rim + Place(lower)) * 0.5f;
					points[from].hold = bend.hold = 0.5f * (offset.Length() + float3::Distance(rim, Place(lower)));
				} else {
					const float3 carrier = (Speed(upper) + Speed(lower)) * 0.5f;
					bend.velocity += (carrier - bend.velocity) * -std::expm1(-kViscousRate * MediumOf(bend.fluid).viscosity * a_step);
					BodyFluidsMotion::TautenBridge(bend.position, bend.velocity, rim, Place(lower),
						points[from].hold + bend.hold - offset.Length(), a_step);
					if (const float speed = bend.velocity.Length(); speed > kMaxThreadSpeed)
						bend.velocity *= kMaxThreadSpeed / speed;
				}
				arc = offset.Length() + float3::Distance(rim, bend.position) + Apart(bend, lower);
			}
			const float extendedLength = (before ? points[from].hold : 0.0f) + (after ? bend.hold : 0.0f);
			if (!bridged)
				bend.tail = std::min(bend.tail, std::max(extendedLength - arc, 0.0f));
			const float stretch = std::max(arc, 0.80f * extendedLength) / bend.bridgeSpan;
			if (stretch > 1.65f) {
				if (before)
					points[from].torn = true;
				if (after)
					bend.torn = true;
				bend.DrawTail(Place(upper), BodyFluidsJet::DrawLimit);
				bend.hangs = false;
				bend.age = bend.bridgeSpan = 0.0f;
				bend.sweepStart.reset();
				continue;
			}
			// Let the lower contact peel first. Slack can fall freely until the upper link takes its weight.
			if (bridged && stretch > 1.45f && Place(upper).z - Place(lower).z > 0.25f * bend.bridgeSpan) {
				points[highFirst ? start : from].torn = true;
				bend.DrawTail(Place(lower), BodyFluidsJet::DrawLimit);
				auto& stem = highFirst ? upper : bend;
				stem.hold = arc;
				stem.rest = std::max(stem.rest, arc / kHangStretch);
				continue;
			}
		}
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
	a_point.skinDraw = -1.0f;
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

float BodyFluids::PendantRadius(const Point& a_root, const Point& a_tip)
{
	const float span = float3::Distance(a_root.position, a_tip.position);
	const float mass = a_tip.Mass();
	const auto tip = BodyFluidsContact::PendantSection(1.0f, BodyFluidsJet::PendantLoad(mass), span);
	return BodyFluidsJet::DropRadius(mass, true, span) * std::sqrt(tip.area);
}

bool BodyFluids::SharesRim(const Point& a_donor, const Point& a_root)
{
	return a_donor.fluid == a_root.fluid && a_donor.surveyed && a_root.surveyed &&
	       a_donor.edge == 0.0f && a_root.edge == 0.0f && a_donor.normal.Dot(a_root.normal) >= 0.85f &&
	       Joined(a_donor, a_root);
}

void BodyFluids::Drip(Point& a_point)
{
	// The drop is a strand of its own: a root on the skin where the point lies, and the drop on a stem under
	// it. It starts as next to nothing and fills from the point, so nothing changes all at once.
	const float area = a_point.radius * a_point.radius;
	const bool wetJet = a_point.film && a_point.jetSpan > 0.0f;
	const float reserve = BodyFluidsMotion::DripReserve(area, a_point.grip);
	const float seedArea = wetJet ? kSpentVolume : std::min(kStemRadius * kStemRadius, 0.20f * (area - reserve));
	if (seedArea <= 1e-6f || area < reserve + 2.0f * seedArea)
		return;
	// At a common wet rim, drain into the closest live stem across pulse boundaries.
	if (wetJet) {
		float nearest = BodyFluidsJet::SkinBead(area, a_point.spread).halfWidth;
		for (const auto& strand : strands) {
			if (strand.points.size() < 2)
				continue;
			const auto& root = strand.points[0];
			const auto& tip = strand.points[1];
			if (root.torn || !tip.hangs || !tip.pendant || !SharesRim(a_point, root))
				continue;
			const float distance = Apart(a_point, root);
			if (distance < nearest) {
				nearest = distance;
				a_point.feeds = tip.serial;
			}
		}
		if (a_point.feeds) {
			a_point.sharedFeed = true;
			a_point.dripReserve = reserve;
			return;
		}
	}
	if (PointCount() + 2 > kMaxPoints)
		return;
	a_point.sharedFeed = false;
	Point root = a_point;
	root.serial = ++serial;
	a_point.dripReserve = reserve;
	a_point.radius = std::sqrt(area - 2.0f * seedArea);
	root.radius = std::sqrt(seedArea);
	root.rest = wetJet ? (BodyFluidsJet::PendantLimit + kDripNub) * 1.05f / kTearStretch : kDripStem;
	root.hold = kDripNub;
	root.back = 0.0f;
	root.feeds = 0;
	root.torn = false;
	root.along = 0.0f;
	root.lain = root.trail = root.tail = 0.0f;
	root.trailMass = 0.0f;
	root.releaseTime = 0.0f;
	root.neck = 0.0f;
	root.skinDraw = -1.0f;
	root.impactRadius = 0.0f;
	root.impactLoad = 0.0f;
	root.trailUV = root.uv;
	root.spread = 1.0f;

	Point drop;
	drop.serial = ++serial;
	drop.fluid = a_point.fluid;
	drop.position = Place(a_point) + a_point.normal * kDripNub;
	drop.velocity = Speed(a_point);
	drop.radius = root.radius;
	drop.jetSpan = root.jetSpan;
	drop.along = kDripStem;
	drop.hangs = true;
	drop.pendant = wetJet;
	drop.bendFromTip = (Place(a_point) - drop.position) * 0.5f;
	drop.bendVelocity = drop.velocity;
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
	const bool wetJet = a_point.film && a_point.jetSpan > 0.0f;
	// A tip caught by the same skin can draw fluid across the gap while the wet rims touch.
	if (wetJet && !a_point.sharedFeed && drop && drop->film == a_point.film && !drop->feeds && a_point.edge == 0.0f && drop->edge == 0.0f &&
		drop->position.z < a_point.position.z) {
		const float sourceMass = a_point.Mass();
		const float targetMass = drop->Mass();
		const auto source = BodyFluidsJet::SkinBead(sourceMass, a_point.spread);
		const auto target = BodyFluidsJet::SkinBead(targetMass, drop->spread);
		const float gap = float3::Distance(a_point.position, drop->position);
		const float given = BodyFluidsJet::ContactTransfer(gap, source.halfWidth + target.halfWidth,
			sourceMass - kJetFilmRadius * kJetFilmRadius, kMaxJetBead * kMaxJetBead - targetMass, kDrainRate * a_step / MediumOf(a_point.fluid).viscosity);
		if (given > 1e-8f) {
			a_point.radius = std::sqrt(sourceMass - given);
			drop->radius = std::sqrt(targetMass + given);
			return;
		}
	}
	const float spare = a_point.radius * a_point.radius - a_point.dripReserve;
	const auto index = drop ? drop - points->data() : 0;
	// Done once what is left clings, or the drop has fallen, or lain down again
	if (!Lies(a_point) || !drop || !drop->hangs || index == 0 || (*points)[index - 1].torn) {
		a_point.feeds = 0;
		a_point.sharedFeed = false;
		return;
	}
	auto& stem = (*points)[index - 1];
	if (a_point.sharedFeed) {
		const float reach = BodyFluidsJet::SkinBead(a_point.Mass(), a_point.spread).halfWidth + stem.radius;
		if (!wetJet || !SharesRim(a_point, stem) || Apart(a_point, stem) > reach) {
			a_point.feeds = 0;
			a_point.sharedFeed = false;
			return;
		}
	}
	const float dropArea = drop->radius * drop->radius;
	// One shared neck can draw only the mobile load of one full bead, less its anchored root.
	constexpr float fullBead = kMaxJetBead * kMaxJetBead;
	const float limit = a_point.sharedFeed ?
		fullBead - BodyFluidsMotion::DripReserve(fullBead, a_point.grip) - kSpentVolume :
		kMaxDripRadius * kMaxDripRadius;
	const float capacity = limit - dropArea;
	const auto medium = MediumOf(a_point.fluid);
	if (!a_point.sharedFeed) {
		const float resistance = wetJet ? BodyFluidsJet::NeckResistance(dropArea, std::min(spare, capacity), medium.viscosity) : 1.0f;
		stem.neck += BodyFluidsMotion::NeckRate(drop->radius, medium.viscosity, medium.cohesion) * a_step / resistance;
	}
	if (!a_point.sharedFeed && stem.neck >= 1.0f) {
		if (wetJet) {
			const auto anchor = Place(stem);
			const float span = float3::Distance(anchor, drop->position);
			const auto split = BodyFluidsJet::SplitPendant(dropArea, span, kDripNub, kSpentVolume);
			if (split.retained > 0.0f && anchor.z > drop->position.z && PointCount() < kMaxPoints) {
				Point released = *drop;
				drop->serial = ++serial;
				a_point.feeds = drop->serial;
				const float3 chord = drop->position - anchor;
				const float3 bend = BodyFluidsMotion::PendantBend(chord, drop->bendFromTip);
				drop->position = anchor + chord * split.fraction + bend * (4.0f * split.fraction * (1.0f - split.fraction));
				drop->velocity = float3::Lerp(Speed(stem), drop->velocity, split.fraction);
				drop->bendFromTip = (anchor - drop->position) * 0.5f + bend * (split.fraction * split.fraction);
				drop->bendVelocity = float3::Lerp(Speed(stem), drop->bendVelocity, split.fraction);
				drop->sweepStart.reset();
				drop->radius = std::sqrt(split.retained);
				drop->spot.reset();
				drop->torn = true;
				stem.neck = split.draw;
				stem.hold = span * split.fraction;
				released.radius = std::sqrt(dropArea - split.retained);
				released.DrawTail(drop->position, BodyFluidsJet::PendantLimit);
				released.hangs = false;
				released.torn = true;
				released.age = 0.0f;
				released.spot.reset();
				released.sweepStart.reset();
				points->push_back(released);
				return;
			}
			drop->DrawTail(anchor, BodyFluidsJet::PendantLimit);
			drop->sweepStart.reset();
			drop->spot.reset();
		}
		stem.torn = true;
		a_point.feeds = 0;
		return;
	}
	// A fed stem takes its length from necking instead of compounding free-thread creep.
	if (wetJet && !a_point.sharedFeed)
		stem.hold = kDripNub + BodyFluidsJet::PendantLength(stem.neck, drop->radius);
	const float rate = (wetJet ? 2.5f : kDripFeed) / medium.viscosity;
	const float given = std::min(spare * -std::expm1(-rate * a_step), capacity);
	if (given <= 0.0f)
		return;
	a_point.radius = std::sqrt(a_point.radius * a_point.radius - given);
	drop->velocity = BodyFluidsMotion::MixedVelocity(drop->velocity, dropArea, Speed(a_point), given);
	drop->radius = std::sqrt(dropArea + given);
	if (!wetJet)
		stem.hold = std::max(stem.hold, kDripSag * drop->radius);
}

void BodyFluids::WetLink(Point& a_first, Point& a_second)
{
	const float2 path = a_second.uv - a_first.uv;
	const auto& u = a_first.alongU;
	const auto& v = a_first.alongV;
	const float3 tangent = u * path.x + v * path.y;
	const float distance = tangent.Length();
	const bool thinning = a_first.skinDraw >= BodyFluidsJet::FilmTransfer;
	const float width = std::min(a_first.radius, a_second.radius) * (thinning ? 0.55f : 1.0f);
	if (distance < 3.0f * width || distance > (thinning ? kMinThread : BodyFluidsJet::SkinReach(a_first.Mass(), a_second.Mass())))
		return;
	auto* film = FindFilm(a_first.film);
	if (!film || !SplatShader())
		return;
	const float3 axis = tangent / distance;
	const float length = 0.5f * distance + width;
	const auto stamp = BodyFluidsContact::StreakFootprint(u.LengthSquared(), v.LengthSquared(), u.Dot(v),
		u.Dot(axis), v.Dot(axis), width, length);
	if (stamp.radius <= 0.0f)
		return;
	const float share = std::min(0.12f * width * width, 0.5f * BodyFluidsContact::JetMean * width * length * 0.035f);
	Deposit(*film, a_first, a_first.uv + path * 0.5f, { stamp.u, stamp.v }, stamp.radius, stamp.stretch, 2.0f * share);
	a_first.radius = std::sqrt(a_first.Mass() - share);
	a_second.radius = std::sqrt(a_second.Mass() - share);
}

void BodyFluids::Deposit(Film& a_film, const Point& a_point, float2 a_center, float2 a_axis, float a_radius, float a_stretch, float a_mass)
{
	const float fallbackArea = 1.0f / (a_point.toTexture * a_point.toTexture);
	const float chartArea = a_point.alongU.Cross(a_point.alongV).Length();
	const float area = chartArea > 0.1f * fallbackArea ? chartArea : fallbackArea;
	const bool jet = a_point.jetSpan > 0.0f;
	const float mean = jet ? BodyFluidsContact::JetMean : 0.4f;
	if (jet)
		a_radius = std::max(a_radius, 1.0f / kFilmSize);
	const float skirt = BodyFluidsContact::FilmSkirt * a_radius;
	const float integral = std::numbers::pi_v<float> * mean * skirt * skirt * a_stretch;
	const float volume = jet ? std::numbers::pi_v<float> * a_mass : a_mass;
	const float height = volume / (area * integral);
	a_film.pending.push_back({ a_center, a_axis, a_radius, a_stretch, height, a_point.fluid, 0.0f, 0.0f, false, 0.0f, jet ? BodyFluidsContact::JetProfile : 0u });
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
	float2 axis = segment ? path / length : float2(1.0f, 0.0f);
	float radius = width, elongation = stretch;
	if (a_point.jetSpan > 0.0f) {
		const auto& u = a_point.alongU;
		const auto& v = a_point.alongV;
		const float3 delta = u * path.x + v * path.y;
		const float distance = delta.Length();
		const float3 direction = delta / std::max(distance, 1e-5f);
		const float across = std::max(a_point.radius, std::sqrt(a_point.trailMass / (BodyFluidsContact::JetMean * 0.045f)));
		const auto stamp = BodyFluidsContact::StreakFootprint(u.LengthSquared(), v.LengthSquared(), u.Dot(v),
			u.Dot(direction), v.Dot(direction), across, 0.5f * distance + across);
		if (stamp.radius > 0.0f) {
			axis = { stamp.u, stamp.v };
			radius = stamp.radius;
			elongation = stamp.stretch;
		}
	}
	Deposit(a_film, a_point, a_point.trailUV + path * 0.5f, axis, radius, elongation, std::exchange(a_point.trailMass, 0.0f));
	a_point.trail = 0.0f;
	a_point.trailUV = a_point.uv;
}

void BodyFluids::Cross(Point& a_point, Film& a_film, const Landing& a_found, const float3& a_camera, float a_read)
{
	if (auto* previous = FindFilm(a_point.film))
		LayTrail(*previous, a_point);
	a_point.edge = 0.0f;
	a_point.film = a_film.id;
	a_point.runAxis = {};
	a_point.uv = { a_found.uv[0], a_found.uv[1] };
	a_point.position = float3(a_found.position) + a_camera;
	ReadSkin(a_point, a_found);
	a_point.normalU = a_point.normalV = {};
	a_point.rimSlope = {};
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

void BodyFluids::Creep(Point& a_point, float a_step, bool a_anchor)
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
	const bool wetJet = a_point.film && a_point.jetSpan > 0.0f;
	const float spreadTime = wetJet ? 0.10f : kSpreadTime;
	const float maxSpread = wetJet ? BodyFluidsJet::SkinSpread : kMaxSpread;
	a_point.spread = 1.0f + (maxSpread - 1.0f) * (1.0f - std::exp(-a_point.lain / spreadTime));
	if (!a_point.surveyed)
		return;

	// Keep the donor and stem together until the suspended tip breaks free.
	if (wetJet && (a_anchor || a_point.feeds)) {
		a_point.velocity = {};
		a_point.slide = {};
		a_point.tail *= std::exp(-a_step / kTailLag);
		a_point.releaseTime = 0.0f;
		return;
	}

	const auto medium = MediumOf(a_point.fluid);
	const float adhesion = (a_point.film ? medium.skinAdhesion : medium.surfaceAdhesion) * (a_point.wearer ? 1.6f : 1.0f);
	if (wetJet && a_point.impactRadius > 0.0f) {
		// The first survey still has the tangential impact velocity, before surface drag.
		const float speed = a_point.velocity.Length();
		const float width = a_point.impactRadius;
		const float length = width + std::min(2.0f * width, speed * kStep);
		const auto direction = a_point.velocity / std::max(speed, 1e-5f);
		const auto& u = a_point.alongU;
		const auto& v = a_point.alongV;
		const auto stamp = BodyFluidsContact::StreakFootprint(u.LengthSquared(), v.LengthSquared(), u.Dot(v),
			u.Dot(direction), v.Dot(direction), width, length);
		if (auto* film = FindFilm(a_point.film); film && a_point.impactLoad > 0.0f && stamp.radius > 0.0f && SplatShader()) {
			const float mass = a_point.Mass();
			// Wet the surface once. Excess stays in the strand to run or feed a drip.
			const float deposited = std::min(0.20f * mass, BodyFluidsContact::JetMean * width * length * 0.014f * a_point.impactLoad);
			Deposit(*film, a_point, a_point.uv, { stamp.u, stamp.v }, stamp.radius, stamp.stretch, deposited);
			a_point.radius = std::sqrt(mass - deposited);
		}
		a_point.impactRadius = 0.0f;
	}
	const BodyFluidsMotion::Contact material{ wetJet ? BodyFluidsJet::SkinDrag * medium.viscosity : medium.viscosity, adhesion,
		a_point.film ? 0.08f : a_point.wearer ? 0.35f : 0.16f, wetJet ? 2.5f : 1.30f };
	const float3 normalChange = a_point.normalU * a_point.slide.x + a_point.normalV * a_point.slide.y;
	float3 force = BodyFluidsMotion::CurvedForce(float3(0.0f, 0.0f, -kGravity) - a_point.carrierAcceleration,
		a_point.normal, a_point.velocity, normalChange);
	if (wetJet)
		force += BodyFluidsMotion::Tangent(a_point.rimSlope, a_point.normal) * kGravity;
	a_point.carrierAcceleration *= std::exp(-8.0f * a_step);
	const auto bead = wetJet ? BodyFluidsJet::SkinBead(a_point.Mass(), a_point.spread) :
	                           BodyFluidsJet::Bead{ a_point.radius / a_point.spread, a_point.radius, 0.0f };
	const float height = bead.depth;
	a_point.grip = BodyFluidsMotion::Grip(a_point.grip, a_point.velocity.Length(), height, a_step);
	const float support = wetJet ? BodyFluidsJet::SupportedLoad(a_point.normal.z, kGravity) : 0.0f;
	const float outward = a_point.feeds ? 0.0f : force.Dot(a_point.normal) - support;
	a_point.releaseTime = BodyFluidsMotion::PeelDose(a_point.releaseTime, outward, bead.load, a_point.spread, adhesion, a_point.grip, a_step);
	a_point.velocity = BodyFluidsMotion::SurfaceVelocity(a_point.velocity, a_point.normal, force, height, material, a_point.grip, a_step);
	const float speed = a_point.velocity.Length();
	// The deposited film keeps the older path. Only the local tip can still
	// follow the current tangent around a turn.
	const float tailLimit = wetJet ? std::min(kMaxTail, 1.5f * bead.halfWidth) : kMaxTail;
	const float extension = (std::min(kTailTime * speed, tailLimit) - a_point.tail) * std::min(a_step / kTailLag, 1.0f);
	a_point.tail = std::min(tailLimit, a_point.tail + (wetJet ? std::min(extension, speed * a_step) : extension));

	const float3 displacement = a_point.velocity * a_step;
	a_point.position += displacement;
	if (a_point.wearer && a_point.bone)
		a_point.local = a_point.bone->world.Invert() * RE::NiPoint3(a_point.position.x, a_point.position.y, a_point.position.z);
	if (!a_point.film)
		return;
	a_point.slide = BodyFluidsMotion::TextureVelocity(a_point.velocity, a_point.alongU, a_point.alongV);
	if (wetJet)
		a_point.runAxis = BodyFluidsMotion::RunAxis(a_point.runAxis, a_point.slide, a_point.alongU, a_point.alongV, speed, a_step);
	a_point.uv += a_point.slide * a_step;
	const float moved = speed * a_step;
	const float area = a_point.radius * a_point.radius;
	if (wetJet)
		a_point.radius = BodyFluidsJet::SlidingRadius(a_point.radius, speed, a_step);
	else
		a_point.radius *= std::exp(-moved / kRunLength);
	a_point.trailMass += area - a_point.radius * a_point.radius;
	a_point.trail += moved;
	if (a_point.trail > kTrailWidth * a_point.radius)
		if (auto* film = FindFilm(a_point.film))
			LayTrail(*film, a_point);
}

bool BodyFluids::MergeAdjacent(Point& a_first, Point& a_second)
{
	const bool ground = a_first.grounded && a_second.grounded && !a_first.wearer && !a_second.wearer &&
	                    a_first.place == a_second.place && a_first.impactRadius > 0.0f && a_second.impactRadius > 0.0f;
	if (a_first.torn || (!ground && !Joined(a_first, a_second)) || !a_first.surveyed || !a_second.surveyed || a_first.feeds || a_second.feeds ||
		a_first.edge > 0.0f || a_second.edge > 0.0f || std::min(a_first.lain, a_second.lain) < 0.12f ||
		a_first.normal.Dot(a_second.normal) < (ground ? 0.995f : 0.85f) || (a_first.velocity - a_second.velocity).LengthSquared() > 0.25f)
		return false;
	const float distance = Apart(a_first, a_second);
	const float first = a_first.radius * a_first.radius, second = a_second.radius * a_second.radius;
	const bool overlap = ground ? distance < 0.5f * std::min(a_first.impactRadius, a_second.impactRadius) &&
	                                  std::abs((a_first.position - a_second.position).Dot(a_first.normal)) < kMinRest :
	                              BodyFluidsMotion::ContactOverlap(distance, a_first.radius, a_second.radius);
	// Keep overflow mobile when one bead already holds a full pendant drop.
	const float capacity = a_first.film && a_first.jetSpan > 0.0f ? kMaxJetBead : kMaxRadius;
	if (!overlap || first + second > capacity * capacity || first + second < 1e-8f)
		return false;
	if (a_first.film && a_first.jetSpan > 0.0f) {
		if (distance > std::min(a_first.radius, a_second.radius) || a_first.normal.Dot(a_second.normal) < 0.95f)
			return false;
		if (auto* film = FindFilm(a_first.film)) {
			LayTrail(*film, a_first);
			LayTrail(*film, a_second);
		}
	}
	const float weight = second / (first + second);
	a_first.velocity = BodyFluidsMotion::Tangent(BodyFluidsMotion::MixedVelocity(a_first.velocity, first, a_second.velocity, second), a_first.normal);
	a_first.carried = BodyFluidsMotion::MixedVelocity(a_first.carried, first, a_second.carried, second);
	a_first.grip = std::lerp(a_first.grip, a_second.grip, weight);
	a_first.carrierAcceleration = BodyFluidsMotion::MixedVelocity(a_first.carrierAcceleration, first, a_second.carrierAcceleration, second);
	a_first.uv += (a_second.uv - a_first.uv) * weight;
	a_first.runAxis += (a_second.runAxis - a_first.runAxis) * weight;
	if (a_first.jetSpan > 0.0f)
		a_first.trailUV = a_first.uv;
	a_first.position += (a_second.position - a_first.position) * weight;
	a_first.radius = std::sqrt(first + second);
	if (ground)
		a_first.impactRadius = std::max(a_first.impactRadius, a_second.impactRadius);
	a_first.impactLoad = std::max(a_first.impactLoad, a_second.impactLoad);
	a_first.trailMass += a_second.trailMass;
	a_first.rest = a_second.rest > 0.0f ? a_second.rest + distance * (1.0f - weight) : 0.0f;
	a_first.torn = a_second.torn;
	a_first.skinDraw = a_second.skinDraw;
	return true;
}

void BodyFluids::Step(float a_step, float a_frameShare)
{
	clock += a_step;
	for (auto& emitter : emitters)
		if (emitter.tipKnown && !emitter.Done())
			Emit(emitter, a_step, a_frameShare);
	for (auto& strand : strands)
		for (auto& point : strand.points)
			if (point.feeds)
				Feed(point, a_step);

	std::vector<uint32_t> drips;
	for (auto& strand : strands) {
		auto& points = strand.points;
		if (points.empty())
			continue;
		const auto medium = MediumOf(points.front().fluid);
		for (size_t i = 0; i + 1 < points.size(); ++i) {
			auto& here = points[i];
			auto& next = points[i + 1];
			if (here.torn || !Joined(here, next))
				continue;
			// Creep clears the impact radius after the first survey.
			if ((here.impactRadius > 0.0f || next.impactRadius > 0.0f) && here.surveyed && next.surveyed &&
				here.jetSpan > 0.0f && next.jetSpan > 0.0f && here.edge == 0.0f && next.edge == 0.0f && !here.feeds && !next.feeds)
				WetLink(here, next);
			if (here.normal.Dot(next.normal) < 0.85f)
				continue;
			BodyFluidsMotion::ExchangeViscosity(here.velocity, here.radius * here.radius, next.velocity, next.radius * next.radius, kViscousRate * medium.viscosity, a_step);
		}

		// What is in the air moves on, and a thread pulls where it is drawn taut; whatever it lies on holds what
		// lies there, and a pool what oozes out of it, as one more particle that stays where it is put
		const auto* pool = Pool(strand);
		// A fed drip keeps the root and tip adjacent for mass transfer. Split only its solver link.
		const bool flexible = points.size() >= 2 && !points[0].torn && points[0].film && points[1].pendant && points[1].hangs;
		particleScratch.resize(points.size());
		linkScratch.clear();
		auto bridge = [&](size_t i) {
			return points[i].bridgeSpan > 0.0f && i > 0 && i + 1 < points.size() &&
			       !points[i - 1].torn && !points[i].torn && Lies(points[i - 1]) && Lies(points[i + 1]);
		};
		for (size_t i = 0; i < points.size(); ++i) {
			const auto& point = points[i];
			particleScratch[i] = { Place(point), Lies(point) || bridge(i) ? 0.0f : 1.0f / std::max(point.Mass(), 1e-4f), Speed(point), point.hangs ? kThreadDrag : kDrag };
			if (flexible && i == 0)
				continue;
			if (i + 1 < points.size() && !point.torn && (point.hangs || points[i + 1].hangs) && !bridge(i) && !bridge(i + 1))
				linkScratch.push_back({ static_cast<uint32_t>(i), static_cast<uint32_t>(i + 1), point.hold, kThreadStiff });
		}
		const size_t ordinaryLinks = linkScratch.size();
		if (flexible) {
			const auto& tip = points[1];
			const auto middle = static_cast<uint32_t>(points.size());
			const float half = 0.5f * points[0].hold;
			// A fed stem carries more of its mass above the tip than a depleted one.
			const float tipShare = std::lerp(0.55f, 0.28f, BodyFluidsJet::PendantLoad(tip.Mass()));
			const float inverseMass = particleScratch[1].freedom;
			particleScratch[1].drag = 0.55f * kThreadDrag;
			particleScratch[1].freedom = inverseMass / tipShare;
			particleScratch.push_back({ tip.position + tip.bendFromTip, inverseMass / (1.0f - tipShare), tip.bendVelocity, particleScratch[1].drag });
			linkScratch.push_back({ 0, middle, half, kThreadStiff });
			linkScratch.push_back({ middle, 1, half, kThreadStiff });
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
			linkScratch[i].stiffness = BodyFluidsMotion::ConstraintStiffness(rate * medium.cohesion, interval, kThreadPasses);
		}
		for (int tick = 0; tick < substeps; ++tick) {
			for (size_t i = 0; i + 1 < points.size(); ++i) {
				const auto& first = points[i];
				const auto& second = points[i + 1];
				if (!first.torn && !Lies(first) && !Lies(second))
					BodyFluidsMotion::ExchangeViscosity(particleScratch[i].velocity, first.Mass(),
						particleScratch[i + 1].velocity, second.Mass(), kViscousRate * medium.viscosity, interval);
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
				if (const float speed = velocity.Length(); particleScratch[end].freedom > 0.0f && speed > kMaxThreadSpeed)
					velocity *= kMaxThreadSpeed / speed;
			}
		}
		if (flexible) {
			points[1].bendFromTip = particleScratch.back().position - particleScratch[1].position;
			points[1].bendVelocity = particleScratch.back().velocity;
		}
		// Only ordinary links creep. Feed controls the length of the two half-links.
		for (const auto& link : hanging.first(flexible ? ordinaryLinks : hanging.size()))
			points[link.first].hold = std::max(link.length, float3::Distance(particleScratch[link.first].position, particleScratch[link.second].position) / kThreadYield);

		for (size_t i = 0; i < points.size(); ++i) {
			auto& point = points[i];
			if (Lies(point)) {
				const bool anchors = (i > 0 && !points[i - 1].torn && points[i - 1].hangs) ||
					(i + 1 < points.size() && !point.torn && points[i + 1].hangs);
				Creep(point, a_step, anchors);
				if (point.releaseTime >= BodyFluidsMotion::ReleaseDose && !point.feeds && !anchors) {
					drips.push_back(point.serial);
					point.releaseTime = 0.0f;
				}
				continue;
			}
			if ((!point.hangs || point.pendant) && !point.sweepStart) {
				point.sweepStart = point.position;
				point.sweepTime = clock - a_step;
			}
			const float3 before = point.position;
			point.position = particleScratch[i].position;
			point.velocity = particleScratch[i].velocity;
			point.age += a_step;
			if (!point.hangs && point.jetSpan > 0.0f && point.rupture == 0.0f && point.tail > kMinTail) {
				point.tail *= std::exp(-3.5f * medium.cohesion * a_step / medium.viscosity);
				if (point.tailAxis.LengthSquared() > 0.0f && point.velocity.LengthSquared() > 1e-8f) {
					const float follow = -std::expm1(-12.0f * a_step / medium.viscosity);
					point.tailAxis += (point.velocity / point.velocity.Length() - point.tailAxis) * follow;
					point.tailAxis.Normalize();
				}
			}
			if (!point.spot || clock < point.spot->time)
				continue;
			// A short gap can close before a dangling thread's normal settling delay.
			if (point.hangs && point.pendant && i > 0) {
				auto& root = points[i - 1];
				const auto& hit = *point.spot;
				const float radius = PendantRadius(root, point);
				if (BodyFluidsMotion::TouchesBelow(root.position, before, point.position, hit.position, hit.normal, radius, hit.swept)) {
					Land(points, i);
					if (Lies(point))
						root.torn = true;
				} else {
					point.spot.reset();
				}
				continue;
			}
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
			if (!point.torn && point.surveyed && next.surveyed && !point.feeds && !next.feeds && Joined(point, next)) {
				const float2 uvOffset = next.uv - point.uv;
				const float3 separation = point.alongU * uvOffset.x + point.alongV * uvOffset.y;
				const float capillary = 0.024f * medium.cohesion * (1.0f / std::max(point.radius, kSpentRadius) - 1.0f / std::max(next.radius, kSpentRadius));
				const float drop = capillary - separation.z;
				auto& from = drop > 0.0f ? point : next;
				auto& to = drop > 0.0f ? next : point;
				const float fromArea = from.radius * from.radius;
				const float toArea = to.radius * to.radius;
				const float waist = (1.0f - BodyFluidsContact::Pinch(point.skinDraw)) * (1.0f - BodyFluidsContact::Retract(point.skinDraw));
				const float rate = (strand.jet ? kJetDrainRate * waist * waist : kDrainRate) / medium.viscosity;
				const float depth = from.jetSpan > 0.0f ? BodyFluidsJet::SkinBead(from.Mass(), from.spread).depth : from.radius / from.spread;
				const float flow = BodyFluidsMotion::SurfaceFlow(std::abs(drop), std::max(separation.Length(), kMinRest), depth,
					medium.skinAdhesion, from.grip);
				const float capacity = to.jetSpan > 0.0f ? kMaxJetBead : kMaxRadius;
				const float given = std::min((-std::expm1(-rate * flow * a_step)) * fromArea,
					std::max(capacity * capacity - toArea, 0.0f));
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
			auto& point = points[i - 1];
			auto& next = points[i];
			if (point.torn || point.rest <= 0.0f)
				continue;
			// Preserve extension through compression and breakup until each parcel lands.
			if (point.rupture > 0.0f && next.rupture > 0.0f) {
				const float strain = std::min(float3::Distance(point.position, next.position) / point.rest - 1.0f, 3.0f);
				point.neck = std::max(point.neck, strain);
				next.neck = std::max(next.neck, strain);
			}
			const bool wetPair = point.jetSpan > 0.0f && point.film && next.film && point.surveyed && next.surveyed;
			const bool connected = wetPair && Joined(point, next);
			if (connected && next.jetSpan > 0.0f && std::min(point.lain, next.lain) > 0.12f) {
				const float span = Apart(point, next);
				const float width = std::min(point.radius, next.radius);
				if (span < kMinThread && width >= kSpentRadius && (point.skinDraw >= 0.0f || span <= Reach(point, next))) {
					const float prior = std::max(0.0f, point.skinDraw);
					point.skinDraw = BodyFluidsJet::DrawSkinLink(prior, span, width, point.normal.Dot(next.normal), medium.viscosity, medium.cohesion, a_step);
					if (prior < BodyFluidsJet::FilmTransfer && point.skinDraw >= BodyFluidsJet::FilmTransfer && !point.feeds && !next.feeds)
						WetLink(point, next);
					point.torn = point.skinDraw >= 1.0f;
					continue;
				}
			}
			if (wetPair && !connected) {
				// A continuous jet can span an overhang without wetting the intervening surface.
				const float3 gap = Place(next) - Place(point);
				const float distance = gap.Length();
				const bool fresh = std::max(point.lain, next.lain) < 0.12f && point.film == next.film;
				if (fresh && distance > 0.35f && distance < kMinThread && point.normal.Dot(next.normal) > 0.15f &&
					std::max(point.normal.Dot(gap), -next.normal.Dot(gap)) > 0.15f * distance &&
					Apart(point, next) < 2.0f * distance && std::min(point.radius, next.radius) > kJetFilmRadius && PointCount() < kMaxPoints)
					Hang(strand, i - 1, 0.0f, 1.0f);
				else
					points[i - 1].torn = true;
				continue;
			}
			if (point.hangs || next.hangs) {
				// A thread parts where it has drawn out too thin, or its ends have come too far apart to be
				// one. Grown long, it has one more point.
				if (point.hold > kTearStretch * point.rest || float3::Distance(point.position, next.position) > kMaxThread)
					Snap(strand, i - 1);
				// A feeding root must stay adjacent to the tip it controls.
				else if (point.hold > 1.5f * kThreadSpacing && point.bridgeSpan == 0.0f && next.bridgeSpan == 0.0f &&
				         !(point.film && point.jetSpan > 0.0f && point.neck > 0.0f) && PointCount() < kMaxPoints)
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
			auto& fragment = points[i];
			if (fragment.rupture > 0.0f && (fragment.torn || (i + 1 == points.size() && !fed))) {
				const float length = BodyFluidsJet::FragmentLength(fragment.jetSpan, fragment.neck);
				if (i == 0 || points[i - 1].torn)
					fragment.tail = std::min(kMaxTail, length);
				else if (i == 1 || points[i - 2].torn || Lies(points[i - 1])) {
					const auto& front = points[i - 1];
					const float extra = front.rupture > 0.0f ? 0.5f * front.jetSpan : 0.0f;
					fragment.tail = std::clamp(length + extra - Apart(front, fragment), 0.0f, kMaxTail);
				} else
					fragment.tail = 0.0f;
			}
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
				flight.radius = std::min(point.radius, kLandRadius);
				if (point.hangs && point.pendant && i > 0)
					flight.radius = PendantRadius(points[i - 1], point);
				start = point.position - camera;
				velocity = point.velocity;
				velocity.z -= point.hangs && !point.pendant ? kHangFall : 0.0f;
				if ((!point.hangs || point.pendant) && point.sweepStart) {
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
	const float3 padding(kLandRadius);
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
		record.groundTime = point.jetSpan > 0.0f && point.radius > kJetFilmRadius ?
		                         BodyFluidsJet::SkinBead(point.Mass(), point.spread).halfWidth : 0.0f;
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
		const Profiler::ScopedPass timing(*globals::profiler, searching ? "BodyFluids::LandingAtlas" : "BodyFluids::LandingProbe");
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
		const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::GroundSweep");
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
		// Fluid that comes out through skin before it goes in through any began inside that body, and stays there.
		// A thread only hangs through it.
		if (!point->hangs && record.exit != kNowhere && (record.entry == kNowhere || time(record.exit) < time(record.entry)) &&
			(!other || start + time(record.exit) <= other->time)) {
			const auto* inside = film(record.exit) < sent.films.size() ? FindFilm(sent.films[film(record.exit)]) : nullptr;
			const auto strand = std::ranges::find_if(strands, [&](const Strand& a_strand) { return &a_strand.points == points; });
			if (inside && strand != strands.end())
				BodyFluidsClients::ReportAbsorbed(strand->emitter, Volume(*point), inside->actor);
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
		point->rimSlope = float3(record.rimSlope);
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

	const bool reconstruct = settings.ReconstructSkin && surfaceShader.made && debugView != DebugView::Particles;
	std::vector<BodyFluidsSurface::Bounds> bounds(reconstruct ? kMaxPointsDrawn : 0);
	pointScratch.assign(kMaxPointsDrawn, {});
	segmentScratch.assign(kMaxPointsDrawn, 0);
	std::vector<std::vector<uint32_t>> lists(films.size() + 1);
	uint32_t count = 0;
	for (const auto& strand : strands) {
		const auto& points = strand.points;
		const auto feeder = std::ranges::find(emitters, strand.id, &Emitter::strand);
		const bool fed = feeder != emitters.end() && feeder->tipKnown;
		const size_t shown = points.size() + (fed ? 1 : 0);
		auto runs = [&](size_t a_point) {
			const auto& point = points[a_point];
			if (point.tail <= kMinTail || point.grounded)
				return point.tail > kMinTail;
			// The wet footprint carries the run. A second segment would fold back over the leading edge.
			if (point.jetSpan <= 0.0f || point.film)
				return false;
			return point.tailAxis.LengthSquared() > 0.0f || (!point.hangs && point.velocity.LengthSquared() > 1e-8f);
		};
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
			return Joined(here, next) && (here.jetSpan > 0.0f || !here.surveyed || !next.surveyed || here.normal.Dot(next.normal) > 0.35f);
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
				if (!points.empty() && points.back().rupture > 0.0f)
					out.radius = BodyFluidsJet::FlightRadius(points.back().radius, 0.0f);
				out.flags = kPointLast | (points.empty() ? kPointFirst : 0) | (feeder->fluid << BodyFluidsContact::FluidShift);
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
			const float3 run = point.tailAxis.LengthSquared() > 0.0f ? point.tailAxis : (speed > 1e-4f ? point.velocity / speed : point.downhill);
			const float2 uvRun = speed > 1e-4f ? point.slide / speed : float2();
			out.position = point.position + point.velocity * renderStep - camera;
			out.radius = point.radius * width;
			if (point.rupture > 0.0f) {
				out.radius = BodyFluidsJet::FlightRadius(point.radius, point.neck);
			} else if (point.bridgeSpan > 0.0f && point.hangs && (!starts || !ends)) {
				const float arc = (starts ? 0.0f : Apart(points[i - 1], point)) + (ends ? 0.0f : Apart(point, points[i + 1])) + point.tail;
				out.radius = std::sqrt(point.Mass() / std::max(arc, 1e-4f));
				out.normal = point.normal;
			} else if (point.jetSpan > 0.0f && !Lies(point) && ends) {
				float length = point.hangs && !starts ? Apart(point, points[i - 1]) : (before ? point.tail : 0.0f);
				if (point.pendant && point.hangs && !starts) {
					const float3 chord = point.position - points[i - 1].position;
					out.normal = BodyFluidsMotion::PendantBend(chord, point.bendFromTip);
					length = std::sqrt(chord.LengthSquared() + 4.0f * out.normal.LengthSquared());
				}
				out.radius = BodyFluidsJet::DropRadius(point.Mass(), point.hangs, length);
			}
			// What runs is narrower and stands higher than what lies still
			const bool skinJet = point.jetSpan > 0.0f && point.film;
			out.spread = skinJet ? point.spread : std::lerp(point.spread, 1.0f, point.tail / kMaxTail);
			const bool compactJet = point.jetSpan > 0.0f && (point.film || (point.grounded && point.impactRadius == 0.0f));
			if (compactJet) {
				// A tapered tail shares the bead's volume with the connected run.
				const bool fromSkin = skinJet && !starts && points[i - 1].film;
				const bool toSkin = skinJet && !ends && i + 1 < points.size() && points[i + 1].film;
				const float left = fromSkin ? BodyFluidsContact::Ease(points[i - 1].skinDraw) : 1.0f;
				const float right = toSkin ? BodyFluidsContact::Ease(point.skinDraw) : 1.0f;
				const float tailShare = skinJet ? std::max(left, right) : float(before || after);
				if (skinJet)
					out.skinRun = point.runAxis * (tailShare * point.tail);
				float runLength = 0.0f;
				if (fromSkin)
					runLength += 0.5f * (1.0f - left) * Apart(point, points[i - 1]);
				if (toSkin)
					runLength += 0.5f * (1.0f - right) * Apart(point, points[i + 1]);
				// Two supported links carry a narrow section. Restore the broad end as either link drains.
				const float middle = BodyFluidsJet::InteriorShare(runLength, point.radius, tailShare);
				runLength += tailShare * point.tail * (1.0f + kTailRadius + kTailRadius * kTailRadius) / 3.0f;
				const float cap = BodyFluidsJet::ContactRadius(point.Mass(), out.spread, runLength);
				const float settled = BodyFluidsContact::Ease(point.lain / 0.09f);
				out.spread = std::lerp(out.spread, 1.0f, middle * settled);
				out.radius = std::lerp(out.radius, std::lerp(cap, std::min(cap, 1.16f * point.radius), middle), settled);
				if (!ends && i + 1 < points.size() && points[i + 1].hangs && points[i + 1].bridgeSpan == 0.0f) {
					const auto& tip = points[i + 1];
					out.radius = BodyFluidsJet::DropRadius(tip.Mass(), true, Apart(point, tip));
				}
			}
			if (point.grounded && point.impactRadius > 0.0f) {
				const float reach = point.impactRadius;
				out.radius = std::sqrt(2.5f * point.Mass() / (1.2f * reach));
				out.spread = std::max(1.0f, reach / (1.5f * std::max(out.radius, 1e-5f)));
			}
			out.along = point.along;
			out.seed = strand.seed;
			// Where the texture cannot measure to the next point, the skin under either may have moved since the
			// strand was last found whole: the stretch between them is drawn no longer than it holds
			const bool loose = i + 1 < points.size() && point.rest > 0.0f && !Joined(point, points[i + 1]);
			out.reach = loose && !after ? Reach(point, points[i + 1]) : FLT_MAX;
			out.uv = point.uv + point.slide * renderStep;
			out.flags = (starts && !before ? kPointFirst : 0) | (ends && !after ? kPointLast : 0) | (point.hangs ? kPointHanging : 0) | (point.fluid << BodyFluidsContact::FluidShift);
			if (point.rupture > 0.0f)
				out.flags |= BodyFluidsContact::JetFlag;
			if (compactJet)
				out.flags |= BodyFluidsContact::WetJetFlag;
			if (point.hangs && point.bridgeSpan > 0.0f)
				out.flags |= BodyFluidsContact::BridgeFlag;
			else if (point.pendant && ends)
				out.flags |= (1u + static_cast<uint32_t>(254.0f * BodyFluidsJet::PendantLoad(point.Mass()) + 0.5f)) << BodyFluidsContact::DrawShift;
			if (!ends && point.skinDraw >= 0.0f && i + 1 < points.size() && points[i + 1].film)
				out.flags |= (1u + static_cast<uint32_t>(254.0f * point.skinDraw + 0.5f)) << BodyFluidsContact::DrawShift;
			if (Lies(point)) {
				const float duration = point.jetSpan > 0.0f ? 0.09f : BodyFluidsContact::ImpactSeconds;
				const float impact = BodyFluidsContact::Unit((point.lain + renderStep) / duration);
				out.flags |= BodyFluidsContact::ImpactFlag | (static_cast<uint32_t>(impact * 255.0f + 0.5f) << BodyFluidsContact::ImpactShift);
			}
			// In the air, how it flew; on skin, how it ran over the skin; on anything else, how that carried it as well
			out.motion = (point.grounded ? point.velocity + point.carried : point.velocity) * -frameDelta;
			if (const auto* film = point.film ? FindFilm(point.film) : nullptr) {
				out.film = static_cast<uint32_t>(film - films.data());
				out.flags |= kPointOnSkin;
				out.normal = point.normal;
				if (reconstruct && skinJet) {
					bounds[&out - pointScratch.data()] = BodyFluidsSurface::Footprint(out.uv.x, out.uv.y, out.skinRun.x, out.skinRun.y,
						out.radius * out.spread, point.alongU.LengthSquared(), point.alongV.LengthSquared(), point.alongU.Dot(point.alongV));
				}
				if (film->part == kBody)
					out.flags |= kPointOnTorso;
				if (!skinJet && !before && !after)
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
				if (point.rupture > 0.0f && after && !starts && points[i - 1].rupture > 0.0f) {
					float3 axis = point.position - points[i - 1].position;
					axis.Normalize();
					tail->position += axis * point.tail;
				} else {
					tail->position -= run * point.tail;
				}
				tail->uv -= uvRun * point.tail;
				if (!point.pendant)
					tail->radius *= point.jetSpan > 0.0f && !Lies(point) ? 0.76f : kTailRadius;
				tail->along += tail == before ? -point.tail : point.tail;
				// Further off than this, the texture has led somewhere else on the body
				tail->reach = 1.5f * point.tail + 0.5f;
				tail->flags = (out.flags & (kPointOnSkin | kPointOnSurface | kPointOnTorso | BodyFluidsContact::ImpactMask | BodyFluidsContact::FluidMask | BodyFluidsContact::WetJetFlag)) |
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

	using namespace BodyFluidsContact;
	constexpr uint32_t wet = kPointOnSkin | WetJetFlag;
	uint32_t offset = 0;
	for (size_t i = 0; i < lists.size(); ++i) {
		batches[i] = { offset, static_cast<uint32_t>(lists[i].size()) };
		if (reconstruct && i && films[i - 1].Shown()) {
			const auto split = std::stable_partition(lists[i].begin(), lists[i].end(), [&](uint32_t segment) {
				const uint32_t first = segment & ~kSegmentDrop;
				const auto& a = pointScratch[first];
				const auto& b = pointScratch[first + ((segment & kSegmentDrop) ? 0 : 1)];
				return (a.flags & b.flags & wet) != wet || a.film != b.film || ((a.flags ^ b.flags) & FluidMask) ||
				       ((a.flags | b.flags) & kPointTail);
			});
			batches[i].replaced = static_cast<uint32_t>(lists[i].end() - split);
		}
		std::ranges::copy(lists[i], segmentScratch.begin() + offset);
		offset += batches[i].count;
	}

	// The same coating can span torn links or separate pulses on one skin chart.
	segmentScratch.resize(kMaxPointsDrawn + offset * PatchStride);
	uint32_t largest = 0;
	for (auto& batch : batches) {
		if (!batch.replaced)
			continue;
		const uint32_t end = batch.offset + batch.count;
		const uint32_t begin = end - batch.replaced;
		const auto& sample = pointScratch[segmentScratch[begin] & ~kSegmentDrop];
		BodyFluidsSurface::Grid grid{ (sample.flags & kPointOnTorso) ? 4096u : 2048u, {} };
		bool valid = true;
		for (uint32_t i = begin; i < end && valid; ++i) {
			const auto segment = segmentScratch[i];
			const auto first = segment & ~kSegmentDrop;
			const auto fluid = (pointScratch[first].flags & FluidMask) >> FluidShift;
			const bool link = !(segment & kSegmentDrop);
			const auto next = first + unsigned(link);
			valid = grid.Add(first | (link ? BodyFluidsSurface::Link : 0u), fluid, bounds[first], bounds[next]);
			if (valid && link && (i + 1 == end || (segmentScratch[i + 1] & ~kSegmentDrop) != next))
				valid = grid.Add(next, fluid, bounds[next], bounds[next]);
		}
		batch.tileOffset = static_cast<uint32_t>(segmentScratch.size());
		if (valid && grid.Write(segmentScratch, kSegmentWords)) {
			batch.tileCount = static_cast<uint32_t>(grid.tiles.size());
			largest = std::max(largest, batch.tileCount);
		}
	}
	if (largest > surfaceCapacity) {
		try {
			const UINT capacity = std::bit_ceil(largest);
			const UINT vertices = capacity * BodyFluidsSurface::VertexCount;
			auto desc = StructuredBufferDesc<std::array<float4, 3>>(uint64_t(vertices), true, false);
			auto mesh = std::make_unique<StructuredBuffer>(desc, vertices, "BodyFluids::SurfaceVertices");
			mesh->CreateSRV();
			mesh->CreateUAV();
			surfaceVertices = std::move(mesh);
			surfaceCapacity = capacity;
		} catch (const std::exception& e) {
			logger::warn("[Body Fluids] Skin surface buffer unavailable, using strands: {}", e.what());
			for (auto& batch : batches)
				batch.tileCount = 0;
			settings.ReconstructSkin = false;
		}
	}
	for (auto& list : lists)
		list.clear();
	float maxExtent = 0.0f;
	for (uint32_t j = 0; j < count; ++j) {
		const auto& sample = pointScratch[j];
		if ((sample.flags & (wet | kPointTail)) == wet) {
			lists[sample.film].push_back(j);
			maxExtent = std::max(maxExtent, sample.radius * sample.spread);
		}
	}
	const auto x = [&](uint32_t index) { return pointScratch[index].position.x; };
	for (auto& list : lists)
		std::ranges::sort(list, {}, x);
	for (uint32_t i = 0; i < offset; ++i) {
		const uint32_t segment = segmentScratch[i];
		const uint32_t first = segment & ~kSegmentDrop;
		const auto& a = pointScratch[first];
		const bool drop = (segment & kSegmentDrop) != 0;
		const auto& b = pointScratch[first + (drop ? 0 : 1)];
		if ((a.flags & b.flags & wet) != wet || a.film != b.film || debugView == DebugView::Particles)
			continue;

		const auto& batch = batches[a.film + 1];
		if (batch.tileCount && i >= batch.offset + batch.count - batch.replaced)
			continue;
		const auto& anchor = (a.flags & kPointTail) ? b : a;
		const float3 axis = b.position - a.position;
		const float inverse = 1.0f / std::max(axis.LengthSquared(), 1e-8f);
		const float extent = std::max(a.radius * a.spread, b.radius * b.spread);
		auto* patch = segmentScratch.data() + kMaxPointsDrawn + i * PatchStride;
		std::array<float, PatchStride - 1> scores;
		uint32_t farthest = 0;
		const auto& candidates = lists[anchor.film];
		const float margin = 1.5f * (extent + maxExtent);
		const float right = std::max(a.position.x, b.position.x) + margin;
		const auto left = std::ranges::lower_bound(candidates, std::min(a.position.x, b.position.x) - margin, {}, x);
		for (auto it = left; it != candidates.end() && x(*it) <= right; ++it) {
			const auto j = *it;
			const auto& other = pointScratch[j];
			if (std::abs(other.position.y - a.position.y) > margin + std::abs(axis.y) ||
			    std::abs(other.position.z - a.position.z) > margin + std::abs(axis.z))
				continue;
			if (((other.flags ^ anchor.flags) & FluidMask) || other.normal.Dot(anchor.normal) < 0.5f)
				continue;
			const float3 delta = other.position - a.position;
			const float3 gap = drop ? delta : delta - axis * std::clamp(delta.Dot(axis) * inverse, 0.0f, 1.0f);
			const float reach = 1.5f * (extent + other.radius * other.spread);
			const float distance = gap.LengthSquared();
			if (distance >= reach * reach)
				continue;
			const float score = distance / (reach * reach);
			uint32_t slot = patch[0];
			if (slot == scores.size()) {
				slot = farthest;
				if (score >= scores[slot])
					continue;
			} else {
				++patch[0];
			}
			scores[slot] = score;
			patch[1 + slot] = j;
			if (patch[0] == scores.size())
				farthest = static_cast<uint32_t>(std::max_element(scores.begin(), scores.end()) - scores.begin());
		}
	}

	if (!strandPoints) {
		strandPoints = std::make_unique<StructuredBuffer>(StructuredBufferDesc<StrandPoint>(kMaxPointsDrawn, true), kMaxPointsDrawn, "BodyFluids::StrandPoints");
		strandPoints->CreateSRV();
		strandSegments = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint32_t>(kSegmentWords, true), kSegmentWords, "BodyFluids::StrandSegments");
		strandSegments->CreateSRV();
		strandBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<StrandBufferData>(), "BodyFluids::Strand");
	}
	strandPoints->Update(pointScratch.data(), sizeof(StrandPoint) * kMaxPointsDrawn);
	strandSegments->UpdatePartial(segmentScratch.data(), sizeof(uint32_t) * segmentScratch.size());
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
	if (settings.ReconstructSkin)
		Compile(surfaceShader, L"Data\\Shaders\\BodyFluids\\Surface.cs.hlsl", "cs_5_0", "main", "BodyFluids::SurfaceCS");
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

	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float3 cameraNow{ eye.x, eye.y, eye.z };
	previousCamera = frame == UINT_MAX ? cameraNow : camera;
	camera = cameraNow;

	// What was asked for can only name fluids defined before it, so they are taken after it
	const auto requests = BodyFluidsClients::Take(!broken, settings.Emit, settings.Amount);
	const bool fluidsChanged = BodyFluidsClients::TakeFluids(fluidRevision, fluids);
	for (const auto& request : requests) {
		if (const auto* start = std::get_if<BodyFluidsClients::Start>(&request))
			StartEmitter(*start);
		else if (const auto* clear = std::get_if<BodyFluidsClients::Clear>(&request))
			ClearFluid(clear->actor);
		else if (const auto* move = std::get_if<BodyFluidsClients::Move>(&request)) {
			if (const auto emitter = std::ranges::find(emitters, move->emitter, &Emitter::emitter); emitter != emitters.end()) {
				emitter->place = move->place;
				emitter->within = CurrentPlace();
			}
		} else if (const auto emitter = std::ranges::find(emitters, std::get<BodyFluidsClients::Stop>(request).emitter, &Emitter::emitter); emitter != emitters.end()) {
			// A pool still pours what it has gathered
			if (emitter->kind == CS_BODY_FLUIDS_POOL)
				emitter->pool.volume = 0.0f;
			else
				emitter->state = CS_BODY_FLUIDS_DONE;
		}
	}
	if (!settings.Emit)
		EndEmitters(0);

	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const float delta = paused || !globals::game::deltaTime ? 0.0f : std::clamp(*globals::game::deltaTime, 0.0f, 0.1f);
	frameDelta = delta;
	if (cast)
		ReadLandings();
	UpdateBodies(delta);
	UpdateGround(delta);
	UpdateEmitters(delta);
	BodyFluidsMotion::Advance(stepDebt, delta, [this, delta](float step, double remaining) {
		Step(step, BodyFluidsMotion::FrameShare(delta, remaining));
	});

	// An atlas is kept up for a body while fluid may land on it, and while strands lie on it
	const bool flying = !emitters.empty() || std::ranges::any_of(strands, [](const Strand& a_strand) {
		return std::ranges::any_of(a_strand.points, [](const Point& a_point) { return !Lies(a_point); });
	});
	for (auto& film : films) {
		film.atlasWanted = flying || std::ranges::any_of(strands, [&](const Strand& a_strand) {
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
	RemovePoints([this](const Point& a_point) { return a_point.film && !FindFilm(a_point.film); });

	// A device that refuses a buffer stops the strands, not the game
	try {
		if (fluidsChanged)
			UploadFluids();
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
		EndEmitters(0);
		cast.reset();
		batches.clear();
		broken = true;
	}

	if (!flying && emitted) {
		logger::info("[Body Fluids] Emitters done: {} points out, {} landed on skin, {} on anything else, {} ended inside a body, {} missed; strands were drawn {} times",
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
	BindFluids(nullptr);

	ID3D11Buffer* buffer = splatBuffer->CB();
	const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::FilmSplat");
	context->CSSetShader(splatCS, nullptr, 0);
	context->CSSetConstantBuffers(0, 1, &buffer);
	for (auto& film : films) {
		if (film.pending.empty())
			continue;
		// The splat shader reads the heights it writes, which every device allows only for a 32-bit format
		if (!film.height)
			film.height = MakeMap(DXGI_FORMAT_R32_FLOAT, "BodyFluids::Height");
		if (!film.kind && std::ranges::any_of(film.pending, [](const Splat& a_splat) { return a_splat.fluid != 0 || a_splat.profile == BodyFluidsContact::JetProfile; }))
			film.kind = MakeMap(DXGI_FORMAT_R8_UINT, "BodyFluids::Kind");
		ID3D11UnorderedAccessView* maps[2]{ film.height->uav.get(), film.kind ? film.kind->uav.get() : nullptr };
		context->CSSetUnorderedAccessViews(0, 2, maps, nullptr);
		ID3D11ShaderResourceView* surface = film.atlas ? film.atlas->srv.get() : nullptr;
		context->CSSetShaderResources(0, 1, &surface);
		for (const auto& splat : film.pending) {
			// Only the square of texels the splat can reach is visited
			const float skirt = splat.profile == BodyFluidsContact::SmearProfile ? kSmearReach : kSplatReach;
			const float reach = skirt * splat.radius * std::max(splat.stretch, 1.0f + std::abs(splat.taper));
			const auto extent = static_cast<uint32_t>(std::ceil(2.0f * reach * kFilmSize)) + 1;
			const SplatBufferData data{
				splat.center, splat.axis, splat.radius, splat.stretch, splat.height, kFilmSize,
				{ static_cast<int>(std::floor((splat.center.x - reach) * kFilmSize)), static_cast<int>(std::floor((splat.center.y - reach) * kFilmSize)) },
				splat.seed, splat.unevenness, splat.merge ? 1u : 0u, splat.taper, splat.profile, splat.fluid
			};
			splatBuffer->Update(data);
			const UINT groups = splat.profile == BodyFluidsContact::JetProfile ? 1 : (extent + 7) / 8;
			context->Dispatch(groups, groups, 1);
		}
		film.pending.clear();
	}

	ID3D11UnorderedAccessView* noMaps[2]{};
	context->CSSetShaderResources(0, 1, &noFilm);
	buffer = nullptr;
	context->CSSetUnorderedAccessViews(0, 2, noMaps, nullptr);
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
	// Where a mod may emit fluid, the shaders a kind of skin needs are begun when it is first drawn, not when fluid
	// first flies: some take seconds
	if (settings.Emit && BodyFluidsClients::Present() && state->currentShader && deferred && skin) {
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
		BindFluids(film);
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
	const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::AtlasReplay");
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
	const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::OwnerReplay");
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
		!BodyFluidsContact::SceneDepthRange(a_viewport.MinDepth, a_viewport.MaxDepth) || a_viewport.Width < 1.0f || a_viewport.Height < 1.0f)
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
	const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::Transmission");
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
	data.Screen = { 0.5f * viewport.Height, static_cast<float>(kMaxPointsDrawn), 0.0f, 0.0f };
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
	BindFluids(hosted && films[a_film].wet ? &films[a_film] : nullptr);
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
		const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::StrandDraw");
		context->DrawIndexedInstanced(kStrandIndices, a_batch.count, 0, 0, 0);
		++strandDraws;
		++tallyDraws;
	};
	if (airborne) {
		airborneFrame = frame;
		draw(batches[0]);
	}
	if (hosted) {
		const auto& batch = batches[a_film + 1];
		const auto& film = films[a_film];
		if (batch.tileCount && surfaceShader.made && film.Shown()) {
			using namespace BodyFluidsSurface;
			draw({ batch.offset, batch.count - batch.replaced });
			data.SegmentOffset = batch.tileOffset;
			data.Screen.z = film.part == kBody ? 4096.0f : 2048.0f;
			strandBuffer->Update(data);
			const Profiler::ScopedPass timing(*globals::profiler, "BodyFluids::SkinSurface");
			winrt::com_ptr<ID3D11ComputeShader> oldShader;
			winrt::com_ptr<ID3D11Buffer> oldCB;
			winrt::com_ptr<ID3D11UnorderedAccessView> oldUAV;
			ID3D11ShaderResourceView* inputs[]{ strandPoints->SRV(), strandSegments->SRV(), film.atlas->srv.get(),
				film.atlasPrevious->srv.get(), film.wet && film.height ? film.height->srv.get() : nullptr, film.wet && film.kind ? film.kind->srv.get() : nullptr };
			ID3D11ShaderResourceView* previous[ARRAYSIZE(inputs)]{};
			context->CSGetShader(oldShader.put(), nullptr, nullptr);
			context->CSGetConstantBuffers(kStrandBufferSlot, 1, oldCB.put());
			context->CSGetShaderResources(0, ARRAYSIZE(inputs), previous);
			context->CSGetUnorderedAccessViews(0, 1, oldUAV.put());
			auto* output = surfaceVertices->UAV();
			context->CSSetShader(static_cast<ID3D11ComputeShader*>(surfaceShader.made.get()), nullptr, 0);
			context->CSSetConstantBuffers(kStrandBufferSlot, 1, &buffer);
			context->CSSetShaderResources(0, ARRAYSIZE(inputs), inputs);
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->Dispatch(batch.tileCount, 1, 1);
			output = oldUAV.get();
			context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			context->CSSetShaderResources(0, ARRAYSIZE(inputs), previous);
			buffer = oldCB.get();
			context->CSSetConstantBuffers(kStrandBufferSlot, 1, &buffer);
			context->CSSetShader(oldShader.get(), nullptr, 0);
			for (auto* view : previous)
				if (view)
					view->Release();

			winrt::com_ptr<ID3D11ShaderResourceView> oldSurface;
			context->VSGetShaderResources(93, 1, oldSurface.put());
			auto* mesh = surfaceVertices->SRV();
			context->VSSetShaderResources(93, 1, &mesh);
			context->DrawInstanced(TileSide * TileSide * 6, batch.tileCount, 0, 0);
			mesh = oldSurface.get();
			context->VSSetShaderResources(93, 1, &mesh);
			++strandDraws;
			++tallyDraws;
		} else {
			draw(batch);
		}
		films[a_film].strandFrame = frame;
	}
}

#undef I18N_KEY_PREFIX
