# Body Fluids 0.17.0 pulse comparison

**Keep the existing v1 inputs and start with the sliders at 1×.** The new solver produces airborne breakup for all three pulses. Final skin area is within 10.2% of the offline reference. Breakup is still early, the first impact spreads too fast, and the world mesh understates retained depth.

## Matched results

Each cell gives **Blender reference / 0.16.0 / 0.17.0** except for width error, which compares the two renderer versions to the reference. Direction only uses the candidate angles with installed pulse timing, speed and radius. Candidate also changes dose and timing. Each run uses the same stored inputs as its corresponding Blender scene.

| Measurement | Installed | Direction only | Candidate |
| --- | ---: | ---: | ---: |
| First contact, ms | 150 / 158.3 / 158.3 | 151.7 / 166.7 / 158.3 | 155 / 175 / 158.3 |
| First airborne break, ms | 362.5 / none / 341.7 | 363.3 / none / 341.7 | 260.8 / none / 233.3 |
| Severed airborne links | 43 / 0 / 23 | 44 / 0 / 23 | 5 / 0 / 4 |
| Minimum airborne diameter, mm | 2.11 / 1.42 / 2.31 | 2.12 / 1.43 / 2.30 | 1.80 / 1.87 / 2.03 |
| Mean absolute diameter error, mm, old → new | 0.298 → 0.210 | 0.293 → 0.220 | 0.198 → 0.160 |
| Skin footprint at 2.20 s, mm² | 11,736 / 676 / 11,098 | 14,360 / 806 / 15,812 | 8,943 / 488 / 9,537 |
| World footprint at 2.20 s, mm² | 11,736 / 591 / 8,981 | 14,360 / 637 / 12,785 | 8,943 / 467 / 7,944 |
| Skin peak depth at 2.20 s, mm | 4.95 / 5.18 / 6.93 | 3.86 / 5.16 / 3.75 | 3.36 / 2.79 / 2.76 |
| Emitted and retained at 2.20 s, v1 units | 1.7605 / 1.7914 / 1.7730 | 1.7605 / 1.7914 / 1.7730 | 0.7819 / 0.7959 / 0.7878 |
| Retained equivalent, mL | 16.12 / 16.41 / 16.24 | 16.12 / 16.41 / 16.24 | 7.16 / 7.29 / 7.22 |

![Airborne diameter, area and retained volume over time for the same three inputs](body-fluids-pulse-traces.svg)

The [jet model](../../src/Features/BodyFluidsJet.h) now uses a fixed bore and varies speed through each pulse. The [solver](../../src/Features/BodyFluids.cpp) uses emitted length for rest spacing and volume. Jet links narrow under strain, rupture according to bore and cohesion, then recover thickness at their free tips. The minimum width of the candidate is further from the reference even though the average trace improved. The installed minimum occurs at 1.442 s versus 1.260 s in the reference. Break counts depend on parcel spacing. First breakup is the more useful comparison.

## Impact and retention

Projected skin area in mm² at the nearest sample after each run's own first contact, within 5 ms of the target delay. Values are **reference / 0.16.0 / 0.17.0**.

| Delay | Installed | Direction only | Candidate |
| --- | ---: | ---: | ---: |
| 40 ms | 1,988 / 115 / 2,710 | 1,871 / 108 / 2,095 | 1,403 / 44 / 1,731 |
| 100 ms | 4,083 / 116 / 4,525 | 4,064 / 127 / 4,564 | 2,977 / 55 / 3,153 |
| 200 ms | 6,449 / 161 / 6,523 | 6,455 / 173 / 6,559 | 4,639 / 179 / 4,998 |

Normal impact speed, viscosity and nearby wet material set the spread. Skin receives a normalized film deposit after 25 ms of contact, keeping up to 12% mobile. Static world contacts spread as raised geometry and nearby coplanar deposits can merge. The installed skin footprint overshoots by 36% at 40 ms and 1% at 200 ms. The final installed peak is 40% too high. A slower initial transfer and redistribution of overlapping deposits are candidates for further solver work.

