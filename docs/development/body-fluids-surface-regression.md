# Body Fluids 0.17.1 surface regression

The main cause was the size and persistence of the jet deposit on skin. Jet impacts inherited the pressure of neighboring points and could reach a 3.5-unit radius (50 mm at the reference scale). After 25 ms, each point committed 88–100% of its volume to a circular stamp. A height ceiling could enlarge the stamp again. Overlapping stamps added together. The skin shader then multiplied optical depth by up to 4.05. This combination made a large, bright patch that could barely move.

## Capture evidence

I replayed the two original 3840 × 2160 captures with RenderDoc 1.46. The head measurement counts pixels changed on target 3349 with all three 10-bit RGB channels at least 768. A replacement pixel shader separately read unfiltered t104 at the draw's UVs.

| Frame | Head EID | Changed | Bright | Bright bounds | Height texels above 0.05 mm | Components | Peak |
| --- | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| 17131 | 82047 | 465,573 | 3,677 (0.79%) | 101 × 131 | 16,997 | 4 | 2.46 mm |
| 18839 | 8168 | 459,230 | 63,686 (13.87%) | 274 × 382 | 127,288 | 1 | 10.28 mm |

All 63,686 bright pixels in 18839 sampled raw depths above 0.045 game units. The broad region predates filtering, StrandDraw 8246 (3,569 changed pixels) and Transmission 9947 (3,145 vs 9941). The later height resource had only three reads in the recording. Pending stamps are consumed once. The evidence points to repeated *separate* contacts at the same site, with no sign of the same queue replaying every frame.

An isolated shader probe reused captured fluid indices, material data and heights with scatter fixed at 1. Mean cloudiness over the bright region was 0.864 with the old response, 0.647 with the residual response and zero with depth disabled. This measures one material term. Direct texture substitution left the original G-buffer unchanged, so there is no validated dry replay of the complete head shader. The two captures differ in pose and render path. Their bright fractions cannot measure a change in volume or predict the patched frame.

## Renderer changes

- Size skin contact from incoming bore, speed and viscosity. Stretch along tangential motion and transform the ellipse through both local UV derivatives, including skew. Ground impact keeps its existing model.
- Wet only the fresh fraction of adjacent contacts. Leave excess in the moving strand. Use the remaining volume and connected length to size the raised lens and tapered tail. Limit tail growth to actual travel, increase mobility for thick runs, and debit thin traces from the moving volume.
- Require local overlap, compatible normals and nearby positions before merging. Flush each trail before moving the merged center. Clip film writes at missing, mirrored or discontinuous atlas samples and normalize the remaining kernel.
- Mark jet residue in the existing material-index texture. Apply physical depth directly to scattering and fade normal displacement through the feathered rim. Preserve gloss, global opacity, emission, other material profiles and the public v1 interface.

## Controlled comparison

The independent harness extracted the renderer's production simulation, upload and stamp code. It supplied analytic contacts and ran the real D3D11 splat and strand shaders. Both versions used the December 20 package's fixed pulse inputs, seed 410, 70 units/m, gravity 9.81 m/s², 120 Hz steps and the same clock and camera. The material used viscosity 1.4, cohesion 1.2, skin adhesion 1.3 and surface adhesion 1. All sliders and amount stayed at 1×. The actual game samples were unrecorded.

![Measured depth at the same scale](body-fluids-surface-depth.svg)

The wall starts 50 mm ahead. Its local equation in game units is `x = 3.5 + 0.05 (y² + (6.65 − z)²)`. Areas below use the union above 0.05 mm of static film and raised geometry projected onto a 0.35 mm grid. Heights are maxima, not sums of overlapping meshes.

