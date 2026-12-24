#include "GrassCollision.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/ActorUtils.h"
#include "Utils/D3D.h"
#include "Utils/UI.h"
#include "Wind.h"

#include <unordered_set>

#define I18N_KEY_PREFIX "feature.grass_collision."

static constexpr uint MAX_BOUNDING_BOXES = 64;
static constexpr uint MAX_COLLISIONS_PER_BOUNDING_BOX = 3;
static constexpr uint MAX_COLLISIONS = MAX_BOUNDING_BOXES * MAX_COLLISIONS_PER_BOUNDING_BOX;
static constexpr float MAX_ACTOR_DISTANCE = 4096.0f;
static constexpr float MAX_ACTOR_SQ_DISTANCE = MAX_ACTOR_DISTANCE * MAX_ACTOR_DISTANCE;
static constexpr float MIN_COLLISION_RADIUS_DISTANCE_SCALE = 0.001f;
static constexpr float MIN_COLLISION_RADIUS_SCALE = 1.0f;
static constexpr float MAX_COLLISION_RADIUS_SCALE = 10.0f;
static constexpr float MIN_GRASS_INTERACTION_RADIUS = 0.0f;
static constexpr float MAX_GRASS_INTERACTION_RADIUS = 128.0f;
static constexpr float MIN_COLLISION_IMPACT_STRENGTH = 0.0f;
static constexpr float MAX_COLLISION_IMPACT_STRENGTH = 4.0f;
static constexpr float MIN_SPRING_STRENGTH = 0.05f;
static constexpr float MAX_SPRING_STRENGTH = 40.0f;
static constexpr float MIN_DAMPING = 0.0f;
static constexpr float MAX_DAMPING = 20.0f;
static constexpr float MIN_MAXIMUM_BEND = 5.0f;
static constexpr float MAX_MAXIMUM_BEND = 89.0f;
static constexpr float MIN_MAXIMUM_COMPRESSION = 0.0f;
static constexpr float MAX_MAXIMUM_COMPRESSION = 1.0f;
static constexpr float MIN_COMPRESSION_HEIGHT = 10.0f;
static constexpr float MAX_COMPRESSION_HEIGHT = 100.0f;
static constexpr float MIN_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT = 16.0f;
static constexpr float MAX_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT = 512.0f;
static constexpr float MIN_COMPRESSION_RECOVERY = 0.1f;
static constexpr float MAX_COMPRESSION_RECOVERY = 10.0f;
static constexpr float MAX_TIME_DELTA = 1.0f / 15.0f;
static constexpr float LEGACY_COMPRESSION_HEIGHT_FRACTION_THRESHOLD = 1.0f;
static constexpr float LEGACY_COMPRESSION_HEIGHT_FRACTION_TO_PERCENT = 100.0f;

// Must match GrassCollisionField.hlsli.
static constexpr uint FIELD_TEXTURE_SIZE = 1024;
static constexpr float FIELD_WORLD_SIZE = 8192.0f;

struct GrassCollisionActorCandidate
{
	RE::ActorHandle handle;
	float sqDistance;
};

struct GrassCollisionShapeCandidate
{
	RE::NiPointer<RE::bhkNiCollisionObject> object;
	Util::ShapeCollisionCapsule capsule;
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	GrassCollision::Settings,
	EnableGrassCollision,
	TrackRagdolls,
	CollisionRadiusScale,
	GrassInteractionRadius,
	CollisionImpactStrength,
	SpringStrength,
	Damping,
	MaximumBend,
	MaximumCompression,
	CompressionHeight,
	MaximumCompressibleGrassHeight,
	CompressionRecovery,
	WindFollowShared,
	WindStormBoost,
	WindGustStrength,
	WindFlutterStrength,
	WindFlutterSpeed,
	WindStormRipple,
	WindStormWaveSpeed,
	WindStormWaveVariation,
	WindGustFront,
	WindFrontSpeed)

