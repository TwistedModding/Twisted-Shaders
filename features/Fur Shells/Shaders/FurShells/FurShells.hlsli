#ifndef __FUR_SHELLS_HLSLI__
#define __FUR_SHELLS_HLSLI__

namespace FurShells
{
	// Lighting leaves no constant buffer slot free in both stages, so the one buffer is bound at a slot per stage
#if defined(VSHADER)
	cbuffer FurShellData : register(b7)
#else
	cbuffer FurShellData : register(b10)
#endif
	{
		float Length;
		float ShellCount;
		float Droop;
		float RootThreshold;
		float TipThreshold;
		float RootDarkening;
		float ShellColor;
		float RootTest;
		float Density;
		float TipWeight;
		float SingleChannel;  // BC4, R8 and R16 shells sample as (r, 0, 0, 1): the strand mask is in red
		float ShellEncoding;  // 1 when only the shell texture is sRGB, -1 when only the diffuse is, else 0
		float3 Inertia;
	};

#if defined(PSHADER)
	Texture2D<float4> TexShell : register(t124);
	Texture2D<float4> TexDepth : register(t107);

	float GetStrandAlpha(float4 shellSample)
	{
		return SingleChannel > 0.0 ? shellSample.r : shellSample.a;
	}

	/** @brief Shell colour in the diffuse texture's encoding, so both go through the same conversion to working space. */
	float3 GetShellColor(float4 shellSample)
	{
		float3 color = shellSample.rgb;
		if (ShellEncoding > 0.0)
			color = TransferFunctions::LinearToSRGB(color);
		else if (ShellEncoding < 0.0)
			color = TransferFunctions::SRGBToLinear(color);
		return color;
	}

	static const float RootSlopeBias = 0.25;
	static const float RootTexelAreaMin = 0.25;
	static const float RootTexelAreaMax = 4.0;
	static const float RootTexelConditioningMin = 0.25;

	float2 GetRootUv(float4 rootPosition)
	{
		return rootPosition.xy / rootPosition.w * float2(0.5, -0.5) + 0.5;
	}

	/**
	 * @brief True when the scene depth at the strand's root lies in front of it.
	 * The root depth is moved to the depth texel's centre along its screen gradient, so slanted
	 * surfaces do not occlude themselves. Ill-conditioned texel mappings fall back to an fwidth bias.
	 * @param uvDx,uvDy Screen derivatives of GetRootUv(rootPosition).
	 * @param depthSlope Screen derivatives of rootPosition.w.
	 */
	bool IsRootCovered(float4 rootPosition, float2 uvDx, float2 uvDy, float2 depthSlope)
	{
		const float2 uv = GetRootUv(rootPosition);
		const float2 uvToTexel = FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy;
		const float2 texel = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv) * SharedData::BufferDim.xy;
		const float2 texelDx = uvDx * uvToTexel;
		const float2 texelDy = uvDy * uvToTexel;
		const float jacobianDet = texelDx.x * texelDy.y - texelDx.y * texelDy.x;
		const float maxStretch = max(dot(texelDx, texelDx), dot(texelDy, texelDy));
		const int2 coord = int2(texel);

		float rootDepth = rootPosition.w;
		float slope = abs(depthSlope.x) + abs(depthSlope.y);
		[flatten] if (jacobianDet > RootTexelAreaMin && jacobianDet < RootTexelAreaMax && jacobianDet > RootTexelConditioningMin * maxStretch)
		{
			const float2 gradient = float2(depthSlope.x * texelDy.y - depthSlope.y * texelDx.y, depthSlope.y * texelDx.x - depthSlope.x * texelDy.x) / jacobianDet;
			rootDepth += dot(gradient, float2(coord) + 0.5 - texel);
			slope = RootSlopeBias * (abs(gradient.x) + abs(gradient.y));
		}

		const float sceneDepth = SharedData::GetScreenDepth(TexDepth.Load(int3(coord, 0)).x);
		const float bias = 0.03 + slope + 2e-8 * rootPosition.w * rootPosition.w;
		return RootTest > 0.0 && rootPosition.w > 0.0 && all(uv == saturate(uv)) && sceneDepth < rootDepth - bias;
	}

	static const float CoverageSpread = 0.75;
	static const float CoverageLod = 3.0;

	float GetCoverage(float alpha, float threshold, float2 uvDx, float2 uvDy)
	{
		uint width, height, levels;
		TexShell.GetDimensions(0, width, height, levels);
		float2 dx = uvDx * float2(width, height);
		float2 dy = uvDy * float2(width, height);
		float lod = 0.5 * log2(max(max(dot(dx, dx), dot(dy, dy)), 1e-8)) + SharedData::MipBias;
		float spread = CoverageSpread * saturate(lod / CoverageLod) * alpha;
		return saturate((alpha + spread - threshold) / max(2.0 * spread, 1e-4));
	}

	/** @brief Strand survival weight: distance and size thinning for every layer, and the fractional share of the tip layer. */
	float GetLayerWeight(float shell)
	{
		return Density * (shell >= 0.999 ? TipWeight : 1.0);
	}

	float GetDarkening(float shell, float facing)
	{
		return lerp(1.0, lerp(RootDarkening, 1.0, shell), smoothstep(0.0, 0.5, facing));
	}
#endif

#if defined(VSHADER)
#	if defined(MODELSPACENORMALS)
	Texture2D<float4> TexModelNormal : register(t126);

	float3 GetModelNormal(float2 uv)
	{
		uint width, height, levels;
		TexModelNormal.GetDimensions(0, width, height, levels);
		uint mip = min(uint(max(int(firstbithigh(max(width, height))), 9) - 9), max(levels, 1u) - 1u);
		uint2 size = max(uint2(width, height) >> mip, 1u);
		uint2 texel = min(uint2(frac(uv) * float2(size)), size - 1u);
		float3 normal = TexModelNormal.Load(int3(texel, mip)).xzy * 2.0 - 1.0;
		return normal * rsqrt(max(dot(normal, normal), 1e-6));
	}
#	endif

	static const float MaxBend = 1.0;

	/** @brief Height of an instance's layer, 1 for the first instance down to 0 for the base surface. */
	float GetShell(uint instanceID)
	{
		return saturate((ShellCount - float(instanceID)) / max(ShellCount, 1.0));
	}

	/**
	 * @brief World-space offset of a shell layer: droop pulls it down, and inertia lags it behind the mesh's motion.
	 * @details Both grow with layer height so the root stays put. The lag is limited to MaxBend of the layer's own height,
	 *          in world units, so layers never separate.
	 * @param a_worldScale Length of the fur direction carried to world space, the mesh's scale along it.
	 */
	float3 GetDisplacement(float a_shell, float a_worldScale)
	{
		float droop = min(Droop * a_shell * a_shell, Length * a_shell);
		float3 lag = Inertia * (a_shell * a_shell);
		float limit = MaxBend * Length * a_worldScale * a_shell * a_shell;
		float lagLength = length(lag);
		return float3(0.0, 0.0, -droop) + (lagLength > limit ? lag * (limit / lagLength) : lag);
	}
#endif
}

#endif  // __FUR_SHELLS_HLSLI__