| Wall case at 2.20 s | Previous mm² | Revised mm² | Static peak before → after | Retained / emitted in v1 units |
| --- | ---: | ---: | --- | ---: |
| Captured inputs | 6,767 | 926 | 10.98 → 1.96 mm | 1.7402 / 1.7730 |
| Direction only | 6,629 | 1,265 | 10.31 → 1.37 mm | 1.7365 / 1.7730 |
| Revised inputs | 5,384 | 1,147 | 13.43 → 2.20 mm | 1.3533 / 1.3533 |
| Captured, nozzle shifted between pulses | 9,540 | 1,908 | 5.87 → 1.34 mm | 1.7318 / 1.7730 |

At 41.7, 100 and 200 ms after the first captured contact, combined area changed from 1,510 / 3,109 / 5,326 to 95 / 197 / 255 mm². The raised peak at 2.20 s was 6.84 mm. The stationary nozzle aimed all pulses into one connected run. Moving the nozzle laterally from −40 to 0 to +40 mm between pulses yielded four connected regions instead of one. End-state measurements matched at 30, 60 and 120 fps with fixed physics steps.

- In zero gravity a stationary 0.04-unit test bead wrote one film stamp, unchanged from 41.7 ms through 2.20 s. Its static footprint fell from 1,225 to 35 mm². With tangential impact and gravity, the moving bead descended 6.60 mm vs 0.26 mm.
- Two parallel traces 7.14 mm apart left a dry center. A two-unit geometric discontinuity received zero spill. Doubling linear surface sample density changed the fixed-nozzle combined area from 926.10 to 925.37 mm².
- The captured wall ledger held 1.70732 mobile, 0.03072 deposited, 0.00214 pending and 0.03286 airborne. No unexplained loss above 0.00001 v1 units. Integration of the curved GPU film recovered 0.03069. Overlapping visible surfaces can underrepresent the ledger volume.
- An inverted 0.32-unit jet bead seeded a hanging drop at 108 ms and shed it at 1.467 s. At 4× adhesion it stayed attached for 12 s. A smaller 0.22-unit control stayed pinned at default adhesion.

## Flight and tuning

The separate broad reference plate used the supplied launch height of 95 mm, 1° pitch and 0.8 mm grid. The reference film spreads much farther than the new skin model. Its footprint is a trajectory and scale check, not a facial wetting target.

| Inputs | First break, reference / renderer ms | Minimum diameter, reference / renderer mm | Area at 2.20 s, reference / previous / revised mm² | Renderer retained / emitted |
| --- | ---: | ---: | ---: | ---: |
| Captured | 362.5 / 341.7 | 2.11 / 2.31 | 11,736 / 11,098 / 3,019 | 1.7730 / 1.7730 |
| Direction only | 363.3 / 341.7 | 2.12 / 2.30 | 14,030 / 15,208 / 3,889 | 1.7730 / 1.7730 |
| Revised | 398.3 / 366.7 | 1.93 / 2.08 | 12,326 / 13,581 / 3,801 | 1.3533 / 1.3533 |

Minimum airborne diameter for captured inputs at 50, 100, 150 and 200 ms was 5.33, 4.48, 4.34 and 4.74 mm. The reference measured 5.02, 4.40, 3.95 and 4.40 mm. Both renderer builds first touched at 158.3 ms versus 150 ms in the reference. The renderer emitted 0.71% more than the reference with identical input parameters because the time sampling and pressure envelopes differ.

**Keep the preset unchanged.** The 33 plate runs varied controls one at a time. From 0.25× to 4×, cohesion changed captured split count from 54 to 5. Viscosity changed first breakup from 342 to 842 ms and skin area from 3,055 to 2,407 mm². Skin adhesion governs sliding and release. Surface adhesion applies to other surfaces. All nine ground comparison rows matched the previous build. Controls cannot repair the contact metric, stamped volume allocation, premature merging or scattering gain. The additional combined low-viscosity, high-cohesion revised case generated a hanging thread at tick 53 and exceeded the plate view at tick 55. Its full CPU mass check passed. Its clipped footprint is excluded.

## Cost and limits