void GrassCollision::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable Grass Collision"), &settings.EnableGrassCollision);
	ImGui::SliderFloat(T(TKEY("radius_scale"), "Collision Radius Scale"), &settings.CollisionRadiusScale,
		MIN_COLLISION_RADIUS_SCALE, MAX_COLLISION_RADIUS_SCALE, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("grass_interaction_radius"), "Grass Interaction Radius"),
		&settings.GrassInteractionRadius, MIN_GRASS_INTERACTION_RADIUS, MAX_GRASS_INTERACTION_RADIUS,
		"%.0f units", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("impact_strength"), "Collision Impact"), &settings.CollisionImpactStrength,
		MIN_COLLISION_IMPACT_STRENGTH, MAX_COLLISION_IMPACT_STRENGTH, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("spring_strength"), "Spring Strength"), &settings.SpringStrength,
		MIN_SPRING_STRENGTH, MAX_SPRING_STRENGTH, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	ImGui::SliderFloat(T(TKEY("damping"), "Damping"), &settings.Damping,
		MIN_DAMPING, MAX_DAMPING, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("maximum_bend"), "Maximum Bend"), &settings.MaximumBend,
		MIN_MAXIMUM_BEND, MAX_MAXIMUM_BEND, "%.0f degrees", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("maximum_compression"), "Maximum Compression"), &settings.MaximumCompression,
		MIN_MAXIMUM_COMPRESSION, MAX_MAXIMUM_COMPRESSION, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("compression_height"), "Compression Reach"), &settings.CompressionHeight,
		MIN_COMPRESSION_HEIGHT, MAX_COMPRESSION_HEIGHT, "%.0f%% of blade", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("maximum_compressible_grass_height"), "Maximum Compressible Grass Height"),
		&settings.MaximumCompressibleGrassHeight, MIN_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT,
		MAX_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT, "%.0f units", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("maximum_compressible_grass_height_tooltip"),
		"Grass taller than this can still bend around actors but will not be vertically compressed."));
	ImGui::SliderFloat(T(TKEY("compression_recovery"), "Compression Recovery"), &settings.CompressionRecovery,
		MIN_COMPRESSION_RECOVERY, MAX_COMPRESSION_RECOVERY, "%.2f", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
	Util::HoverTip(T(TKEY("compression_recovery_tooltip"), "Lower values keep grass compressed longer after an actor moves away."));

	DrawWindSettings();
}