**Volume accounting.** One v1 unit corresponds to π × 10⁶ / 70³ mL. The original replay tracked each emitted increment to contact. The new replay also checks the sum of point weights, deferred trails and analytical stamp integrals against emission on every tick, within 0.00001 v1 units. All 114, 114 and 67 baseline emissions landed by 2.20 s. The new dose is 0.7–0.8% above the reference, down from roughly 1.8%.

**Visible volume.** Integrating the higher of the film and raised surface in each grid cell gives 14.53, 14.50 and 6.48 mL on skin, up from 0.76, 0.87 and 0.20 mL. World geometry gives only 3.84, 5.48 and 3.83 mL. Overlap and sampling affect this estimate. Conservation of the solver budget does not guarantee the same volume in the drawn surface. The world path still needs better accumulation of overlapping layers.

## Controls and dripping

- **Direction** widens the lateral span of volume-weighted pulse centers from 7.75 to 42.65 mm at impact, with the same dose. The reference settled spans are 8.10 and 44.59 mm. Increasing Amount would also change dose.
- **Viscosity and cohesion** now affect both the timing and shape of breakup. At 0.25× and 4× viscosity, installed skin area was 13,163 and 10,677 mm². At 0.25× and 4× cohesion the installed jet severed 54 and 5 links. Both extremes increased average width error. These sliders couple multiple effects and cannot independently set the first break time or early spread.
- **Adhesion** controls drip onset. No shallow-bed case produced a drip. On the inverted surface with a 0.22-unit-radius donor, 0.25× and 1× surface adhesion seeded at 67 and 117 ms, unchanged. First free drops moved from 8.08 and 8.28 s to 1.72 and 1.80 s. At 4× no seed appeared within 12 s. Skin released only at 0.25×. The new neck continues thinning when feeding stops, with its lifetime driven by tip size, viscosity and cohesion. This change also affects non-jet drips. The offline bed permanently attaches landed parcels, so these times are a separate regression test without a Blender target.
- **Relief, opacity and gloss** change appearance. Matching physical volume or release requires the solver. No v1 fields, client settings or slider defaults changed.

## Method and limits

- Compared revision ed208f8e94 with the 0.17.0 working tree. All three stored Blender pulse lists matched the replay JSON. Only numeric inputs enter the offline runner. The renderer has no dependency on the client, Blender or the runner.
- Fixed seed 410, outlet at (0, 0, 95 mm), +X pitched up 1°, azimuth zero toward +Y, positive rotation toward projected up. Scale is 70 game units/m. The bed in metres is z = −0.43 (x − 0.18)². Applied gravity was 9.81 m/s² down. Repeating with native 9.80 changed final skin area by at most 10.24 mm² with unchanged first contact and split counts.
- Each preset used a stationary non-torso skin chart, the same bed as a world surface, native gravity on skin, low and high settings for viscosity, cohesion and both adhesion controls, and four viscosity/cohesion corners. All 45 cases passed. Replay material factors were 1.4 viscosity, 1.2 cohesion, 1.3 skin adhesion and 1.0 surface adhesion.
- The 1,200 Hz offline simulation exported 221 samples at 100 Hz. The renderer used 265 samples at 120 Hz including time zero. Width error uses exact common 50 ms samples with fluid airborne in both runs. Width is the narrowest airborne control-point diameter before shader shaping or pixel compensation. Breaks exclude contacts, pulse gaps and emitter shutdown.
- The harness compiled the renderer's CPU jet, step, contact and upload paths with analytic swept contacts and immediate surveys. D3D11 ran the strand and splat shaders. A top-down pass counted cells deeper than 0.05 mm on the same 0.8 mm grid, including attached segments, isolated deposits and film. Mixed flight-to-contact segments were excluded. A 10 mm radius calibration stamp measured 312.96 mm² against 314.16 mm² analytically.
- Repeated skin and world baseline samples matched exactly. The offline model is a visual reference. Moving actors, chart transitions, camera-dependent hit latency, final lighting and in-game performance remain untested.