On an RTX 4090 the median of five warmed runs gave the following amortized milliseconds per 60 Hz frame. CPU includes the instrumented solver and strand upload preparation. GPU timestamps cover the batched film dispatches only. Each 2.20 s run is divided by 132 frames.

| Chart scale | CPU before → after | GPU before → after |
| --- | ---: | ---: |
| 42 units per UV width | 0.016 → 0.023 | 0.003 → 0.055 |
| 21 units per UV width | 0.015 → 0.023 | 0.004 → 0.346 |

The extra cost comes from more mobile points, trail stamps, atlas traversal and kernel normalization. The 2048² R8 material map adds 4 MiB when a film previously needed only the default fluid. The harness omitted the secondary material UAV during timing. These are isolated estimates. They exclude full scene rendering, driver contention and spikes on impact.

The solver still uses linked parcels. It cannot resolve every crease or shared UV island. Atlas clipping needs a valid contact texel and caps the kernel extent at 64 film texels per axis on either side. Wet regions can join where pulses overlap. Static film stays in place after transfer. The tests used an analytic wall and a separate moving-surface fixture. The new solver has not run in the owner's game.

The Dev-Fast DLL linked. Hardware and WARP fixtures passed the contact metric, seam, volume, depth, occlusion, motion and transmission checks. The hardware mesh-to-film handoff and CPU motion and jet checks passed. The client, public header and installed 0.17.0 files were left untouched.

## 0.17.3 runoff follow-up

The 0.17.2 session logged 110 emitted points, 115 skin landings and a client-reported volume of 1.0362124. Landings can repeat. The screenshots show broad deposits near the mouth and stationary spots lower down. The session had no matching RenderDoc capture, so the tests below isolate the mechanisms separately.

On contact, a jet parcel switches to unit span and its stored radius becomes the square root of volume divided by pi. Using that value as the bead height understated the mobility of small deposits. The solver now estimates depth from the same cap geometry as the surface mesh. Peel load scales with volume per unit contact width. A donor holds while its pendant tip fills, and the film receives volume removed during travel. The rim probe measures the additional downhill grade on the same patch. Settled links part across dry gaps, and a bead at pendant capacity stops collecting adjacent parcels.

Jet Volume is an additional renderer setting applied to all new jets. It defaults to 0.50. Set it to 1.00 for the previous dose. Pulse radius scales by the square root of volume. Global Fluid Amount, burst and pool inputs, client data and v1 structures retain their existing meanings.

### Controlled measurements before the continuity pass

All slope tests use a stationary surface, 120 Hz, 70 units per metre, viscosity 1.4, cohesion 1.2 and skin adhesion 1.3. The initial unit-span radius is 0.09 in both versions. These tests exclude dose changes.

| Measurement | 0.17.2 | 0.17.3 |
| --- | ---: | ---: |
| 35° travel after 6 s | 0.015 mm | 22.08 mm |
| 60° travel after 6 s | 0.097 mm | 45.01 mm |
| 60° volume transferred to film | 0% | 37.57% |
| Inverted first free drop | None in 6 s | 1.87 s |
| Inverted volume released | 0% | 73.86% |

On a separate 2 mm ledge with rounded transitions, a 0.11 parcel crossed in 0.86 s and separated at 5.73 s. Smaller deposits can still pin to broad shelves. The analytic probe omits atlas quantization. A D3D11 depth readback on a smooth 60° incline measured four trails roughly 1.5–2.4 mm wide behind tips 4–5.6 mm wide at the 0.05 mm depth threshold, sampled on a 0.8 mm grid.

The fixed revised three-pulse plate case at 2.20 s gave the following results. Retained is the full plate inventory in v1 units. This upward-facing case has no free drips.

| Version and dose | First split | Area | Retained | Minimum airborne diameter |
| --- | ---: | ---: | ---: | ---: |
| 0.17.2 full | 367 ms | 3,801 mm² | 1.35325 | 2.08 mm |
| 0.17.3 full | 367 ms | 3,096 mm² | 1.35325 | 2.08 mm |
| 0.17.3 half | 358 ms | 2,165 mm² | 0.67663 | 1.54 mm |