void GrassCollision::DrawWindSettings()
{
	ImGui::SeparatorText(T(TKEY("wind"), "Wind"));
	ImGui::TextDisabled("%s", T(TKEY("wind_requires_optimizations"), "Applies to grass drawn by Grass Optimizations."));
	{
		const auto& wind = Wind::Get();
		const float gustNow = Wind::GetCameraGust() * settings.WindGustStrength;
		ImGui::Text("%s", std::vformat(T(TKEY("wind_gust_status"), "Gust now: {:.2f}"), std::make_format_args(gustNow)).c_str());
		// Front nearby: 0 with no gust in range, rising as a gust front approaches, 1 when a full gust is at the player, falling as it moves away.
		// Sampled with the same camera shift as the rendered table, so it matches the gusts reaching the player's grass.
		// With the gust front off every blade gets the current gust at once, so the readout is that gust.
		float frontNearby = settings.WindGustFront ? 0.0f : std::clamp(wind.gust, 0.0f, 1.0f);
		if (settings.WindGustFront) {
			for (uint32_t i = 0; i < kGustTableSize; ++i) {
				const float offset = GustTableOffset(i);
				frontNearby = std::max(frontNearby, Wind::GetGustAtOffset(offset - frontCameraDelay) * (1.0f - std::abs(offset) / kGustTableHalfWindow));
			}
		}
		ImGui::Text("%s", std::vformat(T(TKEY("wind_front_status"), "Gust front nearby: {:.2f}"), std::make_format_args(frontNearby)).c_str());
	}
	ImGui::Checkbox(T(TKEY("wind_follow_shared"), "Follow Shared Wind Direction"), &settings.WindFollowShared);
	Util::HoverTip(T(TKEY("wind_follow_shared_tooltip"),
		"Grass leans along the same wind direction as rain, snow and Tree Wind. Off = the engine's fixed grass wind direction."));
	ImGui::SliderFloat(T(TKEY("wind_storm_boost"), "Storm Sway Boost"), &settings.WindStormBoost, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_storm_boost_tooltip"),
		"Extra grass sway in a full storm, on top of the weather's own grass wind. 1 = twice as strong at full storminess. 0 = off."));
	ImGui::SliderFloat(T(TKEY("wind_gust_strength"), "Gust Strength"), &settings.WindGustStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_gust_strength_tooltip"),
		"How hard a gust pushes the grass over along the wind, and how much the ripple fades while it lasts. Gusts are rarer and weaker in calm weather. 0 = no gusts."));
	ImGui::SliderFloat(T(TKEY("wind_flutter_strength"), "Flutter Strength"), &settings.WindFlutterStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_flutter_strength_tooltip"), "Fast shaking of the grass on top of the lean. Only during gusts: none as a gust starts, strongest at its peak, none as it ends. The same at a gust peak in calm and storm weather; rain adds 25%. Storms bring more and longer gusts. 0 = off."));
	ImGui::SliderFloat(T(TKEY("wind_flutter_speed"), "Flutter Speed"), &settings.WindFlutterSpeed, 2.0f, 15.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_flutter_speed_tooltip"), "How fast the grass shakes, in shakes per second."));
	ImGui::SliderFloat(T(TKEY("wind_storm_ripple"), "Storm Ripple"), &settings.WindStormRipple, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_storm_ripple_tooltip"), "How much of the rolling ripple is left in a full storm. 1 = unchanged. Lower = storms are mostly gusts and flutter."));
	ImGui::SliderFloat(T(TKEY("wind_storm_wave_speed"), "Storm Wave Speed"), &settings.WindStormWaveSpeed, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_storm_wave_speed_tooltip"), "How much faster the grass waves move in a full storm. 0 = vanilla speed, 1 = twice as fast, 2 = three times as fast."));
	ImGui::SliderFloat(T(TKEY("wind_storm_wave_variation"), "Storm Wave Variation"), &settings.WindStormWaveVariation, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_storm_wave_variation_tooltip"), "How irregular storm waves are: random length and height instead of a steady wave. 0 = steady."));
	ImGui::Checkbox(T(TKEY("wind_gust_front"), "Gust Front"), &settings.WindGustFront);
	Util::HoverTip(T(TKEY("wind_gust_front_tooltip"), "A gust sweeps across the land along the wind, reaching grass downwind later. Off = a gust reaches all grass at the same moment."));
	ImGui::SliderFloat(T(TKEY("wind_front_speed"), "Front Speed"), &settings.WindFrontSpeed, kMinFrontSpeed, 4000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("wind_front_speed_tooltip"), "How fast a gust front travels, in game units per second. Lower = a slower, more visible sweep; higher = nearly at once."));
}

float2 GrassCollision::GetWindDirection(float2 a_engineDirection) const
{
	if (!loaded || !settings.WindFollowShared)
		return a_engineDirection;
	const auto& wind = Wind::Get();
	return { wind.direction.x, wind.direction.y };
}

float GrassCollision::GetWindSwayScale() const
{
	return loaded ? 1.0f + settings.WindStormBoost * Wind::Get().storminess : 1.0f;
}

void GrassCollision::UpdateWindConstants(const RE::NiPoint3& eyePosition)
{
	if (!loaded || !windCB)
		return;

	GrassWindCB params{};
	const auto& wind = Wind::Get();
	params.gust = std::clamp(settings.WindGustStrength, 0.0f, 2.0f);
	// Flutter follows the gust at each instance: 0 as a gust starts, most at its peak, 0 as it ends.
	// Calm-weather gusts peak lower, so the gain is raised to match: a calm gust shakes the grass as much as a storm gust at its peak,
	// and rainy weather shakes it a little more. Storms still shake more overall because they bring more and longer gusts.
	const float storm = std::clamp(wind.storminess, 0.0f, 1.0f);
	const float peak = Wind::GetGustPeak(storm);
	params.flutter = std::clamp(settings.WindFlutterStrength, 0.0f, 2.0f) * (1.0f + 0.25f * std::clamp(wind.rain, 0.0f, 1.0f)) / peak;

	params.rippleScale = std::lerp(1.0f, std::clamp(settings.WindStormRipple, 0.0f, 1.0f), storm);

	// With both storm wave sliders at 0 the storm waves equal the normal ones, so the shader skips them.
	params.stormWave = settings.WindStormWaveSpeed > 0.0f || settings.WindStormWaveVariation > 0.0f ? storm : 0.0f;
	params.stormVariation = std::clamp(settings.WindStormWaveVariation, 0.0f, 1.0f);

	// Gust front: the shader looks each instance's gust up in this table, shifted by how far downwind it is.
	const bool front = settings.WindGustFront;
	// The front sweeps along the weather's wind, not the storm shifts, so a turn does not re-time the whole field.
	params.frontDir[0] = wind.baseDirection.x;
	params.frontDir[1] = wind.baseDirection.y;
	params.frontSecondsPerUnit = front ? 1.0f / std::max(settings.WindFrontSpeed, kMinFrontSpeed) : 0.0f;
	// The shader measures distance from the camera, so shift the table by the camera's own travel along the wind. That keeps the
	// front fixed to the land: a moving camera does not carry the front with it. The travel is added up step by step, so a wind
	// turn rotates the front around the camera and does not re-time it by the camera's distance from the world origin.
	// Measured along frontDir, the same direction the shader uses. The settings readout reuses this delay.
	frontTravelDelay += (static_cast<double>(params.frontDir[0]) * (eyePosition.x - frontEyePosition.x) + static_cast<double>(params.frontDir[1]) * (eyePosition.y - frontEyePosition.y)) * static_cast<double>(params.frontSecondsPerUnit);
	frontEyePosition = eyePosition;
	const double cameraDelay = front ? frontTravelDelay : 0.0;
	frontCameraDelay = static_cast<float>(cameraDelay);
	Wind::SetCameraGustDelay(frontCameraDelay);
	for (uint32_t i = 0; i < kGustTableSize; ++i) {
		// Filled over time in both modes: with the front off the shader's spatial delay and cameraDelay are 0, so every blade reads
		// the middle sample (now), and the previous-frame read still gets last frame's gust for the motion vectors.
		params.gustTable[i] = Wind::GetGustAtOffset(static_cast<float>(GustTableOffset(i) - cameraDelay));
	}

	// Whole turns are dropped so the phase stays small as a float; the shader uses only whole multiples of the phase.
	constexpr double twoPi = 6.283185307179586;
	// CS pause-aware clock, so the flutter stops while the game is paused. It is a float, so its steps get coarser over long sessions.
	const double seconds = static_cast<double>(globals::state->timer);
	const double rate = static_cast<double>(std::clamp(settings.WindFlutterSpeed, 2.0f, 15.0f)) * twoPi;
	const double phase = std::fmod(seconds * rate, twoPi * 4096.0);
	params.flutterPhase = static_cast<float>(phase);
	// The CS timer advanced by the full last-frame time (State::Reset), so step back by exactly that, uncapped: the previous phase and
	// gust then match last frame's and the motion vectors stay right at low frame rates.
	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	const double frameTimeRaw = paused ? 0.0 : static_cast<double>(RE::GetSecondsSinceLastFrame());
	const double frameTime = std::isfinite(frameTimeRaw) ? std::max(frameTimeRaw, 0.0) : 0.0;
	params.flutterPrevPhase = static_cast<float>(phase - rate * frameTime);
	// Last frame's gust is this frame's table read that many seconds earlier (the shader clamps to the table's ends).
	params.gustPrevSeconds = static_cast<float>(frameTime);

	windCB->Update(params);
}

void GrassCollision::BindWindConstants(ID3D11DeviceContext* context) const
{
	if (!loaded || !windCB)
		return;

	ID3D11Buffer* buffer = windCB->CB();
	context->CSSetConstantBuffers(2, 1, &buffer);
}

void GrassCollision::AdvanceStormTime(float a_step)
{
	// Storm waves run faster: extra wave time grows by the wave's own time step times speed gain times storminess.
	// The cap only catches pauses and loads (a normal step is well under 1, even at low frame rates).
	const double step = std::clamp(static_cast<double>(a_step), 0.0, 2.0);
	stormTimeExtraPrev = stormTimeExtra;
	stormTimeExtra += step * std::clamp(settings.WindStormWaveSpeed, 0.0f, 2.0f) * std::clamp(Wind::Get().storminess, 0.0f, 1.0f);
	if (!std::isfinite(stormTimeExtra))
		stormTimeExtra = stormTimeExtraPrev = 0.0;
}

float2 GrassCollision::GetStormTimers(float a_timeBase, float a_prevTimeBase, float a_wavePeriod) const
{
	// The timer is wrapped into [-100 pi, 100 pi), the range where D3D guarantees sin/cos precision; the instance's local position term in
	// StormWindScalar adds on top, as in vanilla's own wave. The waves repeat every 200 pi, so the shift is invisible.
	const auto wrap = [&](float a_base, double a_extra) {
		double t = std::fmod((static_cast<double>(a_base) + a_extra) * static_cast<double>(a_wavePeriod), kStormTimerWrap);
		if (t < 0.0)
			t += kStormTimerWrap;
		if (t >= 0.5 * kStormTimerWrap)
			t -= kStormTimerWrap;
		return static_cast<float>(t);
	};
	return { wrap(a_timeBase, stormTimeExtra), wrap(a_prevTimeBase, stormTimeExtraPrev) };
}

void GrassCollision::QueueCollisions()
{
	if (!settings.EnableGrassCollision) {
		actorCollisionHistory.clear();
		return;
	}

	eastl::vector<GrassCollisionActorCandidate> actorCandidates{};
	std::unordered_set<uint32_t> candidateActors;
	RE::NiPoint3 cameraPosition = Util::GetEyePosition();

	Util::ForEachLoadedActor([&](RE::Actor* a_actor) {
		if (!a_actor->Is3DLoaded())
			return;
		float sqDistance = cameraPosition.GetSquaredDistance(a_actor->GetPosition());
		if (sqDistance <= MAX_ACTOR_SQ_DISTANCE && candidateActors.insert(a_actor->GetFormID()).second)
			actorCandidates.push_back({ a_actor->GetHandle(), sqDistance });
	});

	std::sort(actorCandidates.begin(), actorCandidates.end(), [](const GrassCollisionActorCandidate& a, const GrassCollisionActorCandidate& b) {
		return a.sqDistance < b.sqDistance;
	});

	eastl::vector<BoundingBoxPacked> boundingBoxData{};
	boundingBoxData.reserve(MAX_BOUNDING_BOXES);

	eastl::vector<CollisionShapePacked> collisionsData{};
	collisionsData.reserve(MAX_COLLISIONS);
	std::unordered_set<uint32_t> activeActors;

	uint collisionIndexExtent = 0;

	auto toCameraRelative = [&](const float3& point) {
		return float3{ point.x - cameraPosition.x, point.y - cameraPosition.y, point.z - cameraPosition.z };
	};

	for (const auto& actorCandidate : actorCandidates) {
		auto actor = actorCandidate.handle.get();
		if (!actor || !actor->Is3DLoaded())
			continue;

		auto root = actor->Get3D(false);
		if (!root)
			continue;

		float distance = std::sqrt(actorCandidate.sqDistance);
		eastl::vector<GrassCollisionShapeCandidate> collisionShapes{};

		Util::TraverseCollision(root, [&](RE::bhkNiCollisionObject* a_object) -> RE::BSVisit::BSVisitControl {
			Util::ShapeCollisionCapsule capsule;
			if (Util::GetShapeCollisionCapsule(a_object, capsule)) {
				capsule.radius *= settings.CollisionRadiusScale;
				if (capsule.radius >= distance * MIN_COLLISION_RADIUS_DISTANCE_SCALE)
					collisionShapes.push_back({ RE::NiPointer(a_object), capsule });
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});

		std::sort(collisionShapes.begin(), collisionShapes.end(), [](const auto& a, const auto& b) {
			return a.capsule.radius > b.capsule.radius;
		});
		if (collisionShapes.size() > MAX_COLLISIONS_PER_BOUNDING_BOX)
			collisionShapes.resize(MAX_COLLISIONS_PER_BOUNDING_BOX);

		const uint32_t actorID = actor->GetFormID();
		auto historyIt = actorCollisionHistory.find(actorID);
		std::vector<CapsuleHistory> newHistory;
		newHistory.reserve(collisionShapes.size());

		BoundingBoxPacked boundingBox;
		boundingBox.MinExtent = float2{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
		boundingBox.MaxExtent = float2{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
		boundingBox.IndexStart = collisionIndexExtent;
		boundingBox.IndexEnd = collisionIndexExtent;

		for (auto& [object, shape] : collisionShapes) {
			const auto& currentShape = newHistory.emplace_back(CapsuleHistory{
				std::move(object),
				{ shape.pointA.x, shape.pointA.y, shape.pointA.z },
				{ shape.pointB.x, shape.pointB.y, shape.pointB.z } });
			// Shapes seen last frame sweep from their previous pose; new shapes start at rest.
			const auto* previousShape = &currentShape;
			if (historyIt != actorCollisionHistory.end()) {
				const auto& history = historyIt->second;
				const auto match = std::ranges::find(history, currentShape.object.get(), [](const auto& entry) { return entry.object.get(); });
				if (match != history.end())
					previousShape = &*match;
			}

			const float3 currentA = toCameraRelative(currentShape.pointA);
			const float3 currentB = toCameraRelative(currentShape.pointB);
			const float3 previousA = toCameraRelative(previousShape->pointA);
			const float3 previousB = toCameraRelative(previousShape->pointB);
			collisionsData.push_back({ { currentA.x, currentA.y, currentA.z, shape.radius },
				{ currentB.x, currentB.y, currentB.z, 0.0f },
				{ previousA.x, previousA.y, previousA.z, 0.0f },
				{ previousB.x, previousB.y, previousB.z, 0.0f } });

			// Matches the reach the compute shader tests against each swept capsule.
			const float projectedHalfLength = 0.5f * std::max(
														 std::hypot(currentA.x - currentB.x, currentA.y - currentB.y),
														 std::hypot(previousA.x - previousB.x, previousA.y - previousB.y));
			const float radius = shape.radius + projectedHalfLength + settings.GrassInteractionRadius;

			boundingBox.MinExtent.x = std::min({ boundingBox.MinExtent.x, currentA.x - radius, currentB.x - radius, previousA.x - radius, previousB.x - radius });
			boundingBox.MinExtent.y = std::min({ boundingBox.MinExtent.y, currentA.y - radius, currentB.y - radius, previousA.y - radius, previousB.y - radius });
			boundingBox.MaxExtent.x = std::max({ boundingBox.MaxExtent.x, currentA.x + radius, currentB.x + radius, previousA.x + radius, previousB.x + radius });
			boundingBox.MaxExtent.y = std::max({ boundingBox.MaxExtent.y, currentA.y + radius, currentB.y + radius, previousA.y + radius, previousB.y + radius });

			boundingBox.IndexEnd++;
		}

		if (boundingBox.IndexStart != boundingBox.IndexEnd) {
			activeActors.insert(actorID);
			actorCollisionHistory[actorID] = std::move(newHistory);
			boundingBoxData.push_back(boundingBox);
			collisionIndexExtent = boundingBox.IndexEnd;
			if (boundingBoxData.size() == MAX_BOUNDING_BOXES)
				break;
		}
	}

	std::erase_if(actorCollisionHistory, [&](const auto& entry) {
		return !activeActors.contains(entry.first);
	});

	queuedBoundingBoxes = std::move(boundingBoxData);
	queuedCollisions = std::move(collisionsData);
}

void GrassCollision::UpdateCollisionData()
{
	static Util::FrameChecker frameChecker;
	if (frameChecker.IsNewFrame()) {
		static float2 prevCellID = { 0, 0 };
		static bool fieldInitialized = false;

		auto eyePosNI = Util::GetEyePosition();
		auto eyePos = float2{ eyePosNI.x, eyePosNI.y };

		constexpr float cellSize = FIELD_WORLD_SIZE / FIELD_TEXTURE_SIZE;

		auto cellID = eyePos / cellSize;
		cellID = float2{ round(cellID.x), round(cellID.y) };
		auto cellOrigin = cellID * cellSize;
		if (!fieldInitialized)
			prevCellID = cellID;

		float2 cellIDDiff = prevCellID - cellID;

		PerFrame perFrameData{};
		perFrameData.PosOffset = cellOrigin - eyePos;
		perFrameData.ArrayOrigin = {
			((int)cellID.x - FIELD_TEXTURE_SIZE / 2) % FIELD_TEXTURE_SIZE,
			((int)cellID.y - FIELD_TEXTURE_SIZE / 2) % FIELD_TEXTURE_SIZE
		};
		perFrameData.ValidMargin = { (int)cellIDDiff.x, (int)cellIDDiff.y };
		perFrameData.TimeDelta = std::clamp(
			*globals::game::deltaTime * !globals::game::ui->GameIsPaused(), 0.0f, MAX_TIME_DELTA);
		perFrameData.GrassInteractionRadius = settings.GrassInteractionRadius;
		perFrameData.CollisionStrength = settings.CollisionImpactStrength;
		perFrameData.SpringStrength = settings.SpringStrength;
		perFrameData.Damping = settings.Damping;
		perFrameData.MaximumBend = DirectX::XMConvertToRadians(settings.MaximumBend);
		perFrameData.MaximumCompression = settings.MaximumCompression;
		perFrameData.CompressionRecovery = settings.CompressionRecovery;
		perFrameData.BoundingBoxCount = std::min((uint)queuedBoundingBoxes.size(), MAX_BOUNDING_BOXES);

		// The previous field keeps the placement it was simulated with, for motion vectors.
		vertexData.PreviousPosOffset = fieldInitialized ? vertexData.PosOffset : perFrameData.PosOffset;
		vertexData.PreviousArrayOrigin = fieldInitialized ? vertexData.ArrayOrigin : perFrameData.ArrayOrigin;
		vertexData.PosOffset = perFrameData.PosOffset;
		vertexData.ArrayOrigin = perFrameData.ArrayOrigin;
		vertexData.CompressionHeight = settings.CompressionHeight * 0.01f;
		vertexData.MaximumCompressibleGrassHeight = settings.MaximumCompressibleGrassHeight;

		auto context = globals::d3d::context;

		if (!queuedCollisions.empty()) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionInstances->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(CollisionShapePacked) * queuedCollisions.size();
			memcpy_s(mapped.pData, bytes, queuedCollisions.data(), bytes);
			context->Unmap(collisionInstances->resource.get(), 0);
		}

		if (perFrameData.BoundingBoxCount > 0) {
			D3D11_MAPPED_SUBRESOURCE mapped;
			DX::ThrowIfFailed(context->Map(collisionBoundingBoxes->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
			size_t bytes = sizeof(BoundingBoxPacked) * perFrameData.BoundingBoxCount;
			memcpy_s(mapped.pData, bytes, queuedBoundingBoxes.data(), bytes);
			context->Unmap(collisionBoundingBoxes->resource.get(), 0);
		}

		queuedBoundingBoxes.clear();
		queuedCollisions.clear();

		perFrame->Update(perFrameData);
		vertexCB->Update(vertexData);

		UpdateCollisionTexture();

		prevCellID = cellID;
		fieldInitialized = true;
	}
}

void GrassCollision::Update()
{
	UpdateCollisionData();
	// Rebound for every grass draw: other features use these vertex slots between draws.
	BindDeformationResources();
}

void GrassCollision::BindCullCollisionResources(ID3D11DeviceContext* context) const
{
	ID3D11Buffer* buffer = perFrame->CB();
	context->CSSetConstantBuffers(3, 1, &buffer);
	ID3D11ShaderResourceView* srv = deformationTileMask->srv.get();
	context->CSSetShaderResources(5, 1, &srv);
}

void GrassCollision::BindDeformationResources()
{
	auto* context = globals::d3d::context;
	ID3D11Buffer* buffers[] = { vertexCB->CB() };
	ID3D11ShaderResourceView* srvs[] = {
		deformationTextures[currentTextureIndex]->srv.get(),
		deformationTextures[currentTextureIndex ^ 1]->srv.get()
	};
	ID3D11SamplerState* samplers[] = { deformationSampler.get() };
	context->VSSetConstantBuffers(11, ARRAYSIZE(buffers), buffers);
	context->VSSetShaderResources(100, ARRAYSIZE(srvs), srvs);
	context->VSSetSamplers(15, ARRAYSIZE(samplers), samplers);
}

void GrassCollision::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	// Older saves stored the compression reach as a 0-1 fraction; the current range is 10-100.
	if (std::isfinite(settings.CompressionHeight) && settings.CompressionHeight <= LEGACY_COMPRESSION_HEIGHT_FRACTION_THRESHOLD)
		settings.CompressionHeight *= LEGACY_COMPRESSION_HEIGHT_FRACTION_TO_PERCENT;

	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	};
	sanitize(settings.CollisionRadiusScale, defaults.CollisionRadiusScale, MIN_COLLISION_RADIUS_SCALE, MAX_COLLISION_RADIUS_SCALE);
	sanitize(settings.GrassInteractionRadius, defaults.GrassInteractionRadius, MIN_GRASS_INTERACTION_RADIUS, MAX_GRASS_INTERACTION_RADIUS);
	sanitize(settings.CollisionImpactStrength, defaults.CollisionImpactStrength, MIN_COLLISION_IMPACT_STRENGTH, MAX_COLLISION_IMPACT_STRENGTH);
	sanitize(settings.SpringStrength, defaults.SpringStrength, MIN_SPRING_STRENGTH, MAX_SPRING_STRENGTH);
	sanitize(settings.Damping, defaults.Damping, MIN_DAMPING, MAX_DAMPING);
	sanitize(settings.MaximumBend, defaults.MaximumBend, MIN_MAXIMUM_BEND, MAX_MAXIMUM_BEND);
	sanitize(settings.MaximumCompression, defaults.MaximumCompression, MIN_MAXIMUM_COMPRESSION, MAX_MAXIMUM_COMPRESSION);
	sanitize(settings.CompressionHeight, defaults.CompressionHeight, MIN_COMPRESSION_HEIGHT, MAX_COMPRESSION_HEIGHT);
	sanitize(settings.MaximumCompressibleGrassHeight, defaults.MaximumCompressibleGrassHeight,
		MIN_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT, MAX_MAXIMUM_COMPRESSIBLE_GRASS_HEIGHT);
	sanitize(settings.CompressionRecovery, defaults.CompressionRecovery, MIN_COMPRESSION_RECOVERY, MAX_COMPRESSION_RECOVERY);
	sanitize(settings.WindStormBoost, defaults.WindStormBoost, 0.0f, 2.0f);
	sanitize(settings.WindGustStrength, defaults.WindGustStrength, 0.0f, 2.0f);
	sanitize(settings.WindFlutterStrength, defaults.WindFlutterStrength, 0.0f, 2.0f);
	sanitize(settings.WindFlutterSpeed, defaults.WindFlutterSpeed, 2.0f, 15.0f);
	sanitize(settings.WindStormRipple, defaults.WindStormRipple, 0.0f, 1.0f);
	sanitize(settings.WindStormWaveSpeed, defaults.WindStormWaveSpeed, 0.0f, 2.0f);
	sanitize(settings.WindStormWaveVariation, defaults.WindStormWaveVariation, 0.0f, 1.0f);
	sanitize(settings.WindFrontSpeed, defaults.WindFrontSpeed, kMinFrontSpeed, 4000.0f);
}

void GrassCollision::SaveSettings(json& o_json)
{
	o_json = settings;
}

void GrassCollision::RestoreDefaultSettings()
{
	settings = {};
}

void GrassCollision::PostPostLoad()
{
	Hooks::Install();
}

void GrassCollision::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>(), "GrassCollision::PerFrame");
	vertexCB = new ConstantBuffer(ConstantBufferDesc<VertexData>(), "GrassCollision::VertexData");
	windCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<GrassWindCB>(), "GrassCollision::WindCB");

	const float clearValue[4] = {};
	for (uint textureIndex = 0; textureIndex < 2; ++textureIndex) {
		D3D11_TEXTURE2D_DESC texDesc = {
			.Width = FIELD_TEXTURE_SIZE,
			.Height = FIELD_TEXTURE_SIZE,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
		};

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		const std::string deformationName = std::format("GrassCollision::Deformation{}", textureIndex);
		deformationTextures[textureIndex] = new Texture2D(texDesc, deformationName.c_str());
		deformationTextures[textureIndex]->CreateSRV(srvDesc);
		deformationTextures[textureIndex]->CreateUAV(uavDesc);

		texDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;
		const std::string velocityName = std::format("GrassCollision::Velocity{}", textureIndex);
		velocityTextures[textureIndex] = new Texture2D(texDesc, velocityName.c_str());
		velocityTextures[textureIndex]->CreateSRV(srvDesc);
		velocityTextures[textureIndex]->CreateUAV(uavDesc);

		globals::d3d::context->ClearUnorderedAccessViewFloat(deformationTextures[textureIndex]->uav.get(), clearValue);
		globals::d3d::context->ClearUnorderedAccessViewFloat(velocityTextures[textureIndex]->uav.get(), clearValue);
	}

	{
		const D3D11_TEXTURE2D_DESC texDesc = {
			.Width = FIELD_TEXTURE_SIZE / 8,
			.Height = FIELD_TEXTURE_SIZE / 8,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R8_UNORM,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS
		};
		deformationTileMask = new Texture2D(texDesc, "GrassCollision::DeformationTileMask");
		deformationTileMask->CreateSRV({ .Format = texDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MipLevels = 1 } });
		deformationTileMask->CreateUAV({ .Format = texDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D });
		globals::d3d::context->ClearUnorderedAccessViewFloat(deformationTileMask->uav.get(), clearValue);
	}

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, deformationSampler.put()));
	Util::SetResourceName(deformationSampler.get(), "GrassCollision::DeformationSampler");

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(BoundingBoxPacked);
		sbDesc.ByteWidth = sizeof(BoundingBoxPacked) * MAX_BOUNDING_BOXES;
		collisionBoundingBoxes = eastl::make_unique<Buffer>(sbDesc, nullptr, "GrassCollision::BoundingBoxes");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_BOUNDING_BOXES;
		collisionBoundingBoxes->CreateSRV(srvDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(CollisionShapePacked);
		sbDesc.ByteWidth = sizeof(CollisionShapePacked) * MAX_COLLISIONS;
		collisionInstances = eastl::make_unique<Buffer>(sbDesc, nullptr, "GrassCollision::Instances");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = MAX_COLLISIONS;
		collisionInstances->CreateSRV(srvDesc);
	}
}

