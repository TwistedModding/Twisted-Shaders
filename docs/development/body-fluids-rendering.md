# Body Fluids rendering audit

## Moving fluid and residual film in 0.17.8

The skin shader keeps the reflective track after a contact moves away. Its scattering depth approaches 0.006 game units as traces overlap. Wetness and roughness still use the stored film depth. Only live contacts and intact links generate raised geometry.

The compute shader samples matching film at each contact anchor. As the contact settles on a wet path, a tapered profile extends back along its travel direction. Projected gravity supplies the direction when the contact slows on a slope. The rounded impact profile remains available on dry surfaces.

For a regression check, compare one moving contact on a dry plate and a wet track with identical radius, spread and travel. At 45% of each peak height the wet profile should be narrower and longer. Adding a second residue track away from the anchor should leave every mesh height unchanged. Inspect the shaded skin separately for reflections on that second track.

## Merged skin surface in 0.17.7

**Merge Fluid on Skin** groups attached jet contacts by film, fluid type and 16 × 16 UV tile. Each group uses current skinned positions and a one-sample border for normals. The compute shader merges the core, skirt, trailing ellipse and intact links, then finds the exposed surface along the skin normal. It includes residual film of the same type and passes the merged normal, height and motion to the existing material and transmission passes. The height field represents one exposed sheet. Hanging spans, air and world contacts retain the strand mesh.

The draw falls back to the strand path during shader compilation, when the contact metric is invalid, or when a tile or batch exceeds its budget. In RenderDoc look for `BodyFluids::SurfaceCS`, `BodyFluids::SurfaceVertices` and a non-indexed instanced draw. The particles diagnostic bypasses reconstruction.

The D3D11 fixture checks close and separated contacts on a sphere, a cylinder and a sloped plate. On a separate flat four-contact case, the GPU and the Blender preview's surface generator agreed on 98.39% of the union of samples thicker than 0.005 game units. Mean absolute thickness error inside the union was 0.00060 game units. This measures height before the raster depth allowance and excludes material and lighting.

The following offline replay uses the 0.17.5 point buffers, draw-time atlases, cameras and opaque depth. It compares only the attached segments eligible for replacement. Counts from whole-frame tests below include additional draws. A region has over 50 connected visible pixels with optical thickness above 0.005. Rejection counts use a 0.001 threshold and include natural occlusion. Tile bounds were reconstructed from atlas derivatives. Timings are for compute alone on an RTX 4090.

| Frame and surface | Regions, old / new | Pixels behind depth, old / new | Compute ms |
| --- | ---: | ---: | ---: |
| 121107 face | 2 / 1 | 1,258 / 729 | 0.051 |
| 121669 face | 10 / 9 | 806 / 1,834 | 0.235 |
| 121669 torso | 4 / 4 | 66 / 152 | 0.017 |
| 121905 face | 7 / 5 | 4,110 / 6,622 | 0.203 |

Shared tile heights matched across the five captured batches. The larger wet footprint also increased the number of occluded pixels on two frames. The impact frame lost visible coverage. These captures cannot establish temporal stability, full-frame cost or final in-game appearance.

## Raised fluid at a ledge in 0.17.2

The 0.17.1 session log recorded an external jet, 110 emitted points, 115 skin landings and one other landing. A point can land again. The screenshot shows a shelf extending beyond the lip. The available RenderDoc recordings predate this session, so the exact contact that produced it is unknown.

When the skin under a raised bead ended or turned away, the vertex shader left the unsupported part on the original tangent plane. The shader now searches back toward the supported center for three steps. Actor depth hits and contacts leaving the skin atlas use a compact bead instead of the world-plane impact radius. A skin survey also checks eight directions for a continuous descent within reach of the bead. A level center can now start moving when the outer part has reached a downslope. Missing atlas samples alone supply no downhill force.

With the 800 × 450 inclined-edge fixture, changing only the strand vertex shader reduced pixels beyond the plate from 471 to 7 while preserving 1,335 of 1,354 pixels by count on the supported side. WARP also measured 7 outside. A separate horizontal ledge test at 0.8 mm per sample reduced unsupported area from 206.08 mm² to zero. Both versions measured 743.04 mm² on the uninterrupted control. The GPU fixture also checks that a smaller bead stays pinned when the downslope is out of reach.

The RTX 4090 median for a batch of 256 contact surveys increased from 0.0040 to 0.0086 ms. This excludes in-game scene rendering. The 33 fixed-input plate runs retained the same first contact, breakup, minimum airborne width, final area and retained volume. Those plate runs use analytic contacts and do not exercise the atlas slope calculation.

