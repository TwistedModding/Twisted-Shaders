#include "GrassCollision/GrassCollisionField.hlsli"

cbuffer PerFrameCB : register(b0)
{
	float2 PosOffset;   // cell origin in camera space
	uint2 ArrayOrigin;  // xy: array origin (clipmap wrapping)
	int2 ValidMargin;
	float TimeDelta;
	uint BoundingBoxCount;
	float GrassInteractionRadius;
	float CollisionStrength;
	float SpringStrength;
	float Damping;
	float MaximumBend;
	float MaximumCompression;
	float CompressionRecovery;
}

struct BoundingBoxPacked
{
	float2 MinExtent;
	float2 MaxExtent;
	uint IndexStart;
	uint IndexEnd;
	float2 pad0;
};

StructuredBuffer<BoundingBoxPacked> CollisionBoundingBoxes : register(t0);

struct CollisionShapePacked
{
	float4 CurrentPointAAndRadius;
	float4 CurrentPointB;
	float4 PreviousPointA;
	float4 PreviousPointB;
};

StructuredBuffer<CollisionShapePacked> CollisionInstances : register(t1);
Texture2D<float4> PreviousDeformation : register(t2);
Texture2D<float2> PreviousVelocity : register(t3);
RWTexture2D<float4> Deformation : register(u0);
RWTexture2D<float2> Velocity : register(u1);
RWTexture2D<unorm float> DeformationTileMask : register(u2);

groupshared BoundingBoxPacked SharedBoundingBoxes[64];
groupshared uint SharedTileActive;

float2 ClosestPointOnSegment(float2 position, float2 pointA, float2 pointB)
{
	float2 segment = pointB - pointA;
	float segmentLengthSquared = dot(segment, segment);
	float segmentPosition = segmentLengthSquared > EPSILON_WIND_RESPONSE ?
	                            saturate(dot(position - pointA, segment) / segmentLengthSquared) :
	                            0.0;
	return pointA + segment * segmentPosition;
}

