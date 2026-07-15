// Focus pass — produces this frame's focus distance (linear, game units) into a 1x1
// target. Manual mode writes the configured distance; auto mode samples a weighted
// grid around the focus point (ADOF PS_ReadFocus) and temporally blends with the
// previous frame's focus for smooth pulls.

#include "CustomDoF/Common.hlsli"

Texture2D<float> DepthTex : register(t0);
Texture2D<float> PrevFocusTex : register(t1);
RWTexture2D<float> FocusOut : register(u0);

[numthreads(1, 1, 1)] void main()
{
	float focusLinear;

	float previous = PrevFocusTex.Load(int3(0, 0, 0));

	if (EnableAutofocus != 0) {
		// Based on ENB ADOF PS_ReadFocus: a depth-weighted average over a 10x10 grid around the
		// focus point, with a gaussian centre weight and weapon rejection. ENB biases toward
		// near geometry with rcp(depth + 0.001); that tiny constant lets a SINGLE near pixel
		// (a twig, a leaf edge, a sky gap reading as near depth) dominate the whole average and
		// collapse focus nearer than everything visible -> the entire frame blurs, and focus
		// jumps between extremes as the camera turns. We use rcp(depth + FocusNearBias) with a
		// tunable, larger constant so the near preference is gentle and stable: no single pixel
		// can hijack focus, while nearer surfaces are still favoured over the background.
		const float samples = 10.0;
		const float nearBias = max(FocusNearBias, 1e-4);

		float sum = 0.0;
		float wsum = 1e-6;

		[loop] for (float xc = 0.0; xc < samples; xc++)
		{
			[loop] for (float yc = 0.0; yc < samples; yc++)
			{
				float2 so = (float2(xc, yc) + 0.5) / samples;  // 0..1
				so = so * 2.0 - 1.0;                           // -1..1
				so *= AutofocusRadius;
				so += (AutofocusCenter - 0.5);

				float2 uv = saturate(so * 0.5 + 0.5);
				float lin = LinearizeDepth(DepthTex.SampleLevel(LinearClampSampler, DepthUV(uv), 0));

				float w = saturate(1.2 * exp2(-dot(so, so) * 4.0));
				w *= rcp(lin + nearBias);                       // gentle near preference (stable)
				w *= (lin > FpsHandCutoff) ? 1.0 : 0.0;         // reject weapon / invalid-near
				// Reject the sky / far plane (soft ramp) so an open view never drags focus to
				// infinity and switches the blur off; focus is decided by real geometry only.
				w *= 1.0 - smoothstep(FocusSkyReject * 0.92, FocusSkyReject, lin);
				sum += lin * w;
				wsum += w;
			}
		}

		// If the view is essentially all sky (everything rejected) hold the previous focus
		// rather than snapping to a default -- this is what stops the hard blur<->sharp cutoff
		// as the camera pans across a treeline into open sky. Otherwise take the weighted mean.
		float hasGeometry = saturate(wsum - 1e-4);
		float mean = sum / wsum;
		float current = lerp(previous, mean, hasGeometry);
		// Optional safety clamp (FocusBand defaults to [0,1] = disabled).
		current = clamp(current, FocusBand.x, FocusBand.y);
		// Target focus (TargetFocusNG broker): an active target REPLACES the sampled auto
		// focus outright -- no mixing, or the centre-screen autofocus keeps tugging the
		// focal plane while locked on. The temporal pull below provides the smooth rack
		// in; on release the broker's blend decay (holding the ghost distance) covers the
		// rack back to auto focus. Applied after the clamp/sky-reject on purpose -- an
		// explicitly targeted subject may sit outside the autofocus band (e.g. a
		// locked-on dragon past the sky-reject depth).
		if (TargetFocusBlend >= 0.5)
			current = WorldDistanceToNormalizedDepth(TargetFocusDistance);
		focusLinear = (previous > 1e-4) ? lerp(previous, current, saturate(FocusLerp)) : current;
	} else {
		float goal = (TargetFocusBlend >= 0.5) ? WorldDistanceToNormalizedDepth(TargetFocusDistance) : max(ManualFocus, 0.0);
		// Manual focus normally snaps to the slider. While target focus is engaging or
		// releasing (blend nonzero) route the change through the same temporal pull as
		// auto mode, so the rack onto the target AND back to the manual plane are smooth.
		if (TargetFocusBlend > 1e-4 && previous > 1e-4)
			focusLinear = lerp(previous, goal, saturate(FocusLerp));
		else
			focusLinear = goal;
	}

	FocusOut[uint2(0, 0)] = focusLinear;
}
