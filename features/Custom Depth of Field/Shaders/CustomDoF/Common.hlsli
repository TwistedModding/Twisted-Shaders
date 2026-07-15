#ifndef __CUSTOM_DOF_COMMON_HLSL__
#define __CUSTOM_DOF_COMMON_HLSL__

// Custom Depth of Field — shared constant buffer, samplers and helpers.
//
// The blur model is a compute port of Marty McFly's Advanced Depth of Field:
// a signed circle-of-confusion (negative = near field, positive = far field),
// a polygonal bokeh gather and a separable gaussian post-blur. All passes share
// this constant buffer (b1). The feature is fully self-contained: depth is
// linearised here using CameraData rather than pulling in SharedData.hlsli.

cbuffer CustomDoFCB : register(b1)
{
	float2 FullRes;     // full-resolution pixel dimensions (dynamic-res aware)
	float2 RcpFullRes;  // 1 / FullRes
	float2 HalfRes;     // blur-resolution pixel dimensions
	float2 RcpHalfRes;  // 1 / HalfRes

	float2 DynamicResUVMax;  // upper UV bound of the valid (rendered) region
	float ManualFocus;       // manual focus distance, normalised depth [0,1]
	float DepthLinearizeRatio;  // far/near ratio for ADOF depth linearisation (ENB hardcodes 3000)

	float NearBlurCurve;   // ADOF near blur curve exponent shaper
	float FarBlurCurve;    // ADOF far blur curve exponent shaper
	float HyperFocus;      // hyperfocal normalised distance
	float NearBlurStrength;  // multiplier on near CoC

	float FarBlurStrength;  // multiplier on far CoC
	float MaxCoCRadius;     // clamp on |CoC| -> blur radius, full-res pixels
	float BokehIntensity;   // 0 = averaged disc, 1 = max (bright bokeh highlights)
	float ShapeRadius;      // bokeh disc size scalar

	int ShapeVertices;     // polygon sides (3..9)
	int ShapeQuality;      // gather rings
	float ShapeCurvature;  // -1 round .. +1 straight edges (roundness)
	float ShapeRotation;   // radians

	float ShapeAnamorph;  // anamorphic squeeze (x scale)
	float GaussianWidth;  // gaussian post-blur width
	float2 GaussAxis;     // (1,0) horizontal or (0,1) vertical, set per dispatch

	float ChromaAmount;  // chromatic aberration amount at bokeh borders
	int ChromaMode;      // 0..2 channel rotation
	float2 AutofocusCenter;

	float AutofocusRadius;
	float FocusLerp;        // temporal focus blend (auto only), saturate(speed*dt)
	uint EnableAutofocus;   // 0/1
	uint DebugView;         // 0 = scene, 1 = CoC, 2 = normalised depth heatmap

	float FpsHandCutoff;   // normalised depth below which CoC is forced to 0
	float DownsampleScale;  // HalfRes / FullRes
	uint FrameIndex;        // for sub-pixel ring jitter
	float CoCAlphaScale;    // packs |CoC| into [0,1] for storage in alpha

	// Active render region (dynamic resolution / pre-upscale area, in pixels). With
	// upscaling (DLSS/FSR) the scene only fills this top-left sub-rect of kMAIN; passes
	// dispatch over and write only this region so the un-rendered border is untouched.
	uint ActiveWidth;
	uint ActiveHeight;
	uint HalfActiveWidth;
	uint HalfActiveHeight;

	// Autofocus clamp band, in ADOF-normalised depth ([0,1]). The autofocus result is
	// clamped to [x, y]: the lower bound stops focus collapsing to the camera (which would
	// blur the entire frame); the upper bound — kept at/just above HyperFocus — stops focus
	// running off to the sky/far plane (which, with near blur off, removes ALL blur). These
	// reuse the old, unused jitter slots so the CB layout is unchanged.
	float2 FocusBand;   // {min, max}
	float FocusNearBias;  // inverse-depth autofocus bias constant (small = snap to nearest)
	float FocusSkyReject;  // normalised depth above which samples are treated as sky (excluded)

	float4 CameraData;  // {far, near, far-near, far*near}

	// Target focus published by the TargetFocusNG broker plugin (TDM lock-on target,
	// dialogue speaker, or an external mod via its API). Distance is world (game)
	// units from the camera; blend is the smoothed 0..1 activation (0 = inactive).
	float TargetFocusDistance;
	float TargetFocusBlend;
	float2 TargetFocusPad;

	// Up to 4 ADDITIONAL focal planes beyond the primary (split-diopter): world-unit
	// camera distances with per-plane 0..1 blends (0 = slot unused). Consumed by the
	// CoC pass via MultiTargetCoC().
	float4 ExtraFocusDistance;
	float4 ExtraFocusBlend;
}