## Skin deposition in 0.17.1

The [surface regression measurements](body-fluids-surface-regression.md) supersede the 0.17.0 skin footprint comparison. Jet impact now wets the newly contacted strip. The raised mesh carries the remaining volume downhill and feeds the residual film. Ground impacts retain their separate spread model.

## Pipeline and root causes

The simulation advances in fixed steps on the CPU. It uploads positions, radii, motion and links in structured buffers. The GPU replays skinned meshes into current and previous UV-space position atlases. Landing compute uses those atlases and a copy of opaque scene depth. It returns contacts through a staging buffer polled without waiting. The film compute pass stamps thickness into an R32 float UV map. Lighting reads that map on the original skin draw. Raised fluid uses continuous tubes reconstructed on the GPU and written into the deferred G-buffer.

| Area | Finding | Rework or remaining constraint |
| --- | --- | --- |
| Emission and impact | A steep pressure drop stretched the stream. Free points only exchanged velocity, with no tensile limit before tearing. Surface drainage collected neighboring points into bulbs. Baking isolated points could leave a string of stamps. | The jet has a flatter pressure profile and thicker cross-section. Flight links pull only once stretched and yield to scheduled contacts. Landed jets drain more slowly, preserve shallow connectors beside raised fluid and leave a trail between connected points. |
| Coverage | The strand vertex passed physical thickness in the inherited color alpha field. Lighting read that alpha as coverage, including the stochastic normal mask. | Raised tubes write opaque raster coverage. Material thickness remains independent. The surface film still modifies the host skin material. |
| Normals and reflection | The old film could abruptly substitute its full normal with tiny coverage. Raised fluid inherited material behavior from the host geometry. | Blend film normals with coverage. Use the geometric tangent frame and the same fluid dielectric lobe for raised and attached fluid. Preserve view-dependent environment reflection in the host lighting pipeline. |
| Color and exposure | TruePBR material colors can be encoded in gamma even though optical mixing requires a linear domain. | Decode for mixing and encode for the host where required. The existing pre-exposure, HDR targets and downstream tone mapper remain responsible for display output. |
| Position atlas | Atlas coverage survived from old draws and could be published with a new camera origin before a replay succeeded. The temporal pass could mistake previous-frame coverage for current positions. | Publish a refreshed atlas after a replay is available. Temporal vectors still approximate deformation within each tube. |
| Opaque depth | The ground pass could reconstruct clear values and mixed continuous projected rays with sampled pixel depths. Raised draws inherited the skin pass's blend and depth state. | Reconstruct valid samples at texel centers and distinguish off-screen paths from visible sky. Raised tubes require the writable main depth view and a full G-buffer. They use opaque writes and select the depth comparison by unprojecting the active camera. |
| Layout and throughput | A 16-by-12 tube originally regenerated 1,152 triangle corners per segment. | A shared indexed grid uses 221 unique ring vertices per segment and preserves UV wrap boundaries. The procedural material skips noise when its projected footprint filters out the detail. |

Raised geometry currently uses one opaque G-buffer layer. Thickness drives a scattering and skin-color estimate. It cannot recover background radiance or bend it through a raised drop. The transmission diagnostic represents the remaining skin contribution. It is separate from raster coverage and alpha blending.

## Reconstruction choice

| Technique | Effect on this system |
| --- | --- |
| Indexed continuous geometry and UV film | Preserves the trajectory, strand silhouette and skin attachment. It avoids a full-screen surface pass and keeps width and motion available in world space. |
| Anisotropic splats | Suitable for loose drops. A filament needs overlapping splats, which can scallop or separate as particles stretch or their projected size changes. |
| Screen-space reconstruction with edge-preserving depth filtering | Can merge dense splats and smooth noisy silhouettes. Requires additional depth and normal work at the internal render resolution. Occlusion edges and TAA history would need separate validation. |
| Implicit surface | Can merge neighboring bodies of fluid in world space. Grid evaluation, topology changes and skin binding would add substantial work for a predominantly strand-shaped effect. |

The rework keeps continuous geometry and the UV film for the existing rope and skin cases. An optical transmission pass would require a stable pre-fluid scene-color capture plus a compositing strategy distinct from the opaque G-buffer.

## Diagnostics and validation

