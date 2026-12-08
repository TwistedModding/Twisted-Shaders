float3 DecodeFluidScene(float3 stored) { return stored; }
float3 DecodeFluidRadiance(float3 stored) { return stored; }
float3 EncodeFluidScene(float3 linearColor) { return linearColor; }

#include "BodyFluids/TransmissionResolve.hlsli"
