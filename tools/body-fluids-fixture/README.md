# Body Fluids rendering fixture

Run from the repository on Windows with the Visual Studio C++ tools and Windows SDK installed.

```powershell
pwsh -File ./tools/body-fluids-fixture/Run.ps1 -Output ./build/BodyFluidsFixture
pwsh -File ./tools/body-fluids-fixture/Run.ps1 -Output ./build/BodyFluidsFixture-Grazing -LightRig 1 -CameraRig 1 -Width 640 -Height 360 -Hardware
```

The fixture uses the production strand vertex and fluid material functions. It generates fixed position atlases for a sphere, a cylinder, and an inclined plate. The orthographic camera looks along positive Z with a 10.6 by 5.0 game-unit field. Camera rig 1 expands that field by 18% and shifts the center to (0.3, 0.2). Light rig 0 lights the scene from above and left. Light rig 1 uses a light at a glancing angle from the right. A fixed film and fixed particle positions exercise shading and geometry separately from the simulation and game hooks. Crossing strands at Z = 2.8 and Z = 7.1 test both sides of opaque scene depth.

The runner saves a tone-mapped preview, encoded surface normals, reverse-Z depth, and a diagnostic image with thickness in red, scattering in green, and direct specular intensity in blue. It validates finite outputs, attachment on all three surfaces, occlusion, and coverage and depth agreement between forward-Z and reverse-Z. It also compares the indexed production grid with the expanded vertex path. Direct3D 11 timestamps cover fixture atlas generation, opaque shading, indexed strand drawing, and expanded strand drawing, separate from the capture readback. The WARP runs are useful for repeatable correctness checks. Use the hardware option for adapter-specific timings. Neither measures the cost of Skyrim's atlas replay, collision work, transparency passes, or post-processing.

The separate `fixture-reference-dry.ppm` and `fixture-reference-wet.ppm` captures use a fixed camera and key/fill rig. Set `-ReferenceSurface curved`, `sphere`, or `plate` to render the same film field on each substrate. `-LightRig` and `-CameraRig` control the separate three-surface strand fixture. The optical preview uses the production material functions, then samples the dry HDR scene for refraction and transmission. The regular `fixture-beauty.ppm` tests the indexed strand pipeline.

The optical run saves `reference-*.ppm` views for final color, coverage, D32 device depth, opaque and estimated fluid view depth, relief, thickness, normals, opacity, roughness and specular. The geometry view shows the optical composite's coverage. Device depth is the opaque D32 surface, as the optical pass leaves it intact. `capture.json` records the camera, lighting, surface, resolution, backend and compiled shader hashes. Four little-endian `reference-targetN.rgba32f` files contain tightly packed pixel rows in top-to-bottom order.

| Target | Channels |
| --- | --- |
| 0 | Linear HDR RGB and output alpha |
| 1 | Signed unit normal XYZ and perceptual roughness |
| 2 | Thickness, scattering, direct specular luminance, coverage |
| 3 | Weighted opacity, opaque view depth, estimated fluid view depth, coverage |

Use the saved bytecode and fixture executable to repeat a capture. Surface arguments `0`, `1`, and `2` select curved, sphere, and plate. For a comparison, use the same device and rig on both revisions. `Compare.py` requires NumPy and Pillow and compares the raw targets before applying any display curve.

```powershell
$capture = (Resolve-Path ./build/BodyFluidsFixture).Path
& "$capture/Fixture.exe" $capture "$capture/repeat" 960 540 0 0 0 hardware
& "$capture/Fixture.exe" $capture $capture 960 540 0 0 0 hardware --timings
python ./tools/body-fluids-fixture/Compare.py ./build/BodyFluidsDiagnostics-Before ./build/BodyFluidsDiagnostics-After --montage ./build/BodyFluidsDiagnostics-After/comparison.png
```

The timing run discards five warm-up frames and reports the median and 90th percentile over 31 frames per scene. Timed samples omit capture copies and readbacks. The contact probe verifies its output once outside the timed dispatches.

`fixture-transmission.ppm` shows the indexed strands composited using the game's resolve shader. This fixture uses linear HDR data with unity exposure. The tests check forward and reverse Z, foreground sample rejection, preservation of opaque depth and scene alpha, and selection of the fluid motion vector when the fluid dominates the pixel. The 4K timing mode reports strand rasterization, the scene-color copy and the optical resolve together under `Atlas/opaque/transmission`.

## Deterministic movement

From a Visual Studio x64 Developer PowerShell at the repository root, run these commands with a configured build and Pillow installed. Pass `-Dependencies` to use another vcpkg include directory.

```powershell
./tools/body-fluids-fixture/Check-Motion.ps1
./tools/body-fluids-fixture/Check-Jet.ps1
python ./tools/body-fluids-fixture/Preview-Motion.py build/BodyFluidsMotion/motion.csv build/BodyFluidsMotion/motion.gif
```

The motion fixture exercises the shared fixed-step, tangent contact, curvature, carrier tracking, mass transfer and particle link code. The CSV records positions and motion states at every 120 Hz tick for the incline, curved and moving contacts, and the staged separation and collision. It also records four seeded launch trajectories and their impacts on an analytic ground plane. The GIF is a diagnostic view of the same data. The fixed-size D3D11 contact fixture in `Run.ps1` validates the production survey compute shader independently.

Pass `-Handoff` to `Run.ps1` to render five phases of a single drip settling on the inclined plate. The run then compares the settled mesh against the production compute shader's baked mark, including the peak optical depth, footprint overlap and composited color change. The red and green channels of `impact-footprints.ppm` mark the raised mesh and baked coating respectively at the test depth threshold.