Open Community Shaders → Body Fluids → Debug → **Render diagnostic**. Final compositing restores the normal view. Particles show the simulation control points with proxy geometry. Generated geometry shows the fluid silhouette with material-independent shading. Raster depth shows the sampled draw depth. Reconstructed depth shows the visible mesh or the estimated film surface in view space. Other views show thickness, normals, roughness, rendered specular, estimated transmission and intersections with the opaque snapshot. Diagnostic colors pass through the standard display pipeline.

The standalone fixture under `tools/body-fluids-fixture` provides deterministic geometry and lighting independently of the emitter and game hooks. It renders a sphere, cylinder and inclined plate with fixed positions, two light rigs and a reproducible camera. The attached fluid must appear on all three surfaces. A front and rear strand check opaque occlusion. The runner compares forward and reversed depth, checks finite values and exports beauty, depth, normal and material captures.

```powershell
pwsh -File ./tools/body-fluids-fixture/Run.ps1 -Output ./build/BodyFluidsFixture
pwsh -File ./tools/body-fluids-fixture/Run.ps1 -Output ./build/BodyFluidsFixture-Hardware -Hardware
pwsh -File ./tools/body-fluids-fixture/Check-Jet.ps1
```

The jet fixture uses the production pulse calculation and position solver. It measured a maximum-to-minimum pressure ratio of 1.397 and a minimum relative width of 0.72. In the extension case, the solver shortened a 1.483-unit gap to 1.267 units while preserving momentum. A link below the length limit stayed untouched.

The 800×450 hardware fixture rendered 3,674, 3,804 and 3,460 attached pixels on the sphere, cylinder and plate. The front crossing contributed 2,652 pixels. The rear crossing contributed zero. Forward-Z and reverse-Z produced the same coverage and normalized depth. Indexed and expanded geometry also matched in coverage and depth. WARP passed the same visibility checks at 800×450 and with the grazing rig at 640×360.

| 800×450 hardware fixture pass | GPU time |
| --- | ---: |
| Generate position atlases | 0.041 ms |
| Shade opaque surfaces and film | 0.018 ms |
| Draw indexed strands | 0.011 ms |
| Draw expanded baseline strands | 0.037 ms |

These are medians from five fixture runs on an NVIDIA GeForce RTX 4090. The in-game profiling panel exposes atlas replay, owner replay, skin casts, skin probes, ground sweep, film splats and strand draw as separate timestamp ranges. Query results are collected asynchronously. Compare the same camera, internal resolution, lighting and fluid count once shaders finish compiling. Fixture timestamps apply to its controlled draw and do not establish Skyrim's frame cost.

The position and previous-position atlases can consume 32 MiB per active film. The height map adds up to 16 MiB per film. Both are allocated on demand and the rework adds no full-screen texture. The skin collision pass can still scan every texel of the selected atlases. The GPU timestamps should guide whether atlas packing or tile culling is the next useful optimization.

## Validation that requires Skyrim

The fixture does not execute the game's TAA, upscaler, translucent materials, or final post-processing stack. An in-game capture should exercise a fixed camera first, then actor motion through an atlas seam, camera motion, and a repeat at a reduced internal resolution. Check the diagnostic depth and normals before comparing the beauty result. The existing atlas motion approximation and one-layer deferred volume path remain limitations. Raised strands need the deferred G-buffer, while the skin film supports both deferred and forward lighting.

The staged update is `build/BodyFluidsAudit/Twisted Shaders - Body Fluids Audit.zip`. Its DLL, shaders and English diagnostics strings belong in the same installation. At validation time, the Default profile loaded its DLL from the higher-priority `Twisted Shaders - Fur Shells Fix` override. The deployment guard left the live profile untouched, and the archive manifest records the hashes of the complete audit update.

## Trail and optical follow-up

The optical reference first exposed thickness banding, opacity variation, and isolated glints. Its inputs are analytic. The standard fixture uses fixed particle positions with the production indexed vertex shader. Captures used an unchanged camera and light rig on the curved surface, sphere and inclined plate. The [fixture runner](../../tools/body-fluids-fixture/README.md) describes the raw buffers and capture commands.

