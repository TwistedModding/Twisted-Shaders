#include "GPUShadows/Common.hlsli"

struct Update
{
	GPUShadows::Instance Data;
	uint Index;
};

cbuffer UpdateConstants : register(b0)
{
	uint UpdateCount;
	uint3 UpdatePadding;
};

StructuredBuffer<Update> Updates : register(t0);
RWStructuredBuffer<GPUShadows::Instance> Instances : register(u0);

// Writes the instances that changed this frame into the persistent buffer
[numthreads(64, 1, 1)] void main(uint id : SV_DispatchThreadID) {
	if (id < UpdateCount)
		Instances[Updates[id].Index] = Updates[id].Data;
}