Median CPU time for 81 instrumented runs of the full-dose revised case rose from 25.7 to 40.5 microseconds per 60 Hz frame, including two simulation steps, analytic contacts and mesh preparation. Half dose took 35.7 microseconds. These measurements exclude GPU work and game integration.

The private Blender preview uses the posed head from frame 18839, a moving test source and a frozen face collider. It reconstructs one surface from the sampled tracks at 24 fps. This is an offline visualization of renderer motion. Its mesh reconstruction, studio lighting and Cycles shader do not run in Skyrim. The shirt, hair and eyes have no collision in that preview. The exact live pose, moving seams and in-game optics still need verification.

### Surface continuity and slower runoff

The initial runoff build cut a settled jet link after 120 ms when the rounded footprints no longer overlapped. A tight cluster of impact samples could also break when the samples moved just three times their tiny initial spacing apart. In the preview, an independent 0.65-unit cutoff omitted longer links even if the solver kept them.

The revised solver estimates the length that the smaller of two connected parcels can support at a minimum cross section. The limit is 1.65 game units. It checks the world displacement against both endpoint tangents on the same chart. A new contact can wet the intervening strip once, drawing equal shares from the endpoints. Existing breaks remain breaks. The preview now samples connected paths on the captured UV triangles and reserves rounded ends for the tips of long runs.

Where intact material spans a fresh overhang, a suspended bend connects the two impacts. The earlier version pushed this bend out of both infinite tangent planes. In the head replay the upper contact normal pointed partly across the face, so the constraint forced the bend as far as 9.02 mm outside the vertical plane through the two contacts. Both ends then released together.

The solver now limits the rim correction to the vertical section through the contacts. It caps the extent of the upper tangent and removes only inward velocity relative to the carrier. Lateral velocity and gravity remain free. A steep bridge peels from the lower contact at a stretch ratio of 1.45. The upper link takes up the slack and lets go at 1.65. These are solver thresholds. The rim is an approximation based on the two contacts. It cannot test the full curved surface for collisions.

With identical inputs, the maximum transverse offset while held at both ends fell below 0.02 mm over the 120 Hz replay. The bend stayed attached at both ends from step 19 through 101, peeled at step 102 and released at step 133. At 24 fps the first visible bridge, peel and release are frames 5, 22 and 28. The free tip swung about 8 mm front to back before release.

#### Attached geometry at tight curves

Flat, elongated deposits produced thin fins at the nostril and lip in the offline preview. The comparison at frame 230 used the same camera, materials and posed mesh. All 31,366 exported point records and the 13 original fields of all 2,192 wet stamps matched exactly. The offline reconstruction uses distance to the captured surface for height and a local surface coordinate for the footprint. Hanging links and airborne material keep their own positions.

For the distance check, isolate attached caps, tails and film, excluding connecting strands and free ends. Measure the unsigned distance from each vertex to the nearest face sample, spaced at most about 0.17 mm apart. These measurements include the underside of the fluid mesh and describe geometric offset, not optical depth or volume.

| Frame 230 | Tangent approximation | Surface fitted |
| --- | ---: | ---: |
| Median offset | 0.49 mm | 0.46 mm |
| 99th percentile | 1.88 mm | 1.49 mm |
| Maximum offset | 4.12 mm | 2.06 mm |
| Vertices over 2 mm | 0.60% | 0.05% |

The runtime shader uses the skin atlas independently. It follows the UV path between attached endpoints, projects the cross section there and searches back toward the strand when the footprint runs off a fold. Previously, two successive partial blends retained some of the unsupported tangent position. A missing or reversed surface now falls back to the last supported position and normal together. This is a vertex approximation. Narrow creases below atlas resolution and moving seams still need in-game verification.