| Symptom | Confirmed cause and change |
| --- | --- |
| Repeating trail segments | The reference atlas multiplied the width and height by different periodic functions, then joined the pool and trails with a hard maximum. The revised atlas uses continuous width and height tapers and combines the fields by their Euclidean norm. A fixed centerline sample in the RTX 4090 capture shows detrended thickness RMS falling from 0.01027 to 0.0000481 game units. |
| Abrupt changes in reflective normals | The Blender cloud ramp was differentiated as a piecewise constant slope. Each knot introduced a jump in the bump response. The shader now integrates the ramp slope over the projected pixel footprint, leaving the Blender color ramp intact. The 95th percentile of horizontal normal steps within full coverage fell from 14.08° to 8.90° for the complete curved-scene change. |
| Isolated bright highlights | Five point samples undersampled the narrow GGX lobe of the key strip. The optical fixture now uses a continuous anisotropic approximation of the same strip and folds in screen-space normal variation. With identical material buffers and the same rig, isolated highlights across the three surfaces fell from 772 to 410. The original point fill accounts for most remaining outliers. |
| Missing depth in the optical diagnostics | The dry optical draw used the fullscreen triangle's zero depth. It now writes projected substrate depth to D32. At 480×270, RenderDoc showed 32,002 distinct depths after the fix. Refraction still samples the pre-fluid color. Estimated fluid depth is exported separately, and the optical pass preserves the opaque depth. |
| Stepped placement at atlas boundaries | Any rejected bilinear tap previously snapped the entire position sample to the nearest texel. The production shader now drops incompatible taps and renormalizes the remaining weights. A standalone GPU probe matched all six expected samples, including holes, mirrored chart boundaries and out-of-range position taps. |

The curved render had 52,720 fully covered pixels before and 58,176 after. Some thin regions remain clear, as the Blender scatter ramp reaches zero in sufficiently thin film. Opacity and thickness exports distinguish that material response from holes in geometric coverage. The current optical model uses a single local offset into the dry color and cannot resolve refraction crossing another object or surface.

The standard fixture reproduced 3,690 front crossing pixels and zero rear crossing pixels at 960×540. Forward versus reverse Z differed by one pixel of coverage and zero normalized-depth samples above tolerance. Indexed and expanded grids matched. A repeated curved hardware capture matched all 22 image and raw-target files bit-for-bit. The 640×360 WARP run with the grazing strand rig passed attachment, occlusion, and depth checks. RenderDoc geometry export checked 31 instances, with sub-0.0000012-unit steps between adjacent rings across both versions. Shader normals still approximate the analytic shape from interpolated radius and frame. The 95th-percentile difference from vertex-position finite differences on the inclined plate was 8.63°, including varying width and height and reprojected skin contact. This remaining error warrants an animated contact case before changing the tube normals.

Standalone RenderDoc replay confirmed the projected-depth state, structured-buffer slots, R32 film, and linear RGBA32F optical targets with blending disabled. Optical MRT alpha is 1. The tool opened eight existing Skyrim captures that had no fluid draws, and a ninth capture was corrupt. In-game wetness, TAA and upscaler behavior remain unverified. This follow-up adds diagnostics to the standalone fixture and preserves the runtime simulation, resource layout and readback behavior.

| RTX 4090, 960×540 | Before median / p90 | After median / p90 |
| --- | ---: | ---: |
| Position atlas | 0.0451 / 0.0512 ms | 0.0461 / 0.0512 ms |
| Standard opaque/film | 0.0297 / 0.0328 ms | 0.0307 / 0.0328 ms |
| Indexed strand | 0.0061 / 0.0082 ms | 0.0072 / 0.0092 ms |
| Optical film generation | 0.0123 / 0.0123 ms | 0.0121 / 0.0123 ms |
| Optical opaque | 0.0287 / 0.0297 ms | 0.0287 / 0.0297 ms |
| Optical composite | 0.0307 / 0.0307 ms | 0.0307 / 0.0369 ms |

These are 31 warm-frame samples per version with no image readback. The indexed median increased by 0.0011 ms and the optical p90 increased by 0.0062 ms in this sample. The fixture measurements cannot establish the cost of the in-game pass or its effect on frame rate. The newer shaders are in the source tree. The archive above predates this follow-up.

## In-game capture findings

Skyrim frames 22104 and 22407 contained six Body Fluids indexed draws across the two captures. Replay identified all eight active G-buffer targets, reverse-Z depth writes, and disabled blending. The strand shader read the material and film resources. It had no input containing the lit scene color behind the strand. Every changed pixel in the sampled strand draws wrote alpha 1. The airborne draws at events 38644 and 59248 had zero stored environmental reflectance for 70.9% and 76.0% of their changed pixels, respectively. The distant scene in the second capture produced only 25 changed pixels in that airborne draw, so its percentage is less representative.

