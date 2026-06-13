# Custom Depth of Field

A configurable, compute-based depth of field for Community Shaders. The blur model is a
port of Marty McFly's *Advanced Depth of Field* (ADOF): a signed circle of confusion,
polygonal bokeh gather, separable gaussian post-blur, and per-channel chromatic
aberration — rebuilt as DX11 compute passes that run on the upscaled HDR scene colour
just before the vanilla tonemap.

See [`DESIGN.md`](DESIGN.md) for render order, depth source, and resource layout.

## Features

- Manual or automatic focus, with temporally smoothed focus pulls (focus speed).
- Half-resolution polygonal bokeh gather with Low / Medium / High presets.
- Configurable near/far blur strength and falloff curves, max CoC radius, hyperfocal
  distance, and depth range.
- Bokeh shape controls: vertices, gather rings, roundness, rotation, anamorphic squeeze,
  bokeh highlight intensity, and gaussian post-blur width.
- Optional chromatic aberration with channel-rotation modes.
- Circle-of-confusion debug view (blue = near field, red = far field, grey = in focus).
- "Disable in menus" and "Disable in first person" toggles, plus a first-person sharp
  cutoff that keeps the player's weapon crisp.

## ImGui controls

`Settings → Display → Custom Depth of Field`:

| Group | Controls |
|-------|----------|
| Master | Enabled (force-disables vanilla DoF) |
| Quality | Preset (Low/Medium/High/Custom), blur resolution scale |
| Focus | Auto focus, manual focus distance, focus speed, auto-focus point + radius |
| Blur shaping | Max blur radius, near/far strength, near/far curve, hyperfocal distance, depth range |
| Bokeh shape | Vertices, gather rings, roundness, rotation, anamorphic squeeze, bokeh intensity, gaussian post-blur |
| Chromatic aberration | Enable, amount, channel mode |
| Behaviour | Disable in menus, disable in first person, first-person sharp cutoff, debug CoC |

Controls with a meaningful performance cost (full-resolution blur, large radii, high ring
counts) show inline warnings.

## Build

```bash
# Configure (universal SE/AE/VR binary). Use ALL-VS2022 if the default ALL preset's
# toolset is not installed on your machine.
cmake --preset ALL
cmake --build --preset ALL

# Assemble the shader tree for validation / fast shader-only iteration
cmake --build ./build/ALL --target prepare_shaders
```

## Shader validation

```bash
# Whole feature directory
hlslkit-compile --shader-dir build/ALL/aio/Shaders/CustomDoF \
  --output-dir build/ShaderCache \
  --config .github/configs/shader-validation.yaml \
  --max-warnings 0 --suppress-warnings X1519

# A single pass during development
hlslkit-compile --shader-dir build/ALL/aio/Shaders/CustomDoF/BokehCS.hlsl \
  --output-dir build/ShaderCache \
  --config .github/configs/shader-validation.yaml
```

All passes target `cs_5_0` and compile clean under `fxc`. If new registers or constant
buffers are added later, run the buffer-conflict scan:

```bash
hlslkit-buffer-scan --features-dir features/
```

## In-game test matrix

Capture with RenderDoc and compare:

- DoF disabled vs enabled.
- CoC debug view (near = blue, far = red, focus = grey) to confirm focus placement.
- Low / Medium / High presets.
- Exterior and interior scenes; first-person camera.
- Water / particle / transparency-heavy scenes.
- Upscaling on/off (DLSS, FSR, TAA, none) and HDR Display on/off.

## Known issues / limitations

- **VR**: unsupported and skipped at runtime. The half-resolution bokeh gather is not
  stereo-safe (it would bleed across the eye seam and uses a single mono focus value). A
  stereo-safe path (per-eye focus and per-eye UV clamping) is future work.
- **Transparency / particles**: alpha-blended geometry and many particles do not write a
  reliable depth value, so they are blurred according to whatever depth lies behind them.
  This is inherent to any depth-driven DoF and can cause haloing around such effects.
- **First-person weapons**: the first-person sharp cutoff keeps near geometry crisp, but
  the cutoff distance is a single global value; some weapons/mods may need it tuned, or
  the "Disable in first person" toggle.
- **Performance**: cost scales with max blur radius, gather rings, and blur resolution
  scale. Full-resolution blur (scale = 1.0), very large radii, and high ring counts are
  significantly more expensive; the defaults stay at half resolution. Memory overhead is
  roughly one full-res RGBA16F + one full-res R16F + three half-res RGBA16F targets.
- **Vanilla DoF**: the feature force-disables `bDoDepthOfField:Imagespace` while active to
  avoid stacking with the engine's image-space DoF. Weather/imagespace-modifier driven DoF
  pulses may still interact; disable those in your ENB/weather setup if you see doubling.