In the 960 × 540 D3D11 comparison with camera rig 1, the settled strand reached a projected radius of 1.419 before and 1.405 after on the radius 1.38 sphere. The plate edge count stayed at 13 pixels outside and 1,381 attached. Both runs measured 0.012 ms for the indexed strand pass and reported zero indexed versus expanded depth or coverage differences. This synthetic test does not measure the posed head.

#### Thinning around a bend

On head draw 8168, the arc between samples 4 and 5 shortened from 0.985 to 0.984 units at frames 92–93 of the earlier replay. Their normal dot product crossed 0.65, so the solver cut the strand in one step. The same failure occurred at frames 79–80 on the subsequent bake.

New contacts still need the original alignment. An established link can bend farther while both surface measurements agree. The solver integrates bending and stretch at 120 Hz. A brief bend can relax. A sustained bend drains the middle and transfers a narrow streak from both endpoints once, before the raised strand closes. A chart discontinuity or unsupported gap still cuts the connection immediately.

The comparison uses identical pulses and a fixed 824 × 768 Cycles camera at 24 fps. Count pixels with green above 118 on row 464, columns 335 through 395. This measures projected visibility in this shot, including the wet film.

| Frame | Prior bake (px) | Revised bake (px) |
| --- | ---: | ---: |
| 79 | 36 | 35 |
| 80 | 0 | 34 |
| 88 | 0 | 15 |
| 92 | 0 | 9 |
| 93 | 0 | 9 |
| 101 | 0 | 7 |
| 109 | 0 | 7 |

The midpoint received one film transfer at tick 440. The raised centre reached zero at frame 98 and the solver retired the link at frame 101. A controlled 240-tick bend produced one additional midpoint stamp with maximum volume error below 6e-10. A three-tick bend recovered and a chart discontinuity cut immediately, both without that stamp.

#### Gravity on the nose-to-lip span

The previous solver limited each leg independently and projected the hanging point outside the upper tangent plane. This held the bend above the lower contact even as the thread lengthened. The short bridge now has one length budget. A local offset estimates the supported part of the upper rim. Gravity acts on the remaining span, including the change in centre of mass as length shifts between legs. The two rendered segments share a tangent.

On the same head and pulse replay, the simulated bend at frame 19 went from 4.45 mm above the lower contact to 1.95 mm below it. At frame 22 it reached 2.99 mm below. The lower contact peeled at tick 107 and tick 137 was the last held tick. At 24 fps the first frames after those transitions are 23 and 29. The bend carried 0.00218953 volume units through both attached and hanging phases. The later surface link remained connected at frames 92 and 93 and retired at 102 in this bake.

The overhang fixture conserved volume within 7e-10. An extra D3D11 run with a curved bridge on an RTX 4090 took 0.015 ms for the strand pass and 0.044 ms for expanded geometry. These costs are specific to the fixture. The single moving point and estimated rim are approximations for short spans. Moving head collisions still need an in-game check.

#### Slower surface flow and longer hanging threads

The first four hanging threads start under the lip and extend toward the chin. A fed stem now resists thinning until its supply falls toward the donor reserve. Neck progress sets the length at each feed step, so a slow neck no longer compounds the stretch of a loose thread. Increasing skin drag and reducing drainage between attached parcels slows the surface motion independently of airborne gravity.

| Same three pulse inputs | Previous | Revised |
| --- | ---: | ---: |
| Mean speed on skin, 1–12 s | 2.59 mm/s | 1.94 mm/s |
| Mean attached duration of the first four drips | 3.14 s | 4.53 s |
| Mean root-to-tip distance immediately before release | 30.7 mm | 45.6 mm |
| First drip release at 24 fps | 158 | 211 |
| Mobile volume on skin at 12 s | 0.317820 | 0.368814 |
| Film volume at 12 s | 0.220933 | 0.177438 |