The free-surface shader applies dielectric reflection regardless of internal cloudiness. Skin-contact coating continues to use the existing film lobe. In a matched 960×540 hardware fixture, the front airborne crossing had 4,671 pixels with direct specular before and 13,519 after. The captured coverage, thickness, scattering, and opaque film diagnostics matched. The original captures predate the free-surface change and the transmission implementation below.

## In-game scene-color transmission

In the main deferred render, raised strands write a private HDR layer and their nearest depth. The shader stores reflected and scattered light, thickness-dependent transmission, screen-space refraction offset, and fluid motion. After opaque lighting, the compute pass copies the active viewport of the lit scene, rejects fluid hidden by final opaque depth, and samples the displaced scene in linear light. Foreground samples in the displaced footprint fall back to the straight-through background. The resolve preserves scene alpha and opaque depth, and it selects fluid motion where the fluid contributes more than the background. The UV-bound skin film continues to run in the host skin shader.

The optical layer supports one visible fluid surface per pixel and samples the opaque scene available before water and other forward transparencies. It uses a bounded screen-space offset and falls back to the opaque strand shader for diagnostic views, VR, and unsupported render targets. The four images occupy 28 bytes per pixel at their active capacity, about 222 MiB at 3840×2160. They allocate on demand and release after the fluid goes idle. The runtime has no readback. GPU timings are reported under `BodyFluids::Transmission` for the copy and resolve.

The DirectX 11 fixture passed deterministic foreground, HDR, alpha, and motion tests on the RTX 4090 and WARP. The 960×540 scene changed 38,112 covered pixels with zero occlusion leaks and zero forward/reverse depth convention differences. At 3840×2160 the RTX 4090 median for the optical strand draw, copy, and resolve combined was 0.604 ms, compared with 0.056 ms for the opaque strand draw. These are fixture measurements.

RenderDoc frames 40633, 41053, and 41440 confirmed use of the optical strand shader, private D32, a separate RGBA16F scene snapshot, and the resolve into Skyrim's HDR main target. The captures used forward Z. Replay measured 33,054 RGB changes within the visible fluid, 10,612 fluid pixels rejected by opaque depth, and no color changes outside the visible mask or in scene alpha. All 2,626 fluid-dominant motion writes matched the optical motion texture. Median visible transmittance was 0.793, 0.830, and 0.851. Median refraction displacement was below half of one 4K pixel in all three frames.

The capture-stage before/after images show that the hanging strand and raised drops use transmission. Pale facial and torso marks are already visible before the optical resolve in the host skin film. Their look remains separate from the raised strands. The captures are individual frames, so temporal quality with Skyrim's TAA and upscaling remains unverified.

## Movement rework

The previous surface update cleared velocity before assigning a slope-dependent downhill speed. The old skin probe also treated the difference between asynchronously sampled world positions as carrier motion, even when the fluid had advanced to a different UV. On release, the drop lost the carrier velocity. In flight, equal inverse masses and unbounded link corrections made a small particle pull as hard as a large one. Inserting a thread or drip added fluid, and trail stamping had no relationship to the mass deducted from its source.

| Area | Change |
| --- | --- |
| Contact | Integrate relative tangent velocity under gravity and carrier acceleration. Local film depth controls viscous drag. Adhesion sets a yield threshold, and normal load and material friction limit slip. Parallel transport preserves tangent motion across changing normals, while normal derivatives in the skin survey account for curvature loading. An outward load must persist before the fluid releases. |
| Moving geometry | Sample current and previous skin at the same UV and remove camera translation before estimating velocity. Preserve UV motion accrued while a survey was pending. Ground and worn surfaces retain the existing depth and bone attachments. Detached fluid inherits relative and carrier velocity. |
| Flight and links | Use 120 Hz fixed ticks, exact gravity and linear drag integration, momentum-conserving pair viscosity, and inverse-area link weighting. Stretched links pull toward a capillary rest length. Link correction is limited per substep and fast relative motion uses up to three substeps. A predicted hit must remain near the updated flight path or have come from the GPU's sweep of recent motion. |
| Material transfer | Budget fluid as squared reference radius. Draw new thread samples and drip seeds from their source. Merge overlapping settled neighbors and preserve their combined area. Transfer trailing fluid into additive film stamps normalized by local chart area and the stamp integral. |
| Launch and mesh | Each pulse has the aim, peak speed and radius the client gave it, the radius scaled by the square root of Amount. Launch samples follow interpolated nozzle poses between render frames. The indexed mesh uses 24 sides and 16 axial strips, up from 16 and 12. That is 768 triangles per segment, up from 384. |