// Each texel is a damped spring: xy bend (radians, world space) and z vertical compression.
[numthreads(8, 8, 1)] void main(
	uint3 groupId : SV_GroupID, uint3 dispatchThreadId : SV_DispatchThreadID,
	uint3 groupThreadId : SV_GroupThreadID, uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0)
		SharedTileActive = 0;
	if (groupIndex < BoundingBoxCount)
		SharedBoundingBoxes[groupIndex] = CollisionBoundingBoxes[groupIndex];
	GroupMemoryBarrierWithGroupSync();

	const uint TEXTURE_SIZE = GrassCollision::TEXTURE_SIZE;
	const float WORLD_SIZE = GrassCollision::WORLD_SIZE;
	const float COLLISION_ACCELERATION = 50.0;
	int2 cellID = int2((dispatchThreadId.xy + TEXTURE_SIZE - ArrayOrigin) % TEXTURE_SIZE);
	float2 cellCentreMS = float2(cellID) + 0.5 - TEXTURE_SIZE * 0.5;
	cellCentreMS = cellCentreMS / TEXTURE_SIZE * WORLD_SIZE + PosOffset;

	// Newly exposed clipmap texels must not reuse stale state.
	int2 validMin = max(int2(0, 0), ValidMargin);
	int2 validMax = int2(TEXTURE_SIZE - 1, TEXTURE_SIZE - 1) + min(int2(0, 0), ValidMargin);
	bool isValid = all(cellID >= validMin) && all(cellID <= validMax);

	float2 bend = 0.0;
	float2 velocity = 0.0;
	float compression = 0.0;
	float2 previousBend = 0.0;
	float previousCompression = 0.0;
	if (isValid) {
		float4 previousState = PreviousDeformation.Load(int3(dispatchThreadId.xy, 0));
		bend = previousBend = previousState.xy;
		compression = previousCompression = previousState.z;
		velocity = PreviousVelocity.Load(int3(dispatchThreadId.xy, 0));
	}

	// Push away from the closest point on each capsule's swept path since last frame.
	float2 collisionAcceleration = 0.0;
	float collisionCompression = 0.0;
	for (uint i = 0; i < BoundingBoxCount; ++i) {
		BoundingBoxPacked boundingBox = SharedBoundingBoxes[i];
		if (all(cellCentreMS >= boundingBox.MinExtent && cellCentreMS <= boundingBox.MaxExtent)) {
			for (uint j = boundingBox.IndexStart; j < boundingBox.IndexEnd; ++j) {
				CollisionShapePacked collider = CollisionInstances[j];
				float2 currentA = collider.CurrentPointAAndRadius.xy;
				float2 currentB = collider.CurrentPointB.xy;
				float2 previousA = collider.PreviousPointA.xy;
				float2 previousB = collider.PreviousPointB.xy;
				float2 currentCentre = (currentA + currentB) * 0.5;
				float2 previousCentre = (previousA + previousB) * 0.5;
				float projectedHalfLength = 0.5 * max(length(currentB - currentA), length(previousB - previousA));
				float radius = collider.CurrentPointAAndRadius.w + projectedHalfLength + max(GrassInteractionRadius, 0.0);
				float2 closestPoint = ClosestPointOnSegment(cellCentreMS, previousCentre, currentCentre);
				float2 delta = cellCentreMS - closestPoint;
				float distanceToSweep = length(delta);
				float penetration = radius - distanceToSweep;
				if (penetration > 0.0) {
					float penetrationRatio = saturate(penetration / max(radius, EPSILON_WIND_GEOMETRY));
					float2 movement = currentCentre - previousCentre;
					float2 fallbackDirection = dot(movement, movement) > EPSILON_WIND_RESPONSE ?
					                               normalize(float2(-movement.y, movement.x)) :
					                               float2(1.0, 0.0);
					float2 outwardDirection = distanceToSweep > EPSILON_WIND_GEOMETRY ? delta / distanceToSweep : fallbackDirection;
					collisionAcceleration += outwardDirection * penetrationRatio;
					collisionCompression = max(collisionCompression, penetrationRatio);
				}
			}
		}
	}

	// Backward Euler spring step, stable at any time step.
	collisionAcceleration *= max(CollisionStrength, 0.0) * COLLISION_ACCELERATION;
	float springStrength = max(SpringStrength, 0.0);
	float springDenominator = 1.0 + max(Damping, 0.0) * TimeDelta + springStrength * TimeDelta * TimeDelta;
	velocity = (velocity + collisionAcceleration * TimeDelta - bend * springStrength * TimeDelta) / springDenominator;
	bend += velocity * TimeDelta;

	float maximumBend = max(MaximumBend, 0.0);
	float bendMagnitude = length(bend);
	if (bendMagnitude > maximumBend && bendMagnitude > EPSILON_WIND_RESPONSE) {
		float2 bendDirection = bend / bendMagnitude;
		bend = bendDirection * maximumBend;
		velocity -= bendDirection * max(dot(velocity, bendDirection), 0.0);
	}

	float maximumCompression = max(MaximumCompression, 0.0);
	compression *= exp(-max(CompressionRecovery, 0.0) * TimeDelta);
	compression = clamp(max(compression, collisionCompression * maximumCompression), 0.0, maximumCompression);
	Deformation[dispatchThreadId.xy] = float4(bend, compression, 0.0);
	Velocity[dispatchThreadId.xy] = velocity;

	// Below this the deformation moves a 256-unit blade by less than 0.03 units.
	const float ACTIVE_DEFORMATION = 1e-4;
	if (max(max(length(bend), length(previousBend)), max(compression, previousCompression)) > ACTIVE_DEFORMATION)
		InterlockedOr(SharedTileActive, 1u);

	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0)
		DeformationTileMask[groupId.xy] = SharedTileActive ? 1.0 : 0.0;
}