Speed is weighted by parcel volume over the attached samples of the original pulses, excluding spawned stems. The revised solver ran for 20 seconds to include all four releases. The 12-second Blender bake shows the first release. Both runs emitted 0.676626 volume units. The nose bridge still releases at frame 29. The later surface link now thins through frame 127 and separates at 128.

#### Material and flight measurements

The renderer applies 2.30 times the base viscosity to deposited jet motion, increases settled spread from 1.18 to 1.30 and limits bead collection to a unit-span radius of 0.12. A tapered extension shares volume with the tip. During peeling it uses the slack left in the hanging thread. After release it retains the last attachment direction and gradually turns toward the flight velocity. The extension has no independent collision and can still intersect the curved rim during retraction.

Previously, launch speed stayed constant through most of each pulse and the preview rounded isolated fragments immediately. The core now slows by up to 13% and recovers while the emitted volume follows the original flux. Local spacing and strain affect width. Detached fragments elongate along their velocity and relax with time. The v1 inputs, client preset and dose are unchanged.

| Head replay at 24 fps | Airborne diameter from sample spacing and strain |
| --- | ---: |
| Frame 4 | 2.32–3.14 mm |
| Frame 5 | 2.70–2.92 mm |
| Frame 8 | 2.47–3.12 mm |
| Frame 10 | 1.97–2.48 mm |
| Frame 11 | 2.10–3.09 mm |

These ranges exclude detached tips and describe the simulated cross section before shading. The initial impact still has little variation. The slow-motion view samples each 120 Hz step for 1.7 seconds and plays at 30 fps.

| Same inputs and scale | First runoff build | Continuity pass |
| --- | ---: | ---: |
| 60° travel at 6 s | 45.01 mm | 15.17 mm |
| 60° film share at 6 s | 37.57% | 22.11% |
| Inverted maximum hanging length | 8.30 mm | 33.77 mm |
| Inverted first separation | 1.87 s | 2.97 s |
| Face, connected sections at 0.333 s | 4 | 2 |
| Face, combined attached link length at 0.333 s | 27.52 mm | 72.58 mm |
| Face, connected sections at 2 s | 24 | 11 |
| Face, maximum length of first hanging thread | 8.50 mm | 30.47 mm |
| Half-dose plate, peak depth at 2.20 s | 3.19 mm | 2.46 mm |
| Half-dose plate, footprint at 2.20 s | 2,165 mm² | 1,933 mm² |

Face counts include isolated samples in the three original pulses and exclude spawned drips. The length sums world distances between consecutive attached samples with an intact link. Distinct sections can overlap in projection. These counts describe solver connectivity, not visible components in a final image.

Of the 0.676626 v1 volume units emitted, 0.556043 reached the head. At 12 s, 0.324183 remained mobile on the skin and 0.219872 remained as film, together 97.84% of the amount that hit. A further 0.006372 was hanging. The high retention may be excessive on a stationary pose. The first separately fed drip hung from 3.50 s until release at 6.67 s.

On a 2 mm ledge, a 0.11 parcel crossed at 3.18 s and stayed attached through 12 s. A 0.15 parcel crossed at 1.59 s and separated at 9.87 s. On a stationary plate a pair 1.12 units apart produced two contact stamps and one connecting stamp over 240 ticks. Pre-cut links, incompatible normals, mismatched chart directions and large gaps received no connecting stamp. The 39 plate cases retained their input volumes. First airborne split remained 358 ms at half dose and 367 ms at full dose.

Before the rim correction, two batches of 81 runs with rendering stopped gave median CPU costs of 62–64 μs per 60 Hz frame at half dose and 68–69 μs at full dose for the revised pulse. The earlier comparison build measured 41–42 μs and 39–41 μs respectively. These timings include two simulation steps and strand preparation. With the rim correction, the D3D11 hardware fixture measured 0.012 ms for its strand pass and 0.047 ms for the expanded case. Neither measurement predicts a whole-game frame time.