Viscosity scales the damping rate between adjacent particles and the drag of a deposited layer. Cohesion scales link recovery and pressure transfer along a strand. Skin Adhesion and Surface Adhesion scale release and the onset of sliding. The controls are dimensionless multipliers with a default of 1x. Worn objects use a separate friction and adhesion response. The linked-strand solver assumes a common density and tracks fluid through a per-particle area budget.

### Validation

The deterministic motion trace produced 360 fixed updates and had identical sampled states at 30, 60, 144 and 240 FPS. The inclined plate traveled 0.902 game units at default settings, 0.301 at 3x viscosity, and 0.110 at 4x adhesion. Maximum normal velocity after transport around the curved test surface was 7.45e-9 game units per second. The translating and rotating contact released at tick 135. A heavily loaded pair separated at tick 61 and merged at tick 101 after a dissipative fixture collision. Area error across that separation and merge was zero at 32-bit precision. The stress reached three substeps and peak measured correction was 27.72 game units per second for one particle. The test also checks skewed UV coordinates, curvature-dependent release, viscosity momentum, remeshing area, and rejected stale contact predictions.

The jet fixture checks that a pulse leaves at the angle it asks for, from three headings. Actual landing positions depend on surface motion, gravity, distance, and occlusion.

The D3D11 fixture used the shipping contact survey shader. It matched expected stationary, translating curved and uncovered previous-atlas samples on the RTX 4090 and WARP. The 4K hardware capture found seven forward/reverse-Z coverage differences, all on shared rasterized boundaries, zero interior coverage and depth differences, and zero opaque transmission leaks. WARP found one shared-boundary coverage difference and zero leaks. Indexed and expanded geometry matched on both adapters.

| RTX 4090 at 3840×2160, median of three run medians | Before | After |
| --- | ---: | ---: |
| Indexed strand draw | 0.0625 ms | 0.0655 ms |
| Optical strand draw, scene copy and resolve | 0.3594 ms | 0.3635 ms |
| Contact probe with 256 occupied survey slots and 256 empty flight slots | — | 0.0039 ms |

Each rendering run uses 31 samples after warm-up. The probe timing amortizes timestamp overhead over batches of 64 dispatches. Several per-run 90th percentiles had spikes, so the table uses medians. Shader timings cover the fixture workload. The CPU fixture averaged around 0.3 microseconds per update for its small set of contacts and links. The runtime reuses the existing render targets and asynchronous GPU readback.

The [fixture instructions](../../tools/body-fluids-fixture/README.md) reproduce the CSV and animated trace. The trace exercises the shared motion kernels on analytic geometry, while the render fixture isolates the D3D11 shader passes. In-game contact depends on depth visibility and the age of the latest atlas sample. Ground contacts use one depth and normal; explicit curvature loading is available on skinned UV charts. Merging is limited to neighboring points on the same skin chart. UV clipping and texel quantization limit the physical precision of baked film. Flight expiration, cell changes, and point-budget eviction intentionally remove fluid. Long frame hitches advance at most 100 ms of simulation per rendered frame. Live Skyrim sequences and whole-frame costs remain unverified for this build.

### Stickier contact in 0.14.4

The 0.14.3 contact solver used the same traction for stationary and sliding deposits. Pressure could move mass between two stationary samples below their individual sliding threshold. A deposit could start a drip after 55 ms of outward load, and the drip could drain its donor down to a fixed radius. Small face deposits could become flat film after 80 ms.

Contact now gains grip while at rest and loses grip under shear. Starting to slide requires more force than continuing to slide. Neighboring deposits use the same yield threshold for pressure-driven flow. Peeling accumulates according to the excess outward load, and brief impulses dissipate when the load goes away. Drips draw more slowly and reserve 55–72% of the source area, with a minimum retained film. Connected, shallow jet deposits retain their relief longer.

In the matched three-second inclined-plate test, a 0.12-unit deposit traveled 0.031 game units at default settings, down from 0.902 in 0.14.3. A settled 0.06-unit deposit held on a vertical plate, while a 0.22-unit deposit still crept. The fixture also checked recovery after shear, retention after a brief outward impulse, and release under sustained load. Fixed-step states matched at 30, 60, 144, and 240 FPS. These are standalone contact tests. The resulting appearance still needs an in-game run of 0.14.4.

## RenderDoc follow-up for 0.17.0