SamplerState PointClampSampler : register(s0);
SamplerState LinearClampSampler : register(s1);

// LinearizeDepth: raw depth-buffer value -> normalised [0,1] (0 = near, 1 = far), in ADOF's
// space so the focus/hyperfocal .ini values map directly. Marty's ENB ADOF hardcodes
// `x / (3000 - 2999*x)`, i.e. a fixed far/near ratio of 3000 baked into ENB's depth space.
// The focus (0.05), hyperfocal (0.052) etc. .ini values are tuned in THAT space, so we
// replicate it exactly: `raw / (R - (R-1)*raw)` with R = DepthLinearizeRatio (default 3000).
// (A previous version used the live camera far/near here, which for Skyrim's enormous far
// plane is far larger than 3000 and crushed every useful depth toward 0 -> almost no blur.)
float LinearizeDepth(float rawDepth)
	{
		float R = max(DepthLinearizeRatio, 1.0001);
		return rawDepth * rcp(R - (R - 1.0) * rawDepth);
	}

	// World-space camera distance (game units) -> ADOF-normalised depth, so a
	// broker-published target distance lands in the same space as LinearizeDepth
	// outputs. Inverts the standard projection (viewZ = far*near / (far - raw*(far-near)))
	// to recover the raw depth-buffer value that distance would produce, then applies
	// the same ADOF ratio mapping. CameraData = {far, near, far-near, far*near}.
	float WorldDistanceToNormalizedDepth(float distance)
	{
		float d = max(distance, CameraData.y + 1e-2);
		float raw = saturate(CameraData.x * (d - CameraData.y) * rcp(d * max(CameraData.z, 1e-4)));
		return LinearizeDepth(raw);
	}

	// Colour (kMAIN) is full output resolution post-upscale: valid across the whole
	// texture, so clamp colour samples to the full [0,1] range.
	float2 ClampUV(float2 uv)
	{
		return clamp(uv, 0.0.xx, 1.0.xx - RcpFullRes);
	}

	// Depth is still at render resolution, occupying only the top-left DynamicResUVMax
	// fraction of its (full-size) texture. Map a full-screen UV into that sub-rect.
	float2 DepthUV(float2 uv)
	{
		return clamp(uv * DynamicResUVMax, 0.0.xx, DynamicResUVMax - RcpFullRes);
	}

	// Firefly suppression for the bokeh gather. Accumulating raw HDR samples lets a single
	// bright sub-pixel (sky/sun through foliage) dominate the disc; as TAA/DLSS jitter
	// shifts which bright pixel is gathered each frame, the highlight sparkles ("edge
	// shimmer"). Gathering in tone-mapped space (Reinhard down -> average -> inverse up)
	// is energy-preserving and stops any one bright sample from dominating.
	float MaxComponent(float3 c)
	{
		return max(c.r, max(c.g, c.b));
	}
	float3 TonemapDown(float3 c)
	{
		c = max(0.0.xxx, c);
		return c * rcp(1.0 + MaxComponent(c));
	}
	float3 TonemapUp(float3 c)
	{
		return c * rcp(max(1e-4, 1.0 - MaxComponent(c)));
	}

	// ADOF CircleOfConfusion. depthLin / focusLin are LinearizeDepth() outputs ([0,1]).
	// Returns the signed circle of confusion: negative = near field, positive = far field.
	// Mirrors Marty's math: hyperfocal scaling (saturate(x / HyperFocus)) then a near
	// branch (ratio shaped by 2^(-0.5*NearBlurCurve^2)) or far branch (normalised by
	// 2^(FarBlurCurve^2)). NearBlurStrength / FarBlurStrength act as the .ini near/far
	// blur multipliers.
	float CircleOfConfusion(float depthLin, float focusLin)
	{
		float handdepth = depthLin;
		float2 dd = saturate(float2(depthLin, focusLin) / max(HyperFocus, 1e-4));

		float coc;
		if (dd.x < dd.y) {
			coc = dd.x / max(dd.y, 1e-5) - 1.0;  // [-1, 0)
			coc = ldexp(coc, -0.5 * NearBlurCurve * NearBlurCurve) * NearBlurStrength;
		} else {
			coc = (dd.x - dd.y) / (ldexp(dd.y, FarBlurCurve * FarBlurCurve) - dd.y + 1e-6);
			coc = saturate(coc) * FarBlurStrength;
		}

		// ADOF first-person weapon protection: geometry nearer than the hand cutoff
		// stays sharp (CoC 0) so the viewmodel weapon is never blurred.
		if (handdepth < FpsHandCutoff)
			coc = 0.0;

		return clamp(coc, -1.0, 1.0);
	}

	// Split-diopter: fold the additional broker focal planes into a pixel's CoC. Each
	// active plane proposes its own CoC (the pixel's blur if focus sat on that plane),
	// eased toward the base CoC by the plane's blend so planes appear and disappear
	// smoothly. The pixel keeps whichever candidate leaves it sharpest (min |CoC|) —
	// extra planes only ever ADD sharpness, never blur something the base focus keeps
	// sharp. Cost: up to 4 extra CircleOfConfusion evaluations in the CoC pass only.
	float MultiTargetCoC(float depthLin, float baseCoC)
	{
		float coc = baseCoC;
		[unroll] for (uint i = 0u; i < 4u; i++)
		{
			float blend = saturate(ExtraFocusBlend[i]);
			if (blend > 1e-4) {
				float planeLin = WorldDistanceToNormalizedDepth(ExtraFocusDistance[i]);
				float planeCoC = lerp(baseCoC, CircleOfConfusion(depthLin, planeLin), blend);
				coc = (abs(planeCoC) < abs(coc)) ? planeCoC : coc;
			}
		}
		return coc;
	}

	// ADOF CoC2BlurRadius: |CoC| -> blur disc radius in UV. ShapeRadius scaled by 6e-4;
	// anamorph squeezes x, aspect (width/height) keeps the disc round in pixel space.
	float2 CoC2BlurRadius(float coc)
	{
		float aspect = FullRes.x * RcpFullRes.y;
		return float2(ShapeAnamorph, aspect) * coc * ShapeRadius * 6e-4;
	}

	// One vertex of the bokeh polygon (unit circle), rotated.
	float2 ShapeVertex(int i)
	{
		float ang = (6.2831853 * (float)i) / (float)max(ShapeVertices, 3) + ShapeRotation;
		float s, c;
		sincos(ang, s, c);
		return float2(c, s);
	}

	// Round off the polygon edges toward a circle (ADOF ShapeRoundness).
	float2 ApplyRoundness(float2 offset)
	{
		float len2 = dot(offset, offset);
		float roundness = ShapeCurvature;
		return offset * ((1.0 - roundness) + rsqrt(max(len2, 1e-8)) * roundness);
	}

	// Calibration view: map ADOF-normalised depth (LinearizeDepth output, [0,1]) to a colour
	// so the actual near/mid/far/sky distribution is readable in-game. Normalised depth is
	// hyperbolic-compressed (most of the visible scene sits below ~0.1), so a linear ramp
	// would be near-black everywhere; we ramp on log10(n) across the decades 1e-3..1 instead.
	// Reference markers (thin black iso-lines) are drawn at the focus plane (focusLin) and at
	// the hyperfocal distance so it is obvious where the in-focus band falls on real geometry.
	float3 DepthHeatmap(float n, float focusLin)
	{
		float t = saturate((log10(max(n, 1e-5)) + 3.0) / 3.0);  // 0 @ n=1e-3 .. 1 @ n=1

		// blue -> cyan -> green -> yellow -> red ramp across the decades.
		float3 c;
		c.r = saturate(2.0 * t - 0.5);
		c.g = saturate(2.0 - abs(4.0 * t - 2.0)) * 0.9 + 0.1;
		c.b = saturate(1.0 - 2.0 * t);

		// Iso-line at the focus plane (white) and the hyperfocal distance (black).
		float tFocus = saturate((log10(max(focusLin, 1e-5)) + 3.0) / 3.0);
		float tHyper = saturate((log10(max(HyperFocus, 1e-5)) + 3.0) / 3.0);
		if (abs(t - tFocus) < 0.01)
			c = float3(1.0, 1.0, 1.0);
		else if (abs(t - tHyper) < 0.008)
			c = float3(0.0, 0.0, 0.0);
		return c;
	}

#endif  // __CUSTOM_DOF_COMMON_HLSL__