bool GrassCollision::HasShaderDefine(RE::BSShader::Type shaderType)
{
	switch (shaderType) {
	case RE::BSShader::Type::Grass:
		return true;
	default:
		return false;
	}
}

void GrassCollision::Hooks::MainUpdate_QueueCollisions::thunk()
{
	func();
	globals::features::grassCollision.QueueCollisions();
}

void GrassCollision::Hooks::BSGrassShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::grassCollision.Update();
	func(This, Pass, RenderFlags);
}

void GrassCollision::ClearShaderCache()
{
	if (collisionUpdateCS)
		collisionUpdateCS->Release();
	collisionUpdateCS = nullptr;
	collisionUpdateCSFailed = false;
}

ID3D11ComputeShader* GrassCollision::GetCollisionUpdateCS()
{
	if (!collisionUpdateCS && !collisionUpdateCSFailed) {
		logger::debug("Compiling CollisionUpdateCS");
		collisionUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\GrassCollision\\CollisionUpdateCS.hlsl", {}, "cs_5_0"));
		if (!collisionUpdateCS) {
			collisionUpdateCSFailed = true;
			logger::error("[GRASS COLLISION] CollisionUpdateCS failed to compile; grass will not react to actors");
		}
	}
	return collisionUpdateCS;
}

void GrassCollision::UpdateCollisionTexture()
{
	auto context = globals::d3d::context;
	// The output field may still be bound to the vertex stage as last frame's previous field.
	ID3D11ShaderResourceView* nullVertexSrvs[2] = {};
	context->VSSetShaderResources(100, ARRAYSIZE(nullVertexSrvs), nullVertexSrvs);

	auto* shader = settings.EnableGrassCollision ? GetCollisionUpdateCS() : nullptr;
	if (!shader) {
		// No simulation: leave both fields flat so the vertex shader applies no deformation.
		if (fieldsFlat)
			return;
		fieldsFlat = true;
		const float clearColor[4] = {};
		globals::profiler->BeginPass("GrassCollision::Clear");
		for (uint textureIndex = 0; textureIndex < 2; ++textureIndex) {
			context->ClearUnorderedAccessViewFloat(deformationTextures[textureIndex]->uav.get(), clearColor);
			context->ClearUnorderedAccessViewFloat(velocityTextures[textureIndex]->uav.get(), clearColor);
		}
		context->ClearUnorderedAccessViewFloat(deformationTileMask->uav.get(), clearColor);
		globals::profiler->EndPass();
		return;
	}

	fieldsFlat = false;
	const uint outputTextureIndex = currentTextureIndex ^ 1;
	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->CSSetConstantBuffers(0, 1, buffers);

	ID3D11ShaderResourceView* srvs[] = {
		collisionBoundingBoxes->srv.get(),
		collisionInstances->srv.get(),
		deformationTextures[currentTextureIndex]->srv.get(),
		velocityTextures[currentTextureIndex]->srv.get()
	};
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

	ID3D11UnorderedAccessView* uavs[] = {
		deformationTextures[outputTextureIndex]->uav.get(),
		velocityTextures[outputTextureIndex]->uav.get(),
		deformationTileMask->uav.get()
	};
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(shader, nullptr, 0);
	globals::profiler->BeginPass("GrassCollision::CollisionUpdate");
	context->Dispatch(FIELD_TEXTURE_SIZE / 8, FIELD_TEXTURE_SIZE / 8, 1);
	globals::profiler->EndPass();
	currentTextureIndex = outputTextureIndex;

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11Buffer* nullBuffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &nullBuffer);

	ID3D11ShaderResourceView* nullSrvs[ARRAYSIZE(srvs)] = {};
	context->CSSetShaderResources(0, ARRAYSIZE(nullSrvs), nullSrvs);
	ID3D11UnorderedAccessView* nullUavs[ARRAYSIZE(uavs)] = {};
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(nullUavs), nullUavs, nullptr);
}
#undef I18N_KEY_PREFIX