The December 19 captures used 0.16.0. Frames 14788, 19391 and 23031 had no strand draws. All six draws below used the opaque strand pixel shader directly on the 3840×2160 main target.

| Frame | Draw events | Segment counts | Viewport maximum depth |
| --- | --- | --- | --- |
| 24637 | 6913, 7082 | 6, 3 | 0.9999997615814209 |
| 25157 | 17848, 18196 | 37, 2 | 0.9999979734420776 |
| 25634 | 83004, 83571 | 47, 5 | 0.9999979734420776 |

The exact 1.0 viewport check in `PrepareTransmission` rejected both ranges. The renderer now accepts up to 64 D24 steps of far-plane adjustment with a zero minimum. The captured differences were 4 and 34 steps. The optical draw inherits the scene viewport. Other checks on targets, shaders, diagnostics and VR still apply.

For each captured range the 800×450 D3D11 fixture tested matching viewport and opaque depth on the RTX 4090 and WARP. The fixture writes explicit opaque pixel depth, so that depth must also include the viewport scale. Scaling only the rasterizer produced up to 18 boundary discrepancies. With matching ranges the tests found at most one boundary discrepancy, no interior coverage differences, no transmission leaks and no forward/reverse differences in transmitted color above the test threshold.

### Skin contact

Flight slots in frame 24637 all specified zero radius, selecting the 0.5-unit default. At 70 units/m, each chosen skin texel was about 7 mm from its predicted trajectory. The drawn free strand radii were 1.86–2.23 mm. The renderer now sends each point's simulation radius, capped at the search bound. The shader allows for half the longer texel diagonal on coarse or skewed UV patches, within that bound, for both predicted and swept motion.

RenderDoc replay replaced the landing compute shader, holding the captured atlas, flight paths and timing fixed. Using the original radius produced byte-identical landing buffers on all three frames. Injecting representative radii in the shader gave these results for frame 24637. Offsets use the decoded 8-bit contact time and include its quantization error.

| Search radius in game units | Skin entries | Centerline to selected texel |
| ---: | ---: | ---: |
| 0.50 | 6/6 | 6.95–7.20 mm |
| 0.16 | 6/6 | 2.36–2.56 mm |
| 0.13 | 6/6 | 1.92–2.16 mm |
| 0.08 | 6/6 | 1.39–1.65 mm |

The hanging tip in 25157 continued to miss. In 25634 one tip continued to miss and the other lost an immediate entry 7.14 mm away, retaining only an exit. Hanging tips ignore exit-only absorption. The D3D11 fixture now checks narrow and wide flights beside a patch, a coarse texel corner, a swept crossing and an exit from inside.

These replays test the contact decision on recorded inputs. They cannot rerun the CPU solver or add the missing optical pass to an existing frame. A fresh in-game capture should show `BodyFluids::StrandOpticalPS` followed by `BodyFluids::Transmission` in the final view. The [matched pulse comparison](body-fluids-pulse-comparison.md) measures the separate solver changes with analytic contacts.

## Overlapping deposits in 0.17.4

Separate droplets can have a smooth silhouette yet show a row of hard ridges where their surfaces intersect. For settled skin contacts, the renderer gathers up to 12 nearby samples of the same fluid on the same film. The vertex shader evaluates their heights in the local skin tangent plane. It uses the height-weighted mean `sum(h^4) / sum(h^3)` and its gradient to blend the surface and its normal. Coincident samples of equal height leave the height unchanged. A connecting thread keeps its crown where it rises above the endpoint samples. The mesh still consists of separate segments, so a dense cluster can exceed the sample limit.

The solver can also start multiple hanging tips within one wet footprint. A new donor there can feed the closest attached tip with compatible normals and a continuous skin chart. Only the original donor advances the neck and splits the tip. A secondary donor stops supplying fluid once the tip carries the mobile load of one full bead less the anchored root. Separation, a seam or a released tip ends that connection.

The D3D11 fixture draws five overlapping deposits with and without the shared surface. It checks covered pixels and the largest vertical change in the normal vector inside the deposit. At 1400×788 the footprint stayed at 12,597 pixels and the peak change fell from 0.905 to 0.404. This test isolates the shading discontinuity. It does not measure motion on an animated character.

## Sliding contact in 0.17.5

In 0.17.4, a skin point that grew a tail longer than 0.05 units switched from a drop to a segment. Only the drop path read the direction and extent of the run. A second segment could double back over the leading end of a connected trail. Interior samples also carried broad end caps.

