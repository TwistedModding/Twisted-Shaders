# Custom Depth of Field — Design Note

A standalone Community Shaders feature that adds a configurable, compute-based depth
of field (DoF) effect. The blur model is a port of Marty McFly's *Advanced Depth of
Field* (ADOF) — signed circle-of-confusion, polygonal bokeh gather, separable gaussian
post-blur and per-channel chromatic aberration — re-expressed as DX11 compute passes
that fit the Community Shaders feature pipeline.

## Render order & insertion point

DoF must run on the final, fully-lit HDR scene color, after upscaling, but before the
vanilla image-space tonemap so the blur happens in linear HDR (matching ADOF, which
operates pre-tonemap). The natural seam in the engine is the `ImageSpaceManager`
post-processing call that `Upscaling` already hooks via
`stl::write_thunk_call` at `REL::RelocationID(100430, 107148) + Relocate(0x1F0,0x1E7,0x206)`.

`CustomDoF` installs its own thunk on the **same** call site. `write_thunk_call`
chains: each install records the previous call target as its trampoline `func`. Because
`PostPostLoad()` runs in `Feature::GetFeatureList()` order and `CustomDoF` is registered
**before** `Upscaling`, the resulting runtime chain is:

```
ImageSpaceManager post call
  -> Upscaling::thunk           (PerformUpscaling + sharpening, kFRAMEBUFFER redirect)
       -> CustomDoF::thunk      (run DoF compute on kMAIN — upscaled, still HDR)
            -> vanilla func()   (ISHDR / tonemap / vanilla DoF)
```

So DoF sees `kMAIN` at output resolution, in HDR, before tonemap — exactly the ADOF
domain. If `Upscaling` is absent the chain degrades cleanly to
`CustomDoF::thunk -> vanilla func()`.

The vanilla `ISDepthOfField` effect is force-disabled (`bDepthOfField:Imagespace`) while
the feature is active and enabled, the same way `Upscaling` forces FXAA off, so the two
effects never stack.

## Depth source & focus

Depth is read through `Util::GetCurrentSceneDepthSRV(false)` (R32_FLOAT, terrain-blend
aware). Raw depth is linearised on the GPU with the engine convention
`linear = CameraData.w / (-depth * CameraData.z + CameraData.x)` where `CameraData` is
`Util::GetCameraData()` = `{far, near, far-near, far*near}`, then normalised to `[0,1]`
by a configurable `DepthRange` so the ADOF curve parameters keep their original
character.

Focus is either **manual** (a distance in game units) or **auto** (ADOF's weighted
sampling of the center region). Auto focus is temporally smoothed across frames using a
ping-pong pair of 1×1 focus textures and a CPU-computed `FocusLerp = saturate(FocusSpeed * dt)`.

## Pass / resource layout

All passes are compute (`cs_5_0`). Default `DownsampleScale = 0.5` → blur runs at half
resolution; composite and chromatic aberration run at full resolution.

| Pass | Shader | Res | Reads | Writes |
|------|--------|-----|-------|--------|
| Focus | `FocusCS` | 1×1 | depth, prev focus | focus (curr) |
| CoC | `CoCCS` | full | depth, focus | `texCoC` (R16F, signed) |
| Downsample | `DownsampleCS` | half | kMAIN color, `texCoC`, depth | `texHalfColor` (RGBA16F, a=CoC) |
| Bokeh | `BokehCS` | half | `texHalfColor` | `texHalfBokeh` |
| Gaussian H/V | `GaussianCS` | half | bokeh ↔ tmp | `texHalfTmp` / `texHalfBokeh` |
| Composite | `CompositeCS` | full | kMAIN color, `texHalfBokeh`, `texCoC` | `texComposite` |
| Chroma | `ChromaticAberrationCS` | full | `texComposite` | kMAIN UAV |

Write-back: `kMAIN` cannot be bound as SRV and UAV at once, so Composite always reads
`kMAIN.SRV` and writes the intermediate `texComposite`. With chromatic aberration ON,
the final pass reads `texComposite.SRV` and writes `kMAIN.UAV` directly. With it OFF, a
single `CopyResource(kMAIN, texComposite)` finishes the frame. CoC is computed once at
full res and reused.

Textures are reallocated only when the `kMAIN` dimensions change or when
`DownsampleScale` changes (tracked in `SetupResources`/`CheckResources`). Compute shaders
are recompiled only when settings that carry `#define`s change (`recompileFlag`). All
D3D11 resources are named via the `Texture2D`/`ConstantBuffer` wrapper name argument and
`Util::SetResourceName` for RenderDoc.

## Compatibility constraints

- **SE/AE**: identical code path; offsets come from CommonLibSSE-NG runtime targeting.
- **VR**: disabled by default and skipped at runtime (`SupportsVR()` returns false). The
  half-resolution gather is not stereo-safe — it would bleed bokeh across the eye seam
  and use a single mono focus value. A stereo-safe path (per-eye focus + per-eye UV
  clamping) is left as future work.
- **Upscaling/DLSS/FSR**: DoF runs after upscaling on the output-resolution image, so it
  composes correctly with all upscalers. Dynamic resolution is clamped via
  `DynamicResUVMax`.
- **HDR Display**: DoF runs before ISHDR, so HDR Display's later passes consume the
  blurred scene unchanged.
- **Transparency / particles / water**: these are forward-rendered and may write depth
  inconsistently; DoF is depth-driven and will treat them by their depth like every other
  depth-based effect (see Known Issues in the README/feature docs).
- **First person**: the ADOF FPS-hand depth cutoff zeroes CoC on near geometry; a
  `Disable in first person` toggle additionally skips the whole pass when the player
  camera reports first person.
