#include "Common/MeshInstance.hlsli"

struct Candidate
{
	MeshInstance Transform;
	float4 Sphere;
	uint IndexCount;
	uint BatchSize;
	uint FirstIndex;
	int BaseVertex;
};

cbuffer CullParams : register(b0)
{
	row_major float4x4 ViewProjection;
	float4 Camera;
	float4 PreviousCamera;
	float2 DepthSize;
	uint MipCount;
	uint CandidateCount;
};

StructuredBuffer<Candidate> Candidates : register(t0);
Texture2D<float> Depth : register(t1);
RWBuffer<uint> Arguments : register(u0);
RWStructuredBuffer<MeshInstance> Visible : register(u1);

// For each projected component z/w the change over a sphere is bounded by
// r * length(rowZ - (z/w) * rowW) / minW. Crossing the eye plane is inconclusive.
bool Occluded(float4 sphere)
{
	if (!MipCount || !all(isfinite(sphere)) || !(sphere.w > 0))
		return false;
	float4 clip = mul(ViewProjection, float4(sphere.xyz - Camera.xyz, 1));
	float3 w = ViewProjection[3].xyz;
	float minW = clip.w - sphere.w * length(w);
	if (!(minW > 1) || !all(isfinite(clip)))
		return false;
	float3 center = clip.xyz / clip.w;
	float3 extent = sphere.w / minW * float3(
		length(ViewProjection[0].xyz - center.x * w),
		length(ViewProjection[1].xyz - center.y * w),
		length(ViewProjection[2].xyz - center.z * w));
	float nearZ = center.z - extent.z - 2e-5;
	if (!(nearZ > 0 && nearZ < 1) || !all(isfinite(extent)))
		return false;

	float2 uv = center.xy * float2(0.5, -0.5) + 0.5;
	float2 lo = (uv - extent.xy * 0.5) * DepthSize - 1;
	float2 hi = (uv + extent.xy * 0.5) * DepthSize + 1;
	if (any(hi < 0) || any(lo >= DepthSize))
		return false;
	uint2 a = uint2(max(0, lo));
	uint2 b = uint2(min(ceil(DepthSize) - 1, hi));
	uint span = max(b.x - a.x, b.y - a.y);
	uint mip = min(MipCount - 1, (uint)max(0, (int)firstbithigh(span) - 1));
	a >>= mip;
	b >>= mip;
	if (any(b - a > 6))
		return false;
	[loop] for (uint y = a.y; y <= b.y; ++y) {
		[loop] for (uint x = a.x; x <= b.x; ++x) {
			float z = Depth.Load(int3(x, y, mip));
			if (!(z > 0 && z < nearZ))
				return false;
		}
	}
	return true;
}

// Only batch heads own an argument record. Their disjoint output ranges
// preserve submission order, including ties at equal depth.
[numthreads(64, 1, 1)]
void main(uint first : SV_DispatchThreadID)
{
	if (first >= CandidateCount)
		return;
	uint count = Candidates[first].BatchSize;
	if (!count)
		return;
	uint live = 0;
	[loop] for (uint i = 0; i < count; ++i) {
		Candidate c = Candidates[first + i];
		if (Occluded(c.Sphere))
			continue;
		if (count > 1) {
			[unroll] for (uint row = 0; row < 3; ++row) {
				c.Transform.Current[row].w -= Camera[row];
				c.Transform.Previous[row].w -= PreviousCamera[row];
			}
			Visible[first + live] = c.Transform;
		}
		++live;
	}
	uint base = first * 5;
	Arguments[base] = Candidates[first].IndexCount;
	Arguments[base + 1] = live;
	Arguments[base + 2] = Candidates[first].FirstIndex;
	Arguments[base + 3] = asuint(Candidates[first].BaseVertex);
	Arguments[base + 4] = 0;
}