The renderer now keeps the run in the contact footprint. It stores recent travel in chart coordinates, limits its length in the world metric, and uses that direction to elongate the rim and core. The surface normal follows the derivative of the joined profile. Two intact links narrow an interior sample. As a link necks, its endpoints gradually regain their exposed profile. Airborne tails still use segments.

### Matched incline test

The local offline replay ran the solver at 120 Hz and 70 units/m with viscosity 1.4, cohesion 1.2 and skin adhesion 1.3. The surface normal had a vertical component of 0.5. Starting parcel radii were 0.095 and 0.059 units for isolated samples and 0.082 for four samples spaced 0.45 units apart. Snapshots at 0.2, 2.5, 5 and 10 seconds used identical solver states for the offline Blender mesh generator and D3D11. The test projected each recentered mesh into the 1400×788 fixture view and compared the moving layer above 0.008 units. It excluded the deposited film and scene lighting.

| Five-second sample | 0.17.4 overlap | 0.17.5 overlap | Reference peak | 0.17.5 peak |
| --- | ---: | ---: | ---: | ---: |
| Larger parcel | 74.5% | 96.3% | 0.091 | 0.091 |
| Smaller parcel | 65.0% | 96.5% | 0.076 | 0.076 |
| Four connected parcels | 53.5% | 95.2% | 0.088 | 0.083 |

Across 12 samples, mean intersection over union improved from 65.9% to 96.5%. Mean absolute thickness error over the union fell from 0.0184 to 0.0047 game units. The largest remaining error was on the linked sample at ten seconds. These measurements describe footprint and thickness on a plane. They do not establish equivalence of full-frame lighting, motion or collision on a deforming mesh.

`tools/body-fluids-fixture/Run.ps1` checks the two isolated five-second profiles against the reference dimensions. `Check-Motion.ps1` covers the interior transition and orientation on a skewed chart. The full comparison uses the local Blender reference assets separately from the runtime.

## Film and raised scattering in 0.17.6

In three 0.17.5 D3D11 captures the optical pass ran, but all five hosted draws with a height map in t104 had an empty t117. The skin pass had both textures. `DrawStrands` cleared the film kind before drawing, losing the residual film flag. The optical pass also applied scattering from the film a second time over the already shaded skin.

The hosted draw now binds the matching kind map. For the same fluid, let F be the scattering fraction in the skin pass and R the fraction from the raised shape. The optical pass contributes `saturate((R - F) / max(1 - F, 1e-5))` so the two passes together approximate `max(F, R)`. The opaque fallback writes that maximum directly. This accounts for scattering only. Surface reflection, visibility, and motion have separate inputs.

| Frame | Face draw | Transmission dispatch | Fully attached pixels tested | Pixels exceeding 0.01 absolute scattering error, before → after |
| --- | ---: | ---: | ---: | ---: |
| 121107 | 16005 | 19934 | 0 | Initial impact only |
| 121669 | 100479 | 107757 | 39,766 | 19,636 → 0 |
| 121905 | 44057 | 50188 | 163,610 | 94,412 → 0 |

The replacement pixel shader used the captured geometry and film height. The original draws had no kind map bound, so the diagnostic reconstructed the kind from the captured texels. Every positive film texel had kind 129 and all other texels were zero. The comparison included pixels changed by the resolve with skin attachment at least 0.999. It measures agreement with the scattering equation, excluding lighting and postprocessing. Verify t117 directly on a new build capture. The two later face draws still submitted 29 and 32 isolated drops respectively out of 54 segments. This change does not reconnect them.

### Skin contact geometry

The vertex shader extends the outer edge of a settled drop toward nearby compatible deposits before projecting it onto the skin. The join fades with separation, opposing normals, and disagreement between the texture chart and world positions. It leaves the simulation links, isolated run profile, and scene depth test unchanged.

In a separate vertex shader replay the baseline matched captured fluid depth within 0.000001 at every pixel. Counting eight-connected visible regions larger than 50 pixels above 0.005 coating depth gave the following results. Counts only compare variants at the same camera and resolution. Pixels rejected by opaque depth include legitimate occlusion.

| Frame | Visible regions before → after | Depth rejected before → after |
| --- | ---: | ---: |
| 121107 | 4 → 4 | 4,358 → 4,358 |
| 121669 | 16 → 14 | 2,938 → 2,866 |
| 121905 | 6 → 5 | 9,685 → 9,216 |
